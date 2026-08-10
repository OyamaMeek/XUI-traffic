#pragma once

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace xui {

// Thrown for any SQLite operation failure. Messages are secret-safe: they may
// name the operation and the SQLite error text (no credential material is ever
// bound into SQL), never passwords, tokens, or cookies.
class DatabaseError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// One row of traffic_snapshots. For entity_type == "inbound", client_email is
// empty and inbound_id is the inbound's id. For entity_type == "client",
// inbound_id is the parent inbound id and client_email is the client's stable
// identifier. Byte counters are stored as decimal strings so the full unsigned
// 64-bit range survives SQLite's signed 64-bit INTEGER.
struct SnapshotRecord {
    std::string server_id;
    std::string entity_type;   // "inbound" | "client"
    std::int64_t inbound_id = 0;
    std::string client_email;
    std::string display_name;
    bool enabled = true;
    std::uint64_t up_bytes = 0;
    std::uint64_t down_bytes = 0;
    std::uint64_t total_bytes = 0;
};

struct ServerRunStatusRecord {
    std::string server_id;
    bool success = false;
    std::string error_category;  // empty when success
    std::string error_message;   // sanitized, empty when success
    std::string collected_at;    // ISO-8601 UTC timestamp
};

struct RunRecord {
    std::int64_t id = 0;
    std::string report_date;    // Asia/Shanghai date YYYY-MM-DD
    std::string scheduled_at;
    std::string started_at;
    std::string finished_at;    // empty until complete_run
    std::string timezone;
    std::string status;         // running | completed | failed
    std::string created_at;
};

struct DeliveryRecord {
    std::int64_t part_index = 0;
    std::int64_t part_count = 0;
    std::string content_hash;   // deterministic hash of the part content
    std::string status;         // pending | sending | sent | failed
    std::optional<std::int64_t> telegram_message_id;
    int attempt_count = 0;
    std::string last_error;     // sanitized
    std::string sent_at;        // ISO-8601, empty when not sent
};

// The snapshots of one server for one (previous) run. Empty `entities` is a
// valid, usable baseline: a server that succeeded but had zero inbounds.
struct ServerSnapshot {
    std::string server_id;
    std::vector<SnapshotRecord> entities;
};

// Owns one SQLite connection and a schema-versioned schema. Not thread-safe:
// the daily run is single-threaded. Only ids, report dates, display names,
// hashes and byte counters are stored — passwords and tokens never touch this
// class.
//
// Run semantics (CLAUDE.md 3.4/3.5):
//   - begin_run creates or recovers the single run row per report_date
//     (UNIQUE), so re-executing a formal run on the same day never creates a
//     second baseline;
//   - replace_snapshots is the only snapshot writer and it is transactional:
//     a failed replacement rolls back and preserves the previous rows; a
//     succeeded server replaces its own rows for the run, never another
//     server's;
//   - load_previous_baseline returns a baseline ONLY for the exact previous
//     Asia/Shanghai date AND only if that server succeeded that day, so a
//     failed or non-contiguous previous day yields no baseline;
//   - delivery rows are keyed by (run_id, part_index) so already-sent parts
//     can be skipped and pending/failed parts retried on a re-run.
class Database {
public:
    explicit Database(const std::string& path);
    ~Database();

    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;
    Database(Database&&) = delete;
    Database& operator=(Database&&) = delete;

    int schema_version() const;

    // --- run lifecycle ---
    // Create or recover the single run row for `report_date` (Asia/Shanghai
    // date YYYY-MM-DD, the report date of the day being run). A recovered run
    // returns the existing id, resets status to running, refreshes started_at,
    // and clears finished_at; the original scheduled_at is preserved.
    // `scheduled_at` is the intended 08:00 start time; `timezone` is the
    // configured timezone (both applied only when the run is first created).
    std::int64_t begin_run(const std::string& report_date,
                           const std::string& timezone,
                           const std::string& scheduled_at);

    // Mark the run finished. `status` must be a terminal value ("completed" or
    // "failed"); finished_at is set to now. Throws DatabaseError for an
    // invalid status or a run id that does not exist.
    void complete_run(std::int64_t run_id, const std::string& status);

    std::optional<RunRecord> get_run(std::int64_t run_id) const;
    std::optional<RunRecord> get_run_by_date(const std::string& report_date) const;

    // True when at least one run row exists with report_date <= `report_date`
    // (YYYY-MM-DD lexicographic compare). Lets the orchestrator distinguish a
    // genuinely first run (false, no runs anywhere before) from a
    // non-continuous baseline (true, but no exact previous-day run).
    bool has_run_before(const std::string& report_date) const;

    // --- per-server status ---
    // Record one server's collection outcome. Upserts on (run_id, server_id).
    void save_server_status(std::int64_t run_id, const ServerRunStatusRecord& status);
    std::optional<ServerRunStatusRecord> get_server_status(
        std::int64_t run_id, const std::string& server_id) const;

    // --- snapshots ---
    // Transactionally replace THIS server's snapshots for the run: delete the
    // server's existing rows for `run_id` and insert `snapshots` in one
    // transaction. On any failure the whole transaction rolls back and the
    // previous rows are preserved.
    //
    // Enforced at this boundary (CLAUDE.md 3.5 "no snapshots for a failed
    // server"): a successful server_run_status for (run_id, server_id) must
    // already exist — call save_server_status(success) first. Missing or
    // failed status, an empty server_id, a row whose non-empty server_id names
    // a different server, an unknown entity_type, a client row without
    // client_email, or an inbound row carrying a client_email all throw
    // DatabaseError before any row is deleted or inserted.
    void replace_snapshots(std::int64_t run_id,
                           const std::string& server_id,
                           const std::vector<SnapshotRecord>& snapshots);

    // Atomically persist a SUCCESSFUL collection: within one transaction,
    // upsert the success status for (run_id, server_id) and replace that
    // server's snapshot rows. Any validation or SQL failure rolls the whole
    // transaction back — neither a success status nor partial snapshots
    // survive — so a malformed collection can never advance the day's
    // baseline. The row validation is identical to replace_snapshots and runs
    // before any mutation. The formal run uses this; failed statuses use
    // save_server_status separately (CLAUDE.md 3.5 "no snapshots for a failed
    // server").
    void save_successful_collection(std::int64_t run_id,
                                    const std::string& server_id,
                                    const std::string& collected_at,
                                    const std::vector<SnapshotRecord>& snapshots);

    // Load the successful snapshot of `server_id` from the run dated exactly
    // one Asia/Shanghai day before `report_date`. Returns nullopt when the
    // previous-day run does not exist, that server failed that day, or only
    // older data exists (non-continuous baseline). Throws DatabaseError on
    // stored-data corruption and std::invalid_argument for a malformed date.
    std::optional<ServerSnapshot> load_previous_baseline(
        const std::string& report_date, const std::string& server_id) const;

    // Load ALL snapshot rows of `server_id` for `run_id` (entity_type DESC,
    // inbound_id, client_email order). Returns an empty-entities snapshot when
    // the server has no rows. Used to rebuild today's report on a same-day
    // re-run without re-collecting an already-succeeded server.
    ServerSnapshot load_snapshots(std::int64_t run_id, const std::string& server_id) const;

    // --- delivery state (Telegram idempotency) ---
    // Mark a delivery part as being sent, persisted BEFORE the network call.
    // This closes the crash window: if the process dies after Telegram
    // accepted the message but before the sent/failed transition, recovery
    // sees an unambiguous 'sending' row and must NOT auto-send (the remote may
    // already have it). Records the exact content hash and part layout,
    // increments attempt_count over any stored value, and never overwrites a
    // 'sent' row (matching content is a safe no-op; mismatched content throws
    // DatabaseError). Returns the persisted attempt count so the caller can
    // transition to sent/failed with the identical value.
    int mark_delivery_sending(std::int64_t run_id, const DeliveryRecord& record);

    // Record/update one delivery part. "sent" is terminal at this boundary:
    // upserting a part that was already sent is a no-op that preserves its
    // status and original message metadata, and throwing DatabaseError if the
    // incoming content_hash or part_count differs from the sent row (so a
    // re-run can never silently duplicate or mis-map an already-delivered
    // part). pending/failed parts remain mutable for retry bookkeeping.
    void upsert_delivery(std::int64_t run_id, const DeliveryRecord& record);
    std::vector<DeliveryRecord> load_deliveries(std::int64_t run_id) const;

    // Reconcile a freshly rendered layout only if every existing row is a
    // definitely-unsent pending/failed row. Rewrites those rows in one
    // transaction, preserves each retained part's attempt_count/history, and
    // deletes obsolete pending/failed rows when the new layout shrinks. Sent
    // and sending rows make this throw because remote acceptance is known or
    // ambiguous and must retain strict divergence protection.
    void reconcile_retryable_deliveries(std::int64_t run_id,
                                        const std::vector<DeliveryRecord>& records);

private:
    void* db_;  // sqlite3*
};

}  // namespace xui
