// SQLite persistence tests (CLAUDE.md 9.5). Covers auto-init, schema version,
// one-run-per-report-date idempotency and crash recovery, per-server status,
// transactional snapshot replacement/rollback, uint64 boundary round-trip,
// exact previous-day baseline rules (success/failure/non-contiguous/absent),
// and Telegram delivery state for sent-skip/recovery.

#include "test_harness.hpp"
#include "xui_reporter/database.hpp"
#include "xui_reporter/delta_calculator.hpp"

#include <sqlite3.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace {

using xui::Database;
using xui::DatabaseError;
using xui::DeliveryRecord;
using xui::RunRecord;
using xui::ServerRunStatusRecord;
using xui::ServerSnapshot;
using xui::SnapshotRecord;
using xui::previous_report_date;

std::string unique_path() {
    static std::atomic<unsigned> n{0};
    std::string p = "xui_db_test_";
#ifdef _WIN32
    p += "p";
#else
    p += std::to_string(::getpid());
#endif
    p += "_" + std::to_string(n.fetch_add(1)) + ".db";
    return p;
}

// Creates (and cleans up) a temp DB file. `use_file` selects :memory: instead.
struct TempDb {
    std::string path;
    explicit TempDb(bool use_file = true)
        : path(use_file ? unique_path() : std::string(":memory:")) {}
    ~TempDb() {
        if (path == ":memory:") {
            return;
        }
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::filesystem::remove(path + "-wal", ec);
        std::filesystem::remove(path + "-shm", ec);
    }
};

SnapshotRecord inbound(std::int64_t id, std::string name, std::uint64_t up,
                       std::uint64_t down, std::uint64_t total, bool enabled = true) {
    SnapshotRecord r;
    r.entity_type = "inbound";
    r.inbound_id = id;
    r.display_name = std::move(name);
    r.enabled = enabled;
    r.up_bytes = up;
    r.down_bytes = down;
    r.total_bytes = total;
    return r;
}

SnapshotRecord client(std::int64_t inbound_id, std::string email, std::uint64_t up,
                      std::uint64_t down, std::uint64_t total, bool enabled = true) {
    SnapshotRecord r;
    r.entity_type = "client";
    r.inbound_id = inbound_id;
    r.client_email = std::move(email);
    r.enabled = enabled;
    r.up_bytes = up;
    r.down_bytes = down;
    r.total_bytes = total;
    return r;
}

ServerRunStatusRecord ok_status(const std::string& sid) {
    ServerRunStatusRecord s;
    s.server_id = sid;
    s.success = true;
    s.collected_at = "2026-01-09T00:00:00Z";
    return s;
}

ServerRunStatusRecord failed_status(const std::string& sid, const std::string& cat,
                                    const std::string& msg) {
    ServerRunStatusRecord s;
    s.server_id = sid;
    s.success = false;
    s.error_category = cat;
    s.error_message = msg;
    s.collected_at = "2026-01-10T00:00:00Z";
    return s;
}

// Set a server's full day-1 baseline (status + snapshots) on `db` and complete
// the run. Returns the run id.
std::int64_t seed_day(Database& db, const std::string& date, const std::string& sid,
                      const std::vector<SnapshotRecord>& rows) {
    std::int64_t run = db.begin_run(date, "Asia/Shanghai", "");
    db.save_server_status(run, ok_status(sid));
    db.replace_snapshots(run, sid, rows);
    db.complete_run(run, "completed");
    return run;
}

std::size_t count_type(const ServerSnapshot& snap, const std::string& type) {
    std::size_t n = 0;
    for (const auto& e : snap.entities) {
        if (e.entity_type == type) {
            ++n;
        }
    }
    return n;
}

// Raw SQLite helpers (test-only, direct access to the file).
int exec_raw(sqlite3* db, const char* sql) {
    char* err = nullptr;
    int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
    sqlite3_free(err);
    return rc;
}

int count_rows(sqlite3* db, const char* sql) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
        throw std::runtime_error("test: count_rows prepare failed");
    }
    int n = 0;
    while (sqlite3_step(st) == SQLITE_ROW) {
        ++n;
    }
    sqlite3_finalize(st);
    return n;
}

}  // namespace

// --- schema initialization ---

TEST_CASE(db_auto_init_creates_schema_version_1) {
    TempDb tmp;
    {
        Database db(tmp.path);
        CHECK(db.schema_version() == 1);
    }
}

TEST_CASE(db_init_creates_all_tables) {
    TempDb tmp;
    Database db(tmp.path);
    sqlite3* raw = nullptr;
    CHECK(sqlite3_open(tmp.path.c_str(), &raw) == SQLITE_OK);
    CHECK(exec_raw(raw, "SELECT count(*) FROM sqlite_master WHERE type='table' AND name='schema_version'") == SQLITE_OK);
    CHECK(count_rows(raw, "SELECT name FROM sqlite_master WHERE type='table' AND name IN "
                          "('schema_version','report_runs','server_run_status','traffic_snapshots','telegram_deliveries')") == 5);
    sqlite3_close(raw);
}

TEST_CASE(db_open_invalid_path_throws) {
    bool threw = false;
    try {
        Database db("/nonexistent-xyz-dir/xui-traffic.db");
    } catch (const DatabaseError&) {
        threw = true;
    }
    CHECK(threw);
}

TEST_CASE(db_newer_schema_version_rejected) {
    TempDb tmp;
    {
        Database db(tmp.path);  // creates v1
    }
    {
        sqlite3* raw = nullptr;
        CHECK(sqlite3_open(tmp.path.c_str(), &raw) == SQLITE_OK);
        CHECK(exec_raw(raw, "UPDATE schema_version SET version=2") == SQLITE_OK);
        sqlite3_close(raw);
    }
    bool threw = false;
    try {
        Database db(tmp.path);
    } catch (const DatabaseError&) {
        threw = true;
    }
    CHECK(threw);
}

// --- run lifecycle / idempotency ---

TEST_CASE(db_begin_run_creates_running_run) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "");
    CHECK(run != 0);
    auto rec = db.get_run(run);
    CHECK(rec.has_value());
    CHECK(rec->report_date == "2026-01-10");
    CHECK(rec->timezone == "Asia/Shanghai");
    CHECK(rec->status == "running");
    CHECK(!rec->started_at.empty());
    CHECK(rec->finished_at.empty());
}

TEST_CASE(db_begin_run_same_date_recovers_same_run) {
    Database db(":memory:");
    std::int64_t a = db.begin_run("2026-01-10", "Asia/Shanghai", "");
    std::int64_t b = db.begin_run("2026-01-10", "Asia/Shanghai", "");
    CHECK(a == b);
    CHECK(db.get_run_by_date("2026-01-10").has_value());
    CHECK(db.get_run_by_date("2026-01-10")->id == a);
}

TEST_CASE(db_begin_run_different_dates_distinct) {
    Database db(":memory:");
    std::int64_t a = db.begin_run("2026-01-09", "Asia/Shanghai", "");
    std::int64_t b = db.begin_run("2026-01-10", "Asia/Shanghai", "");
    CHECK(a != b);
}

TEST_CASE(db_report_date_unique_constraint_enforced) {
    TempDb tmp;
    Database db(tmp.path);
    db.begin_run("2026-01-10", "Asia/Shanghai", "");
    sqlite3* raw = nullptr;
    CHECK(sqlite3_open(tmp.path.c_str(), &raw) == SQLITE_OK);
    int rc = exec_raw(raw, "INSERT INTO report_runs "
                           "(report_date, started_at, timezone, status, created_at) "
                           "VALUES ('2026-01-10', '2026-01-10T00:00:00Z', "
                           "'Asia/Shanghai', 'running', '2026-01-10T00:00:00Z')");
    CHECK(rc == SQLITE_CONSTRAINT);
    sqlite3_close(raw);
}

TEST_CASE(db_complete_run_sets_status_and_finished_at) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "");
    db.complete_run(run, "completed");
    auto rec = db.get_run(run);
    CHECK(rec->status == "completed");
    CHECK(!rec->finished_at.empty());
}

TEST_CASE(db_crash_recovery_keeps_run_and_snapshots) {
    TempDb tmp;
    std::int64_t run = 0;
    {
        Database db(tmp.path);
        run = db.begin_run("2026-01-09", "Asia/Shanghai", "");
        db.save_server_status(run, ok_status("vps-hk-01"));
        db.replace_snapshots(run, "vps-hk-01", {inbound(1, "HK", 10, 20, 30)});
        // no complete_run: simulate a crash mid-run
    }
    Database db(tmp.path);
    std::int64_t recovered = db.begin_run("2026-01-09", "Asia/Shanghai", "");
    CHECK(recovered == run);
    auto rec = db.get_run(recovered);
    CHECK(rec->status == "running");
    // Baseline policy: the exact previous-day SERVER SUCCESS is the validity
    // gate, not the report-run completion marker. This run was interrupted
    // (status "running", no finished_at) yet its per-server snapshot
    // transaction is coherent, so it is still a valid baseline for the next
    // day and supports crash recovery.
    auto bl = db.load_previous_baseline("2026-01-10", "vps-hk-01");
    CHECK(bl.has_value());
    CHECK(count_type(*bl, "inbound") == 1);
}

// --- per-server status ---

TEST_CASE(db_server_status_roundtrip) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "");
    db.save_server_status(run, ok_status("vps-a"));
    auto s = db.get_server_status(run, "vps-a");
    CHECK(s.has_value());
    CHECK(s->success);
    CHECK(s->error_category.empty());
    CHECK(s->collected_at == "2026-01-09T00:00:00Z");
    CHECK(!db.get_server_status(run, "vps-b").has_value());
}

TEST_CASE(db_server_status_failed_roundtrip) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "");
    db.save_server_status(run, failed_status("vps-a", "login_failed", "login failed (HTTP 401)"));
    auto s = db.get_server_status(run, "vps-a");
    CHECK(s.has_value());
    CHECK(!s->success);
    CHECK(s->error_category == "login_failed");
    CHECK(s->error_message == "login failed (HTTP 401)");
}

TEST_CASE(db_server_status_upsert_replaces_row) {
    TempDb tmp;
    Database db(tmp.path);
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "");
    db.save_server_status(run, ok_status("vps-a"));
    db.save_server_status(run, failed_status("vps-a", "timeout", "timed out"));
    sqlite3* raw = nullptr;
    CHECK(sqlite3_open(tmp.path.c_str(), &raw) == SQLITE_OK);
    CHECK(count_rows(raw, "SELECT 1 FROM server_run_status WHERE run_id=1 AND server_id='vps-a'") == 1);
    sqlite3_close(raw);
    auto s = db.get_server_status(run, "vps-a");
    CHECK(!s->success);
}

// --- snapshot replacement / uint64 boundary ---

TEST_CASE(db_snapshots_roundtrip_including_uint64_max) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-09", "Asia/Shanghai", "");
    db.save_server_status(run, ok_status("vps-hk-01"));
    db.replace_snapshots(run, "vps-hk-01",
                         {inbound(1, "HK-VLESS", UINT64_MAX, UINT64_MAX - 1, UINT64_MAX),
                          client(1, "alice@example", 100, 200, 300)});
    db.complete_run(run, "completed");

    db.begin_run("2026-01-10", "Asia/Shanghai", "");
    auto bl = db.load_previous_baseline("2026-01-10", "vps-hk-01");
    CHECK(bl.has_value());
    CHECK(count_type(*bl, "inbound") == 1);
    CHECK(count_type(*bl, "client") == 1);
    const SnapshotRecord* in = nullptr;
    for (const auto& e : bl->entities) {
        if (e.entity_type == "inbound") {
            in = &e;
        }
    }
    CHECK(in != nullptr);
    CHECK(in->up_bytes == UINT64_MAX);
    CHECK(in->down_bytes == UINT64_MAX - 1);
    CHECK(in->total_bytes == UINT64_MAX);
    CHECK(in->display_name == "HK-VLESS");
}

TEST_CASE(db_replace_snapshots_is_idempotent_no_duplicates) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-09", "Asia/Shanghai", "");
    db.save_server_status(run, ok_status("vps"));
    std::vector<SnapshotRecord> rows = {inbound(1, "IN", 10, 20, 30),
                                        client(1, "c@example", 1, 2, 3)};
    db.replace_snapshots(run, "vps", rows);
    db.replace_snapshots(run, "vps", rows);   // same batch again
    db.complete_run(run, "completed");

    db.begin_run("2026-01-10", "Asia/Shanghai", "");
    auto bl = db.load_previous_baseline("2026-01-10", "vps");
    CHECK(bl.has_value());
    CHECK(count_type(*bl, "inbound") == 1);   // not 2
    CHECK(count_type(*bl, "client") == 1);
}

TEST_CASE(db_replace_snapshots_is_scoped_per_server) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-09", "Asia/Shanghai", "");
    db.save_server_status(run, ok_status("vps-a"));
    db.save_server_status(run, ok_status("vps-b"));
    db.replace_snapshots(run, "vps-a", {inbound(1, "A", 1, 1, 2)});
    db.replace_snapshots(run, "vps-b", {inbound(1, "B", 3, 3, 6)});
    db.replace_snapshots(run, "vps-a", {inbound(1, "A2", 9, 9, 18)});  // replace A only
    db.complete_run(run, "completed");

    db.begin_run("2026-01-10", "Asia/Shanghai", "");
    auto bl_a = db.load_previous_baseline("2026-01-10", "vps-a");
    CHECK(bl_a.has_value());
    CHECK(bl_a->entities[0].display_name == "A2");   // replaced
    auto bl_b = db.load_previous_baseline("2026-01-10", "vps-b");
    CHECK(bl_b.has_value());
    CHECK(bl_b->entities[0].display_name == "B");    // untouched
}

TEST_CASE(db_replace_snapshots_empty_list_clears_server_rows) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-09", "Asia/Shanghai", "");
    db.save_server_status(run, ok_status("vps"));
    db.replace_snapshots(run, "vps", {inbound(1, "IN", 10, 20, 30)});
    db.replace_snapshots(run, "vps", {});   // server now has no inbounds
    db.complete_run(run, "completed");

    db.begin_run("2026-01-10", "Asia/Shanghai", "");
    auto bl = db.load_previous_baseline("2026-01-10", "vps");
    CHECK(bl.has_value());
    CHECK(bl->entities.empty());
}

TEST_CASE(db_transaction_rollback_preserves_prior_snapshots) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-09", "Asia/Shanghai", "");
    db.save_server_status(run, ok_status("vps"));
    db.replace_snapshots(run, "vps", {inbound(1, "IN-1", 10, 20, 30),
                                      client(1, "alice@example", 1, 2, 3)});

    // A batch with a duplicate entity key violates the PK on the second row.
    // The whole replacement must roll back, keeping the original rows.
    std::vector<SnapshotRecord> bad = {inbound(1, "NEW", 100, 200, 300),
                                       inbound(1, "DUP", 400, 500, 900)};
    bool threw = false;
    try {
        db.replace_snapshots(run, "vps", bad);
    } catch (const DatabaseError&) {
        threw = true;
    }
    CHECK(threw);

    db.complete_run(run, "completed");
    db.begin_run("2026-01-10", "Asia/Shanghai", "");
    auto bl = db.load_previous_baseline("2026-01-10", "vps");
    CHECK(bl.has_value());
    CHECK(count_type(*bl, "inbound") == 1);
    CHECK(bl->entities[0].display_name == "IN-1");   // original preserved
    CHECK(bl->entities[0].up_bytes == 10);
}

TEST_CASE(db_failed_server_keeps_prior_success_data) {
    Database db(":memory:");
    // day 1: server succeeds with snapshots
    db.begin_run("2026-01-09", "Asia/Shanghai", "");
    seed_day(db, "2026-01-09", "vps", {inbound(1, "IN", 10, 20, 30)});
    // day 2: server fails; no replace_snapshots call
    std::int64_t run2 = db.begin_run("2026-01-10", "Asia/Shanghai", "");
    db.save_server_status(run2, failed_status("vps", "login_failed", "login failed (HTTP 401)"));
    db.complete_run(run2, "failed");

    // day 2's baseline is day 1 (history preserved), so day 2 delta can be
    // computed only for entities seen on day 1...
    auto bl = db.load_previous_baseline("2026-01-10", "vps");
    CHECK(bl.has_value());
    CHECK(count_type(*bl, "inbound") == 1);

    // ...but day 2 is NOT a baseline for day 3 (failed day must not propagate).
    auto bl3 = db.load_previous_baseline("2026-01-11", "vps");
    CHECK(!bl3.has_value());
}

// --- exact previous-day baseline lookup ---

TEST_CASE(db_previous_day_success_gives_baseline) {
    Database db(":memory:");
    seed_day(db, "2026-01-09", "vps-hk-01", {inbound(1, "HK", 10, 20, 30)});
    db.begin_run("2026-01-10", "Asia/Shanghai", "");
    auto bl = db.load_previous_baseline("2026-01-10", "vps-hk-01");
    CHECK(bl.has_value());
    CHECK(bl->server_id == "vps-hk-01");
    CHECK(count_type(*bl, "inbound") == 1);
}

TEST_CASE(db_no_previous_run_gives_no_baseline) {
    Database db(":memory:");
    db.begin_run("2026-01-10", "Asia/Shanghai", "");
    CHECK(!db.load_previous_baseline("2026-01-10", "vps-hk-01").has_value());
}

TEST_CASE(db_previous_server_failed_gives_no_baseline) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-09", "Asia/Shanghai", "");
    db.save_server_status(run, failed_status("vps", "timeout", "timed out"));
    db.complete_run(run, "failed");
    db.begin_run("2026-01-10", "Asia/Shanghai", "");
    CHECK(!db.load_previous_baseline("2026-01-10", "vps").has_value());
}

TEST_CASE(db_two_days_ago_snapshot_is_not_baseline) {
    Database db(":memory:");
    seed_day(db, "2026-01-08", "vps", {inbound(1, "OLD", 1, 1, 2)});
    db.begin_run("2026-01-10", "Asia/Shanghai", "");
    // exact previous day (01-09) has no run: 01-08 must NOT be used as baseline
    CHECK(!db.load_previous_baseline("2026-01-10", "vps").has_value());
}

TEST_CASE(db_same_day_snapshot_is_not_baseline) {
    Database db(":memory:");
    db.begin_run("2026-01-10", "Asia/Shanghai", "");
    db.save_server_status(db.get_run_by_date("2026-01-10")->id, ok_status("vps"));
    db.replace_snapshots(db.get_run_by_date("2026-01-10")->id, "vps",
                         {inbound(1, "TODAY", 5, 5, 10)});
    // baseline for 01-10 is 01-09, which does not exist
    CHECK(!db.load_previous_baseline("2026-01-10", "vps").has_value());
}

TEST_CASE(db_baseline_only_lists_previous_entities) {
    Database db(":memory:");
    seed_day(db, "2026-01-09", "vps", {inbound(1, "IN-1", 10, 20, 30)});
    // current day has IN-1 and a new IN-2; baseline must only contain IN-1
    std::int64_t run2 = db.begin_run("2026-01-10", "Asia/Shanghai", "");
    db.save_server_status(run2, ok_status("vps"));
    db.replace_snapshots(run2, "vps", {inbound(1, "IN-1", 15, 25, 40),
                                       inbound(2, "IN-2", 1, 1, 2)});
    db.complete_run(run2, "completed");
    auto bl = db.load_previous_baseline("2026-01-10", "vps");
    CHECK(bl.has_value());
    CHECK(count_type(*bl, "inbound") == 1);   // IN-2 is new, not in baseline
    CHECK(bl->entities[0].inbound_id == 1);
}

TEST_CASE(db_previous_date_roundtrip_matches_db_helper) {
    CHECK(previous_report_date("2026-01-10") == "2026-01-09");
    CHECK(previous_report_date("2026-03-01") == "2026-02-28");
    CHECK(previous_report_date("2024-03-01") == "2024-02-29");
    CHECK(previous_report_date("2026-01-01") == "2025-12-31");
}

// --- delivery state / sent-skip & recovery ---

TEST_CASE(db_delivery_roundtrip) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "");

    DeliveryRecord sent;
    sent.part_index = 0;
    sent.part_count = 2;
    sent.content_hash = "hash-a";
    sent.status = "sent";
    sent.telegram_message_id = 12345;
    sent.attempt_count = 1;
    sent.sent_at = "2026-01-10T00:00:01Z";
    db.upsert_delivery(run, sent);

    DeliveryRecord pending;
    pending.part_index = 1;
    pending.part_count = 2;
    pending.content_hash = "hash-b";
    pending.status = "failed";
    pending.attempt_count = 3;
    pending.last_error = "telegram timeout";
    db.upsert_delivery(run, pending);

    auto parts = db.load_deliveries(run);
    CHECK(parts.size() == 2);
    CHECK(parts[0].part_index == 0);
    CHECK(parts[0].status == "sent");
    CHECK(parts[0].content_hash == "hash-a");
    CHECK(parts[0].telegram_message_id == 12345);
    CHECK(parts[0].attempt_count == 1);
    CHECK(!parts[0].sent_at.empty());
    CHECK(parts[1].part_index == 1);
    CHECK(parts[1].status == "failed");
    CHECK(parts[1].last_error == "telegram timeout");
    CHECK(parts[1].attempt_count == 3);
}

TEST_CASE(db_delivery_upsert_same_part_updates_not_duplicates) {
    TempDb tmp;
    Database db(tmp.path);
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "");

    DeliveryRecord a;
    a.part_index = 0;
    a.part_count = 1;
    a.content_hash = "h1";
    a.status = "pending";
    db.upsert_delivery(run, a);

    DeliveryRecord b = a;
    b.status = "sent";
    b.telegram_message_id = 999;
    b.attempt_count = 2;
    b.sent_at = "2026-01-10T00:00:02Z";
    db.upsert_delivery(run, b);

    sqlite3* raw = nullptr;
    CHECK(sqlite3_open(tmp.path.c_str(), &raw) == SQLITE_OK);
    CHECK(count_rows(raw, "SELECT 1 FROM telegram_deliveries WHERE run_id=1 AND part_index=0") == 1);
    sqlite3_close(raw);

    auto parts = db.load_deliveries(run);
    CHECK(parts.size() == 1);
    CHECK(parts[0].status == "sent");
    CHECK(parts[0].telegram_message_id == 999);
    CHECK(parts[0].attempt_count == 2);
    CHECK(parts[0].part_count == 1);
}

TEST_CASE(db_delivery_sent_parts_skippable_after_reopen) {
    TempDb tmp;
    std::int64_t run = 0;
    {
        Database db(tmp.path);
        run = db.begin_run("2026-01-10", "Asia/Shanghai", "");
        DeliveryRecord sent;
        sent.part_index = 0;
        sent.part_count = 2;
        sent.content_hash = "h";
        sent.status = "sent";
        sent.telegram_message_id = 55;
        db.upsert_delivery(run, sent);
    }
    Database db(tmp.path);   // process restart / systemd retry
    auto parts = db.load_deliveries(run);
    CHECK(parts.size() == 1);
    CHECK(parts[0].status == "sent");          // skip on re-run
    CHECK(parts[0].telegram_message_id == 55);  // idempotent: no duplicate send
}

// --- fix round 1: recovery lifecycle ---

TEST_CASE(db_recovery_refreshes_lifecycle_and_clears_finished) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "2026-01-10T00:00:00Z");
    db.complete_run(run, "completed");
    auto done = db.get_run(run);
    CHECK(done->status == "completed");
    CHECK(!done->finished_at.empty());

    // Same-day recovery must reset the lifecycle: running, started_at
    // refreshed, finished_at cleared.
    std::int64_t recovered = db.begin_run("2026-01-10", "Asia/Shanghai", "2026-01-10T00:00:00Z");
    CHECK(recovered == run);
    auto rec = db.get_run(recovered);
    CHECK(rec->status == "running");
    CHECK(rec->finished_at.empty());
    CHECK(!rec->started_at.empty());
    CHECK(rec->scheduled_at == "2026-01-10T00:00:00Z");
}

TEST_CASE(db_recovery_preserves_original_scheduled_at) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "ORIGINAL-SCHEDULE");
    std::int64_t recovered = db.begin_run("2026-01-10", "Asia/Shanghai", "DIFFERENT-SCHEDULE");
    CHECK(recovered == run);
    CHECK(db.get_run(run)->scheduled_at == "ORIGINAL-SCHEDULE");
}

// --- fix round 1: delivery sent-state monotonicity ---

TEST_CASE(db_delivery_sent_cannot_be_rearmed) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "");

    DeliveryRecord sent;
    sent.part_index = 0;
    sent.part_count = 1;
    sent.content_hash = "h";
    sent.status = "sent";
    sent.telegram_message_id = 77;
    sent.attempt_count = 2;
    sent.sent_at = "2026-01-10T00:00:01Z";
    db.upsert_delivery(run, sent);

    // An ordinary upsert must not rearm a sent part back to pending.
    DeliveryRecord rearm = sent;
    rearm.status = "pending";
    db.upsert_delivery(run, rearm);

    auto parts = db.load_deliveries(run);
    CHECK(parts.size() == 1);
    CHECK(parts[0].status == "sent");            // terminal, not rearmed
    CHECK(parts[0].telegram_message_id == 77);   // send metadata preserved
    CHECK(parts[0].sent_at == "2026-01-10T00:00:01Z");
    CHECK(parts[0].attempt_count == 2);
}

TEST_CASE(db_delivery_sent_hash_mismatch_throws) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "");

    DeliveryRecord sent;
    sent.part_index = 0;
    sent.part_count = 1;
    sent.content_hash = "hash-original";
    sent.status = "sent";
    db.upsert_delivery(run, sent);

    DeliveryRecord changed = sent;
    changed.content_hash = "hash-rewritten";
    bool threw = false;
    try {
        db.upsert_delivery(run, changed);
    } catch (const DatabaseError&) {
        threw = true;
    }
    CHECK(threw);
}

TEST_CASE(db_delivery_sent_part_count_mismatch_throws) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "");

    DeliveryRecord sent;
    sent.part_index = 0;
    sent.part_count = 2;
    sent.content_hash = "h";
    sent.status = "sent";
    db.upsert_delivery(run, sent);

    DeliveryRecord relaid = sent;
    relaid.part_count = 3;   // layout changed after the part was already sent
    bool threw = false;
    try {
        db.upsert_delivery(run, relaid);
    } catch (const DatabaseError&) {
        threw = true;
    }
    CHECK(threw);
}

// --- fix round 1: replace_snapshots requires a successful server status ---

TEST_CASE(db_replace_snapshots_rejects_missing_status) {
    TempDb tmp;
    Database db(tmp.path);
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "");
    // no server_run_status row recorded

    bool threw = false;
    try {
        db.replace_snapshots(run, "vps", {inbound(1, "X", 1, 1, 2)});
    } catch (const DatabaseError&) {
        threw = true;
    }
    CHECK(threw);

    sqlite3* raw = nullptr;
    CHECK(sqlite3_open(tmp.path.c_str(), &raw) == SQLITE_OK);
    CHECK(count_rows(raw, "SELECT 1 FROM traffic_snapshots") == 0);
    sqlite3_close(raw);
}

TEST_CASE(db_replace_snapshots_rejects_failed_status_preserves_history) {
    Database db(":memory:");
    seed_day(db, "2026-01-09", "vps", {inbound(1, "IN", 10, 20, 30)});

    // Day 2: the server failed, then a stray caller tries to write snapshots.
    std::int64_t run2 = db.begin_run("2026-01-10", "Asia/Shanghai", "");
    db.save_server_status(run2, failed_status("vps", "login_failed", "login failed (HTTP 401)"));

    bool threw = false;
    try {
        db.replace_snapshots(run2, "vps", {inbound(1, "IN", 99, 99, 198)});
    } catch (const DatabaseError&) {
        threw = true;
    }
    CHECK(threw);

    // Historical day-1 success data is untouched and still a valid baseline.
    auto bl = db.load_previous_baseline("2026-01-10", "vps");
    CHECK(bl.has_value());
    CHECK(bl->entities[0].display_name == "IN");
    CHECK(bl->entities[0].up_bytes == 10);
}

// --- fix round 1: complete_run terminal-status validation ---

TEST_CASE(db_complete_run_nonexistent_run_throws) {
    Database db(":memory:");
    bool threw = false;
    try {
        db.complete_run(99999, "completed");
    } catch (const DatabaseError&) {
        threw = true;
    }
    CHECK(threw);
}

TEST_CASE(db_complete_run_invalid_status_throws) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "");
    bool threw = false;
    try {
        db.complete_run(run, "banana");
    } catch (const DatabaseError&) {
        threw = true;
    }
    CHECK(threw);
    CHECK(db.get_run(run)->status == "running");   // unchanged
}

// --- fix round 1: snapshot boundary validation ---

TEST_CASE(db_replace_snapshots_empty_server_id_rejected) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "");
    db.save_server_status(run, ok_status("vps"));
    bool threw = false;
    try {
        db.replace_snapshots(run, "", {inbound(1, "IN", 1, 1, 2)});
    } catch (const DatabaseError&) {
        threw = true;
    }
    CHECK(threw);
}

TEST_CASE(db_replace_snapshots_row_server_id_mismatch_rejected) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "");
    db.save_server_status(run, ok_status("vps"));
    SnapshotRecord bad = inbound(1, "IN", 1, 1, 2);
    bad.server_id = "other-vps";
    bool threw = false;
    try {
        db.replace_snapshots(run, "vps", {bad});
    } catch (const DatabaseError&) {
        threw = true;
    }
    CHECK(threw);
}

TEST_CASE(db_replace_snapshots_client_without_email_rejected) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "");
    db.save_server_status(run, ok_status("vps"));
    SnapshotRecord bad = client(1, "alice@example", 1, 1, 2);
    bad.client_email = "";
    bool threw = false;
    try {
        db.replace_snapshots(run, "vps", {bad});
    } catch (const DatabaseError&) {
        threw = true;
    }
    CHECK(threw);
}

TEST_CASE(db_replace_snapshots_inbound_with_client_email_rejected) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "");
    db.save_server_status(run, ok_status("vps"));
    SnapshotRecord bad = inbound(1, "IN", 1, 1, 2);
    bad.client_email = "oops@example";
    bool threw = false;
    try {
        db.replace_snapshots(run, "vps", {bad});
    } catch (const DatabaseError&) {
        threw = true;
    }
    CHECK(threw);
}

TEST_CASE(db_replace_snapshots_unknown_entity_type_rejected) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "");
    db.save_server_status(run, ok_status("vps"));
    SnapshotRecord bad = inbound(1, "IN", 1, 1, 2);
    bad.entity_type = "server";
    bool threw = false;
    try {
        db.replace_snapshots(run, "vps", {bad});
    } catch (const DatabaseError&) {
        threw = true;
    }
    CHECK(threw);
}

TEST_CASE(db_replace_snapshots_bad_input_preserves_history) {
    Database db(":memory:");
    seed_day(db, "2026-01-09", "vps", {inbound(1, "IN", 10, 20, 30)});

    std::int64_t run2 = db.begin_run("2026-01-10", "Asia/Shanghai", "");
    db.save_server_status(run2, ok_status("vps"));
    SnapshotRecord bad = inbound(1, "NEW", 1, 1, 2);
    bad.client_email = "oops@example";
    bool threw = false;
    try {
        db.replace_snapshots(run2, "vps", {bad});
    } catch (const DatabaseError&) {
        threw = true;
    }
    CHECK(threw);

    auto bl = db.load_previous_baseline("2026-01-10", "vps");
    CHECK(bl.has_value());
    CHECK(bl->entities[0].display_name == "IN");   // unchanged history
}

TEST_CASE(db_has_run_before_distinguishes_first_vs_non_continuous) {
    Database db(":memory:");

    // No runs at all: nothing "before" any date.
    CHECK(!db.has_run_before("2026-01-08"));
    CHECK(!db.has_run_before("2026-01-09"));

    // One run on the 9th.
    seed_day(db, "2026-01-09", "vps", {inbound(1, "IN", 10, 20, 30)});
    CHECK(db.has_run_before("2026-01-09"));
    CHECK(db.has_run_before("2026-01-10"));
    // The 8th is before the only run -> false (nothing strictly prior).
    CHECK(!db.has_run_before("2026-01-08"));

    // Same-date runs only ever exist once (UNIQUE report_date), so "before"
    // always means an earlier calendar day.
    Database db2(":memory:");
    seed_day(db2, "2026-01-07", "vps", {inbound(1, "IN", 1, 1, 2)});
    seed_day(db2, "2026-01-09", "vps", {inbound(1, "IN", 2, 2, 4)});
    CHECK(db2.has_run_before("2026-01-08"));  // 7th exists, 8th does not
    CHECK(db2.has_run_before("2026-01-09"));
    CHECK(db2.has_run_before("2026-01-10"));
    CHECK(!db2.has_run_before("2026-01-06"));
}

TEST_CASE(db_load_snapshots_by_run) {
    Database db(":memory:");
    std::int64_t run = seed_day(db, "2026-01-09", "vps",
                                {inbound(1, "IN", 10, 20, 30),
                                 client(1, "a@x", 10, 20, 30)});

    const auto snap = db.load_snapshots(run, "vps");
    CHECK(snap.server_id == "vps");
    CHECK(snap.entities.size() == 2);
    CHECK(snap.entities[0].entity_type == "inbound");  // insertion order preserved
    CHECK(snap.entities[1].entity_type == "client");

    // A server with no rows yields an empty (valid) snapshot, never an error.
    const auto empty = db.load_snapshots(run, "other");
    CHECK(empty.server_id == "other");
    CHECK(empty.entities.empty());
}

// --- fix round 1: mark_delivery_sending (crash-window 'sending' state) ---

TEST_CASE(db_delivery_mark_sending_persists_before_send) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "");

    DeliveryRecord sending;
    sending.part_index = 0;
    sending.part_count = 2;
    sending.content_hash = "hash-1";
    const int attempt = db.mark_delivery_sending(run, sending);
    CHECK(attempt == 1);

    const auto parts = db.load_deliveries(run);
    CHECK(parts.size() == 1);
    CHECK(parts[0].status == "sending");  // exact hash/layout persisted up front
    CHECK(parts[0].part_index == 0);
    CHECK(parts[0].part_count == 2);
    CHECK(parts[0].content_hash == "hash-1");
    CHECK(parts[0].attempt_count == 1);
}

TEST_CASE(db_delivery_mark_sending_increments_prior_attempts) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "");

    DeliveryRecord failed;
    failed.part_index = 0;
    failed.part_count = 1;
    failed.content_hash = "h";
    failed.status = "failed";
    failed.attempt_count = 1;
    db.upsert_delivery(run, failed);

    DeliveryRecord sending;
    sending.part_index = 0;
    sending.part_count = 1;
    sending.content_hash = "h";
    const int attempt = db.mark_delivery_sending(run, sending);
    CHECK(attempt == 2);  // prior failed attempt + this one

    const auto parts = db.load_deliveries(run);
    CHECK(parts.size() == 1);
    CHECK(parts[0].status == "sending");
    CHECK(parts[0].attempt_count == 2);
}

TEST_CASE(db_delivery_mark_sending_never_rearms_sent) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "");

    DeliveryRecord sent;
    sent.part_index = 0;
    sent.part_count = 1;
    sent.content_hash = "h";
    sent.status = "sent";
    sent.telegram_message_id = 99;
    sent.attempt_count = 1;
    db.upsert_delivery(run, sent);

    // Matching content: marking sending is a safe no-op, sent stays terminal.
    DeliveryRecord sending;
    sending.part_index = 0;
    sending.part_count = 1;
    sending.content_hash = "h";
    const int attempt = db.mark_delivery_sending(run, sending);
    CHECK(attempt == 1);

    auto parts = db.load_deliveries(run);
    CHECK(parts.size() == 1);
    CHECK(parts[0].status == "sent");            // never rearmed
    CHECK(parts[0].telegram_message_id == 99);   // original metadata preserved
    CHECK(parts[0].attempt_count == 1);

    // Different content on a sent row is refused loudly.
    sending.content_hash = "different";
    bool threw = false;
    try {
        db.mark_delivery_sending(run, sending);
    } catch (const DatabaseError&) {
        threw = true;
    }
    CHECK(threw);
    parts = db.load_deliveries(run);
    CHECK(parts[0].status == "sent");
    CHECK(parts[0].telegram_message_id == 99);
}

// --- fix round 1: atomic save_successful_collection ---

TEST_CASE(db_save_successful_collection_writes_status_and_snapshots) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "");
    db.save_successful_collection(run, "vps", "2026-01-10T00:00:01Z",
                                  {inbound(1, "IN", 10, 20, 30),
                                   client(1, "a@x", 10, 20, 30)});

    const auto st = db.get_server_status(run, "vps");
    CHECK(st.has_value());
    CHECK(st->success);
    CHECK(st->collected_at == "2026-01-10T00:00:01Z");

    const auto snap = db.load_snapshots(run, "vps");
    CHECK(snap.entities.size() == 2);
}

TEST_CASE(db_save_successful_collection_replaces_prior_rows) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "");
    db.save_successful_collection(run, "vps", "t1",
                                  {inbound(1, "IN", 10, 20, 30),
                                   client(1, "a@x", 10, 20, 30)});
    // Same-day re-run: replaces, never duplicates.
    db.save_successful_collection(run, "vps", "t2",
                                  {inbound(1, "IN", 20, 40, 60),
                                   client(1, "a@x", 20, 40, 60)});

    const auto snap = db.load_snapshots(run, "vps");
    CHECK(snap.entities.size() == 2);
    CHECK(snap.entities[0].up_bytes == 20);
    CHECK(db.get_server_status(run, "vps")->collected_at == "t2");
}

TEST_CASE(db_save_successful_collection_rolls_back_on_invalid_rows) {
    TempDb tmp;
    Database db(tmp.path);
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "");

    // A client row without an email is rejected. NOTHING may survive: no
    // success status, no snapshots (fault injection proving atomicity).
    bool threw = false;
    try {
        db.save_successful_collection(run, "vps", "2026-01-10T00:00:01Z",
                                      {inbound(1, "IN", 10, 20, 30),
                                       client(1, "", 10, 20, 30)});
    } catch (const DatabaseError&) {
        threw = true;
    }
    CHECK(threw);
    CHECK(!db.get_server_status(run, "vps").has_value());  // status rolled back
    CHECK(db.load_snapshots(run, "vps").entities.empty());  // snapshots rolled back

    sqlite3* raw = nullptr;
    CHECK(sqlite3_open(tmp.path.c_str(), &raw) == SQLITE_OK);
    CHECK(count_rows(raw, "SELECT 1 FROM traffic_snapshots") == 0);
    CHECK(count_rows(raw, "SELECT 1 FROM server_run_status") == 0);
    sqlite3_close(raw);

    // Recovery: a later valid call persists fully (the run is not stuck).
    db.save_successful_collection(run, "vps", "2026-01-10T00:00:02Z",
                                  {inbound(1, "IN", 10, 20, 30),
                                   client(1, "a@x", 10, 20, 30)});
    CHECK(db.get_server_status(run, "vps")->success);
    CHECK(db.load_snapshots(run, "vps").entities.size() == 2);
}

TEST_CASE(db_save_successful_collection_rejects_foreign_server_row) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "");

    SnapshotRecord foreign = inbound(1, "IN", 1, 1, 2);
    foreign.server_id = "other";
    bool threw = false;
    try {
        db.save_successful_collection(run, "vps", "t", {foreign});
    } catch (const DatabaseError&) {
        threw = true;
    }
    CHECK(threw);
    CHECK(!db.get_server_status(run, "vps").has_value());
    CHECK(db.load_snapshots(run, "vps").entities.empty());
}

TEST_CASE(db_save_successful_collection_empty_server_id_rejected) {
    Database db(":memory:");
    std::int64_t run = db.begin_run("2026-01-10", "Asia/Shanghai", "");
    bool threw = false;
    try {
        db.save_successful_collection(run, "", "t", {inbound(1, "IN", 1, 1, 2)});
    } catch (const DatabaseError&) {
        threw = true;
    }
    CHECK(threw);
}

TEST_CASE(db_retryable_delivery_reconciliation_prunes_and_preserves_attempts) {
    Database db(":memory:");
    const auto run = db.begin_run("2026-01-10", "Asia/Shanghai", "");
    DeliveryRecord first;
    first.part_index = 1; first.part_count = 2; first.content_hash = "old-1";
    first.status = "failed"; first.attempt_count = 5; first.last_error = "rejected";
    db.upsert_delivery(run, first);
    DeliveryRecord second = first;
    second.part_index = 2; second.content_hash = "old-2"; second.attempt_count = 3;
    db.upsert_delivery(run, second);

    DeliveryRecord current;
    current.part_index = 1; current.part_count = 1; current.content_hash = "new-1";
    current.status = "pending";
    db.reconcile_retryable_deliveries(run, {current});
    const auto records = db.load_deliveries(run);
    CHECK(records.size() == 1);
    CHECK(records[0].part_index == 1);
    CHECK(records[0].part_count == 1);
    CHECK(records[0].content_hash == "new-1");
    CHECK(records[0].status == "failed");
    CHECK(records[0].attempt_count == 5);
}

TEST_MAIN()
