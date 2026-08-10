#include "xui_reporter/database.hpp"
#include "xui_reporter/delta_calculator.hpp"

#include <sqlite3.h>

#include <cstdint>
#include <ctime>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace xui {

namespace {

constexpr int kSchemaVersion = 1;

// Schema version 1 (CLAUDE.md 3.4). Byte counters are TEXT decimal strings so
// the full unsigned 64-bit range survives SQLite's signed 64-bit INTEGER
// (a uint64 above INT64_MAX would otherwise corrupt on store/load).
const char* kMigrationV1 = R"sql(
CREATE TABLE IF NOT EXISTS report_runs (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    report_date TEXT NOT NULL UNIQUE,
    scheduled_at TEXT NOT NULL DEFAULT '',
    started_at TEXT NOT NULL,
    finished_at TEXT NOT NULL DEFAULT '',
    timezone TEXT NOT NULL,
    status TEXT NOT NULL,
    created_at TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS server_run_status (
    run_id INTEGER NOT NULL REFERENCES report_runs(id) ON DELETE CASCADE,
    server_id TEXT NOT NULL,
    success INTEGER NOT NULL,
    error_category TEXT NOT NULL DEFAULT '',
    error_message TEXT NOT NULL DEFAULT '',
    collected_at TEXT NOT NULL DEFAULT '',
    PRIMARY KEY (run_id, server_id)
);
CREATE TABLE IF NOT EXISTS traffic_snapshots (
    run_id INTEGER NOT NULL REFERENCES report_runs(id) ON DELETE CASCADE,
    server_id TEXT NOT NULL,
    entity_type TEXT NOT NULL,
    inbound_id INTEGER NOT NULL DEFAULT 0,
    client_email TEXT NOT NULL DEFAULT '',
    display_name TEXT NOT NULL DEFAULT '',
    enabled INTEGER NOT NULL DEFAULT 1,
    up_bytes TEXT NOT NULL,
    down_bytes TEXT NOT NULL,
    total_bytes TEXT NOT NULL,
    PRIMARY KEY (run_id, server_id, entity_type, inbound_id, client_email)
);
CREATE INDEX IF NOT EXISTS idx_snapshots_baseline
    ON traffic_snapshots(run_id, server_id);
CREATE TABLE IF NOT EXISTS telegram_deliveries (
    run_id INTEGER NOT NULL REFERENCES report_runs(id) ON DELETE CASCADE,
    part_index INTEGER NOT NULL,
    part_count INTEGER NOT NULL,
    content_hash TEXT NOT NULL,
    status TEXT NOT NULL,
    telegram_message_id INTEGER,
    attempt_count INTEGER NOT NULL DEFAULT 0,
    last_error TEXT NOT NULL DEFAULT '',
    sent_at TEXT NOT NULL DEFAULT '',
    PRIMARY KEY (run_id, part_index)
);
)sql";

[[noreturn]] void throw_db_error(const char* what, sqlite3* db, int rc) {
    std::string msg = "database: ";
    msg += what;
    msg += " failed (sqlite code ";
    msg += std::to_string(rc);
    if (db != nullptr) {
        const char* e = sqlite3_errmsg(db);
        if (e != nullptr) {
            msg += ": ";
            msg += e;
        }
    }
    msg += ")";
    throw DatabaseError(msg);
}

void check_ok(sqlite3* db, int rc, const char* what) {
    if (rc != SQLITE_OK) {
        throw_db_error(what, db, rc);
    }
}

void exec_sql(sqlite3* db, const char* sql) {
    char* err = nullptr;
    const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        std::string msg = "database: exec failed (sqlite code ";
        msg += std::to_string(rc);
        if (err != nullptr) {
            msg += ": ";
            msg += err;
        }
        msg += ")";
        sqlite3_free(err);
        throw DatabaseError(msg);
    }
    sqlite3_free(err);
}

void begin_transaction(sqlite3* db) { exec_sql(db, "BEGIN"); }
void commit_transaction(sqlite3* db) { exec_sql(db, "COMMIT"); }
void rollback_transaction(sqlite3* db) {
    (void)sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
}

// Current UTC timestamp in ISO-8601 (YYYY-MM-DDTHH:MM:SSZ), the format used
// for all timestamps in this schema.
std::string iso_now() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
#if defined(_WIN32)
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[40];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

// uint64 <-> decimal TEXT, checked on read so a corrupted stored value is a
// hard error, never a silently truncated number.
std::string u64_text(std::uint64_t v) { return std::to_string(v); }

std::uint64_t parse_u64(const std::string& s) {
    if (s.empty()) {
        throw DatabaseError("database: corrupted uint64 counter (empty)");
    }
    std::uint64_t v = 0;
    for (const char c : s) {
        if (c < '0' || c > '9') {
            throw DatabaseError("database: corrupted uint64 counter");
        }
        const std::uint64_t d = static_cast<std::uint64_t>(c - '0');
        if (v > (UINT64_MAX - d) / 10) {
            throw DatabaseError("database: corrupted uint64 counter (overflow)");
        }
        v = v * 10 + d;
    }
    return v;
}

// Boundary validation shared by every snapshot writer (replace_snapshots and
// save_successful_collection) so both reject exactly the same malformed rows
// BEFORE any row is deleted or inserted. An empty row.server_id inherits the
// target server; a non-empty row that names a different server is a
// mis-batched row and is rejected.
void validate_snapshot_rows(const std::string& server_id,
                            const std::vector<SnapshotRecord>& snapshots) {
    if (server_id.empty()) {
        throw DatabaseError("database: snapshots require a non-empty server_id");
    }
    for (const SnapshotRecord& s : snapshots) {
        if (!s.server_id.empty() && s.server_id != server_id) {
            throw DatabaseError(
                "database: snapshot row server_id does not match the target server");
        }
        if (s.entity_type == "inbound") {
            if (!s.client_email.empty()) {
                throw DatabaseError(
                    "database: inbound snapshot must not carry a client_email");
            }
        } else if (s.entity_type == "client") {
            if (s.client_email.empty()) {
                throw DatabaseError(
                    "database: client snapshot requires a non-empty client_email");
            }
        } else {
            throw DatabaseError("database: snapshots received an unknown entity_type");
        }
    }
}

// RAII prepared-statement wrapper. Every bind/step failure is a hard
// DatabaseError (CLAUDE.md 3.4: database errors must not be silently ignored).
class Stmt {
public:
    Stmt(sqlite3* db, const char* sql) : db_(db), stmt_(nullptr) {
        const int rc = sqlite3_prepare_v2(db, sql, -1, &stmt_, nullptr);
        if (rc != SQLITE_OK) {
            throw_db_error("prepare", db_, rc);
        }
    }
    ~Stmt() {
        if (stmt_ != nullptr) {
            sqlite3_finalize(stmt_);
        }
    }
    Stmt(const Stmt&) = delete;
    Stmt& operator=(const Stmt&) = delete;

    void reset() {
        const int rc = sqlite3_reset(stmt_);
        if (rc != SQLITE_OK) {
            throw_db_error("reset", db_, rc);
        }
    }
    void bind_int(int idx, std::int64_t v) {
        const int rc = sqlite3_bind_int64(stmt_, idx, v);
        if (rc != SQLITE_OK) {
            throw_db_error("bind", db_, rc);
        }
    }
    void bind_text(int idx, const std::string& v) {
        const int rc = sqlite3_bind_text(stmt_, idx, v.c_str(),
                                         static_cast<int>(v.size()), SQLITE_TRANSIENT);
        if (rc != SQLITE_OK) {
            throw_db_error("bind", db_, rc);
        }
    }
    void bind_null(int idx) {
        const int rc = sqlite3_bind_null(stmt_, idx);
        if (rc != SQLITE_OK) {
            throw_db_error("bind", db_, rc);
        }
    }
    // Advance: true while a row is available, false at DONE. Any error
    // (constraint, misuse, I/O) is a hard DatabaseError.
    bool step() {
        const int rc = sqlite3_step(stmt_);
        if (rc == SQLITE_ROW) {
            return true;
        }
        if (rc == SQLITE_DONE) {
            return false;
        }
        throw_db_error("step", db_, rc);
    }
    std::int64_t column_int(int idx) const { return sqlite3_column_int64(stmt_, idx); }
    bool column_null(int idx) const { return sqlite3_column_type(stmt_, idx) == SQLITE_NULL; }
    std::string column_text(int idx) const {
        const unsigned char* p = sqlite3_column_text(stmt_, idx);
        if (p == nullptr) {
            return {};
        }
        return reinterpret_cast<const char*>(p);
    }

private:
    sqlite3* db_;
    sqlite3_stmt* stmt_;
};

int read_schema_version(sqlite3* db) {
    Stmt q(db, "SELECT COALESCE(MAX(version), 0) FROM schema_version");
    (void)q.step();
    return static_cast<int>(q.column_int(0));
}

RunRecord read_run(Stmt& q) {
    RunRecord r;
    r.id = q.column_int(0);
    r.report_date = q.column_text(1);
    r.scheduled_at = q.column_text(2);
    r.started_at = q.column_text(3);
    r.finished_at = q.column_text(4);
    r.timezone = q.column_text(5);
    r.status = q.column_text(6);
    r.created_at = q.column_text(7);
    return r;
}

}  // namespace

Database::Database(const std::string& path) : db_(nullptr) {
    sqlite3* db = nullptr;
    const int rc = sqlite3_open_v2(path.c_str(), &db,
                                   SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                                       SQLITE_OPEN_FULLMUTEX,
                                   nullptr);
    if (rc != SQLITE_OK) {
        std::string msg = "database: cannot open " + path;
        if (db != nullptr) {
            msg += ": ";
            msg += sqlite3_errmsg(db);
            sqlite3_close(db);
        }
        throw DatabaseError(msg);
    }
    db_ = db;
    try {
        check_ok(db, sqlite3_exec(db, "PRAGMA foreign_keys=ON", nullptr, nullptr, nullptr),
                 "pragma foreign_keys");
        check_ok(db, sqlite3_busy_timeout(db, 5000), "busy_timeout");
        check_ok(db, sqlite3_exec(db, "PRAGMA journal_mode=WAL", nullptr, nullptr, nullptr),
                 "pragma journal_mode");
        check_ok(db, sqlite3_exec(db, "PRAGMA synchronous=NORMAL", nullptr, nullptr, nullptr),
                 "pragma synchronous");

        exec_sql(db, "CREATE TABLE IF NOT EXISTS schema_version ("
                     " version INTEGER NOT NULL PRIMARY KEY,"
                     " applied_at TEXT NOT NULL)");
        const int current = read_schema_version(db);
        if (current > kSchemaVersion) {
            throw DatabaseError("database: schema version " + std::to_string(current) +
                                " is newer than supported version " +
                                std::to_string(kSchemaVersion));
        }
        if (current < kSchemaVersion) {
            begin_transaction(db);
            try {
                exec_sql(db, kMigrationV1);
                Stmt ins(db, "INSERT INTO schema_version (version, applied_at) "
                             "VALUES (?1, ?2)");
                ins.bind_int(1, kSchemaVersion);
                ins.bind_text(2, iso_now());
                (void)ins.step();
                commit_transaction(db);
            } catch (...) {
                rollback_transaction(db);
                throw;
            }
        }
    } catch (...) {
        sqlite3_close(db);
        db_ = nullptr;
        throw;
    }
}

Database::~Database() {
    if (db_ != nullptr) {
        sqlite3_close(static_cast<sqlite3*>(db_));
    }
}

int Database::schema_version() const {
    return read_schema_version(static_cast<sqlite3*>(db_));
}

std::int64_t Database::begin_run(const std::string& report_date,
                                 const std::string& timezone,
                                 const std::string& scheduled_at) {
    auto* db = static_cast<sqlite3*>(db_);
    const std::string now = iso_now();

    Stmt q(db, "SELECT id FROM report_runs WHERE report_date=?1");
    q.bind_text(1, report_date);
    std::int64_t id = 0;
    if (q.step()) {
        id = q.column_int(0);
    }
    if (id != 0) {
        // Recover the same-day run: keep the id (the UNIQUE report_date then
        // guarantees one valid run per day) and the original scheduled_at.
        // Reset to running, refresh started_at, and clear any finished marker
        // from a prior completion so the lifecycle is a fresh, coherent run.
        Stmt u(db, "UPDATE report_runs SET status='running', started_at=?1, "
                   "finished_at='' WHERE id=?2");
        u.bind_text(1, now);
        u.bind_int(2, id);
        (void)u.step();
        return id;
    }
    Stmt ins(db, "INSERT INTO report_runs (report_date, scheduled_at, started_at, "
                 "timezone, status, created_at) VALUES (?1,?2,?3,?4,'running',?5)");
    ins.bind_text(1, report_date);
    ins.bind_text(2, scheduled_at);
    ins.bind_text(3, now);
    ins.bind_text(4, timezone);
    ins.bind_text(5, now);
    (void)ins.step();
    return sqlite3_last_insert_rowid(db);
}

void Database::complete_run(std::int64_t run_id, const std::string& status) {
    if (status != "completed" && status != "failed") {
        throw DatabaseError("database: complete_run status must be 'completed' or 'failed'");
    }
    auto* db = static_cast<sqlite3*>(db_);
    Stmt u(db, "UPDATE report_runs SET status=?1, finished_at=?2 WHERE id=?3");
    u.bind_text(1, status);
    u.bind_text(2, iso_now());
    u.bind_int(3, run_id);
    (void)u.step();
    if (sqlite3_changes(db) != 1) {
        throw DatabaseError("database: complete_run affected no rows; run id does not exist");
    }
}

std::optional<RunRecord> Database::get_run(std::int64_t run_id) const {
    auto* db = static_cast<sqlite3*>(db_);
    Stmt q(db, "SELECT id, report_date, scheduled_at, started_at, finished_at, "
               "timezone, status, created_at FROM report_runs WHERE id=?1");
    q.bind_int(1, run_id);
    if (!q.step()) {
        return std::nullopt;
    }
    return read_run(q);
}

std::optional<RunRecord> Database::get_run_by_date(const std::string& report_date) const {
    auto* db = static_cast<sqlite3*>(db_);
    Stmt q(db, "SELECT id, report_date, scheduled_at, started_at, finished_at, "
               "timezone, status, created_at FROM report_runs WHERE report_date=?1");
    q.bind_text(1, report_date);
    if (!q.step()) {
        return std::nullopt;
    }
    return read_run(q);
}

void Database::save_server_status(std::int64_t run_id,
                                  const ServerRunStatusRecord& status) {
    auto* db = static_cast<sqlite3*>(db_);
    Stmt u(db, "INSERT INTO server_run_status (run_id, server_id, success, "
               "error_category, error_message, collected_at) VALUES (?1,?2,?3,?4,?5,?6) "
               "ON CONFLICT(run_id, server_id) DO UPDATE SET "
               "success=excluded.success, error_category=excluded.error_category, "
               "error_message=excluded.error_message, collected_at=excluded.collected_at");
    u.bind_int(1, run_id);
    u.bind_text(2, status.server_id);
    u.bind_int(3, status.success ? 1 : 0);
    u.bind_text(4, status.error_category);
    u.bind_text(5, status.error_message);
    u.bind_text(6, status.collected_at);
    (void)u.step();
}

std::optional<ServerRunStatusRecord> Database::get_server_status(
    std::int64_t run_id, const std::string& server_id) const {
    auto* db = static_cast<sqlite3*>(db_);
    Stmt q(db, "SELECT success, error_category, error_message, collected_at "
               "FROM server_run_status WHERE run_id=?1 AND server_id=?2");
    q.bind_int(1, run_id);
    q.bind_text(2, server_id);
    if (!q.step()) {
        return std::nullopt;
    }
    ServerRunStatusRecord s;
    s.server_id = server_id;
    s.success = q.column_int(0) != 0;
    s.error_category = q.column_text(1);
    s.error_message = q.column_text(2);
    s.collected_at = q.column_text(3);
    return s;
}

void Database::replace_snapshots(std::int64_t run_id,
                                 const std::string& server_id,
                                 const std::vector<SnapshotRecord>& snapshots) {
    auto* db = static_cast<sqlite3*>(db_);

    // Enforce "no snapshots for a failed server" at the boundary: a successful
    // server status must already exist for (run_id, server_id). The caller
    // records success first, then writes snapshots; a missing or failed status
    // means the snapshot write is refused.
    {
        Stmt q(db, "SELECT success FROM server_run_status WHERE run_id=?1 AND server_id=?2");
        q.bind_int(1, run_id);
        q.bind_text(2, server_id);
        if (!q.step()) {
            throw DatabaseError(
                "database: replace_snapshots requires a recorded server status for the run");
        }
        if (q.column_int(0) == 0) {
            throw DatabaseError(
                "database: replace_snapshots refused because the server did not succeed");
        }
    }
    // Boundary validation BEFORE any deletion so invalid input never mutates
    // the stored history (a coherent per-server snapshot transaction).
    validate_snapshot_rows(server_id, snapshots);

    begin_transaction(db);
    try {
        {
            Stmt del(db, "DELETE FROM traffic_snapshots WHERE run_id=?1 AND server_id=?2");
            del.bind_int(1, run_id);
            del.bind_text(2, server_id);
            (void)del.step();
        }
        {
            Stmt ins(db, "INSERT INTO traffic_snapshots (run_id, server_id, entity_type, "
                         "inbound_id, client_email, display_name, enabled, up_bytes, "
                         "down_bytes, total_bytes) VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10)");
            for (const SnapshotRecord& s : snapshots) {
                ins.reset();
                ins.bind_int(1, run_id);
                ins.bind_text(2, server_id);
                ins.bind_text(3, s.entity_type);
                ins.bind_int(4, s.inbound_id);
                ins.bind_text(5, s.client_email);  // empty for inbound rows
                ins.bind_text(6, s.display_name);
                ins.bind_int(7, s.enabled ? 1 : 0);
                ins.bind_text(8, u64_text(s.up_bytes));
                ins.bind_text(9, u64_text(s.down_bytes));
                ins.bind_text(10, u64_text(s.total_bytes));
                (void)ins.step();
            }
        }
        commit_transaction(db);
    } catch (...) {
        rollback_transaction(db);
        throw;
    }
}

void Database::save_successful_collection(std::int64_t run_id,
                                          const std::string& server_id,
                                          const std::string& collected_at,
                                          const std::vector<SnapshotRecord>& snapshots) {
    auto* db = static_cast<sqlite3*>(db_);

    // Same boundary validation as replace_snapshots, before any mutation.
    validate_snapshot_rows(server_id, snapshots);

    // One transaction: the success status AND the snapshot replacement are
    // atomic. If either fails, both roll back — a malformed collection can
    // never leave a success status behind or partially replace snapshots, so a
    // re-run will simply re-collect the server (CLAUDE.md 3.5).
    begin_transaction(db);
    try {
        {
            Stmt u(db, "INSERT INTO server_run_status (run_id, server_id, success, "
                       "error_category, error_message, collected_at) "
                       "VALUES (?1,?2,1,'','',?3) "
                       "ON CONFLICT(run_id, server_id) DO UPDATE SET "
                       "success=1, error_category='', error_message='', "
                       "collected_at=excluded.collected_at");
            u.bind_int(1, run_id);
            u.bind_text(2, server_id);
            u.bind_text(3, collected_at);
            (void)u.step();
        }
        {
            Stmt del(db, "DELETE FROM traffic_snapshots WHERE run_id=?1 AND server_id=?2");
            del.bind_int(1, run_id);
            del.bind_text(2, server_id);
            (void)del.step();
        }
        {
            Stmt ins(db, "INSERT INTO traffic_snapshots (run_id, server_id, entity_type, "
                         "inbound_id, client_email, display_name, enabled, up_bytes, "
                         "down_bytes, total_bytes) VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10)");
            for (const SnapshotRecord& s : snapshots) {
                ins.reset();
                ins.bind_int(1, run_id);
                ins.bind_text(2, server_id);
                ins.bind_text(3, s.entity_type);
                ins.bind_int(4, s.inbound_id);
                ins.bind_text(5, s.client_email);  // empty for inbound rows
                ins.bind_text(6, s.display_name);
                ins.bind_int(7, s.enabled ? 1 : 0);
                ins.bind_text(8, u64_text(s.up_bytes));
                ins.bind_text(9, u64_text(s.down_bytes));
                ins.bind_text(10, u64_text(s.total_bytes));
                (void)ins.step();
            }
        }
        commit_transaction(db);
    } catch (...) {
        rollback_transaction(db);
        throw;
    }
}

std::optional<ServerSnapshot> Database::load_previous_baseline(
    const std::string& report_date, const std::string& server_id) const {
    // Exact immediately-previous Asia/Shanghai date only; a two-days-ago (or
    // same-day) snapshot is deliberately not a baseline.
    const std::string prev = previous_report_date(report_date);
    auto* db = static_cast<sqlite3*>(db_);

    std::int64_t prev_run_id = 0;
    {
        Stmt q(db, "SELECT id FROM report_runs WHERE report_date=?1");
        q.bind_text(1, prev);
        if (!q.step()) {
            return std::nullopt;  // no previous-day run at all
        }
        prev_run_id = q.column_int(0);
    }
    {
        Stmt q(db, "SELECT success FROM server_run_status WHERE run_id=?1 AND server_id=?2");
        q.bind_int(1, prev_run_id);
        q.bind_text(2, server_id);
        if (!q.step()) {
            return std::nullopt;  // server had no recorded outcome
        }
        if (q.column_int(0) == 0) {
            return std::nullopt;  // that server failed the previous day
        }
    }

    ServerSnapshot snap;
    snap.server_id = server_id;
    Stmt q(db, "SELECT entity_type, inbound_id, client_email, display_name, enabled, "
               "up_bytes, down_bytes, total_bytes FROM traffic_snapshots "
               "WHERE run_id=?1 AND server_id=?2 "
               "ORDER BY entity_type DESC, inbound_id, client_email");
    q.bind_int(1, prev_run_id);
    q.bind_text(2, server_id);
    while (q.step()) {
        SnapshotRecord r;
        r.server_id = server_id;
        r.entity_type = q.column_text(0);
        r.inbound_id = q.column_int(1);
        r.client_email = q.column_text(2);
        r.display_name = q.column_text(3);
        r.enabled = q.column_int(4) != 0;
        r.up_bytes = parse_u64(q.column_text(5));
        r.down_bytes = parse_u64(q.column_text(6));
        r.total_bytes = parse_u64(q.column_text(7));
        snap.entities.push_back(std::move(r));
    }
    return snap;
}

bool Database::has_run_before(const std::string& report_date) const {
    auto* db = static_cast<sqlite3*>(db_);
    Stmt q(db, "SELECT 1 FROM report_runs WHERE report_date <= ?1 LIMIT 1");
    q.bind_text(1, report_date);
    return q.step();
}

ServerSnapshot Database::load_snapshots(std::int64_t run_id,
                                        const std::string& server_id) const {
    // rowid order == the replace_snapshots insertion order, so the returned
    // rows reconstruct the original server traffic exactly (each inbound row
    // followed by its client rows), keeping re-run report content identical to
    // the first run.
    auto* db = static_cast<sqlite3*>(db_);
    ServerSnapshot snap;
    snap.server_id = server_id;
    Stmt q(db, "SELECT entity_type, inbound_id, client_email, display_name, enabled, "
               "up_bytes, down_bytes, total_bytes FROM traffic_snapshots "
               "WHERE run_id=?1 AND server_id=?2 ORDER BY rowid");
    q.bind_int(1, run_id);
    q.bind_text(2, server_id);
    while (q.step()) {
        SnapshotRecord r;
        r.server_id = server_id;
        r.entity_type = q.column_text(0);
        r.inbound_id = q.column_int(1);
        r.client_email = q.column_text(2);
        r.display_name = q.column_text(3);
        r.enabled = q.column_int(4) != 0;
        r.up_bytes = parse_u64(q.column_text(5));
        r.down_bytes = parse_u64(q.column_text(6));
        r.total_bytes = parse_u64(q.column_text(7));
        snap.entities.push_back(std::move(r));
    }
    return snap;
}

int Database::mark_delivery_sending(std::int64_t run_id, const DeliveryRecord& record) {
    auto* db = static_cast<sqlite3*>(db_);

    // The crash-window marker: this call happens BEFORE the network send. The
    // stored row keeps the exact content hash and part layout of what is about
    // to be sent, with attempt_count incremented over any stored value.
    //
    // A 'sent' row is terminal even here: matching content is a no-op (the
    // caller should have skipped it); mismatched content is refused loudly so
    // a part that was already delivered can never be rewritten or re-sent.
    int attempts = 0;
    {
        Stmt q(db, "SELECT part_count, content_hash, status, attempt_count "
                   "FROM telegram_deliveries WHERE run_id=?1 AND part_index=?2");
        q.bind_int(1, run_id);
        q.bind_int(2, record.part_index);
        if (q.step()) {
            const std::string existing_status = q.column_text(2);
            if (existing_status == "sent") {
                if (q.column_int(0) != record.part_count ||
                    q.column_text(1) != record.content_hash) {
                    throw DatabaseError(
                        "database: refusing to rearm a sent delivery part with "
                        "different content or part layout");
                }
                return static_cast<int>(q.column_int(3));  // already sent, nothing to do
            }
            attempts = static_cast<int>(q.column_int(3));
        }
    }

    const int new_attempts = attempts + 1;
    Stmt u(db, "INSERT INTO telegram_deliveries (run_id, part_index, part_count, "
               "content_hash, status, telegram_message_id, attempt_count, last_error, "
               "sent_at) VALUES (?1,?2,?3,?4,'sending',NULL,?5,'','') "
               "ON CONFLICT(run_id, part_index) DO UPDATE SET "
               "part_count=excluded.part_count, content_hash=excluded.content_hash, "
               "status='sending', telegram_message_id=NULL, "
               "attempt_count=excluded.attempt_count, last_error='', sent_at=''");
    u.bind_int(1, run_id);
    u.bind_int(2, record.part_index);
    u.bind_int(3, record.part_count);
    u.bind_text(4, record.content_hash);
    u.bind_int(5, new_attempts);
    (void)u.step();
    return new_attempts;
}

void Database::upsert_delivery(std::int64_t run_id, const DeliveryRecord& record) {
    auto* db = static_cast<sqlite3*>(db_);

    // "sent" is terminal at the DB boundary: an ordinary upsert must never
    // rearm a sent part back to pending/failed, and the same part index must
    // not be rewritten with different content or layout (that would let the
    // orchestrator silently duplicate or mis-map an already-delivered part).
    {
        Stmt q(db, "SELECT part_count, content_hash, status FROM telegram_deliveries "
                   "WHERE run_id=?1 AND part_index=?2");
        q.bind_int(1, run_id);
        q.bind_int(2, record.part_index);
        if (q.step()) {
            const std::string existing_status = q.column_text(2);
            if (existing_status == "sent") {
                if (q.column_int(0) != record.part_count ||
                    q.column_text(1) != record.content_hash) {
                    throw DatabaseError(
                        "database: refusing to rewrite a sent delivery part with "
                        "different content or part layout");
                }
                return;  // keep sent and the original message metadata
            }
        }
    }

    Stmt u(db, "INSERT INTO telegram_deliveries (run_id, part_index, part_count, "
               "content_hash, status, telegram_message_id, attempt_count, last_error, "
               "sent_at) VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9) "
               "ON CONFLICT(run_id, part_index) DO UPDATE SET "
               "part_count=excluded.part_count, content_hash=excluded.content_hash, "
               "status=excluded.status, telegram_message_id=excluded.telegram_message_id, "
               "attempt_count=excluded.attempt_count, last_error=excluded.last_error, "
               "sent_at=excluded.sent_at");
    u.bind_int(1, run_id);
    u.bind_int(2, record.part_index);
    u.bind_int(3, record.part_count);
    u.bind_text(4, record.content_hash);
    u.bind_text(5, record.status);
    if (record.telegram_message_id.has_value()) {
        u.bind_int(6, *record.telegram_message_id);
    } else {
        u.bind_null(6);
    }
    u.bind_int(7, record.attempt_count);
    u.bind_text(8, record.last_error);
    u.bind_text(9, record.sent_at);
    (void)u.step();
}


void Database::reconcile_retryable_deliveries(
    std::int64_t run_id, const std::vector<DeliveryRecord>& records) {
    auto* db = static_cast<sqlite3*>(db_);
    begin_transaction(db);
    try {
        { Stmt q(db, "SELECT status FROM telegram_deliveries WHERE run_id=?1"); q.bind_int(1, run_id);
          while (q.step()) { const auto status=q.column_text(0); if (status != "failed" && status != "pending") throw DatabaseError("database: retryable delivery reconciliation refused accepted or ambiguous row"); } }
        { Stmt del(db, "DELETE FROM telegram_deliveries WHERE run_id=?1 AND part_index>?2"); del.bind_int(1,run_id); del.bind_int(2,static_cast<std::int64_t>(records.size())); (void)del.step(); }
        Stmt up(db, "INSERT INTO telegram_deliveries (run_id,part_index,part_count,content_hash,status,telegram_message_id,attempt_count,last_error,sent_at) VALUES (?1,?2,?3,?4,?5,NULL,0,'','') ON CONFLICT(run_id,part_index) DO UPDATE SET part_count=excluded.part_count,content_hash=excluded.content_hash,status=CASE WHEN telegram_deliveries.status='failed' THEN 'failed' ELSE 'pending' END,telegram_message_id=NULL,last_error='',sent_at='' ");
        for (const auto& r: records) { up.reset(); up.bind_int(1,run_id);up.bind_int(2,r.part_index);up.bind_int(3,r.part_count);up.bind_text(4,r.content_hash);up.bind_text(5,r.status);(void)up.step(); }
        commit_transaction(db);
    } catch (...) { rollback_transaction(db); throw; }
}

std::vector<DeliveryRecord> Database::load_deliveries(std::int64_t run_id) const {
    auto* db = static_cast<sqlite3*>(db_);
    std::vector<DeliveryRecord> out;
    Stmt q(db, "SELECT part_index, part_count, content_hash, status, telegram_message_id, "
               "attempt_count, last_error, sent_at FROM telegram_deliveries "
               "WHERE run_id=?1 ORDER BY part_index");
    q.bind_int(1, run_id);
    while (q.step()) {
        DeliveryRecord r;
        r.part_index = q.column_int(0);
        r.part_count = q.column_int(1);
        r.content_hash = q.column_text(2);
        r.status = q.column_text(3);
        if (!q.column_null(4)) {
            r.telegram_message_id = q.column_int(4);
        }
        r.attempt_count = static_cast<int>(q.column_int(5));
        r.last_error = q.column_text(6);
        r.sent_at = q.column_text(7);
        out.push_back(std::move(r));
    }
    return out;
}

}  // namespace xui
