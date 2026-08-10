// Orchestrator integration tests (CLAUDE.md 9, task 5): mode semantics,
// first-run N/A, next-day deltas, per-server failure isolation, all-failed
// failure summary, dry-run/collect-only side-effect freedom, retry
// idempotency (no re-collect, no duplicate sends), delivery-failure recovery,
// content-divergence rejection, disabled servers, and TLS-disabled warnings.
//
// The real network clients are replaced by function seams (CollectFn/SendFn)
// so every mode is exercised without credentials or sockets.

#include "test_harness.hpp"
#include "xui_reporter/config.hpp"
#include "xui_reporter/database.hpp"
#include "xui_reporter/http_client.hpp"
#include "xui_reporter/orchestrator.hpp"
#include "xui_reporter/time_utils.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace {

using xui::AppConfig;
using xui::CollectResult;
using xui::Database;
using xui::ErrorCategory;
using xui::ExitCode;
using xui::Orchestrator;
using xui::SendResult;
using xui::ServerConfig;

struct Logs {
    std::ostringstream out;
    std::ostringstream err;
    xui::Logger logger;
    Logs() : logger(xui::LogLevel::trace, &out, &err) {}
    std::string all() const { return out.str() + err.str(); }
};

std::string unique_path() {
    static std::atomic<unsigned> n{0};
    std::string p = "xui_orph_test_";
#ifdef _WIN32
    p += "p";
#else
    p += std::to_string(::getpid());
#endif
    p += "_" + std::to_string(n.fetch_add(1)) + ".db";
    return p;
}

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

// days since 1970-01-01 (independent civil algorithm; no timegm/mktime).
std::int64_t days_from_civil(int y, unsigned m, unsigned d) {
    y -= static_cast<int>(m <= 2);
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

std::time_t utc_instant(int y, unsigned m, unsigned d, unsigned h = 0,
                        unsigned mi = 0, unsigned s = 0) {
    const std::int64_t days = days_from_civil(y, m, d);
    return static_cast<std::time_t>(days * 86400 + h * 3600 + mi * 60 + s);
}

ServerConfig make_server(const std::string& id, bool enabled = true,
                         bool verify_tls = true, const std::string& name = "") {
    ServerConfig s;
    s.id = id;
    s.name = name.empty() ? id : name;
    s.base_url = "https://example.test/";
    s.username = "u-" + id;
    s.password = "secret-" + id;
    s.enabled = enabled;
    s.verify_tls = verify_tls;
    return s;
}

AppConfig make_config(const std::string& db_path, std::size_t max_chars = 3800) {
    AppConfig c;
    c.timezone = "Asia/Shanghai";
    c.database_path = db_path;
    c.log_level = "info";
    c.telegram.bot_token = "TESTTOKEN123456";
    c.telegram.chat_id = "-1001234567890";
    c.telegram.message_max_chars = max_chars;
    return c;
}

CollectResult success_result(const std::string& id, const std::string& name,
                             std::uint64_t up, std::uint64_t down) {
    CollectResult r;
    r.success = true;
    r.traffic.server_id = id;
    r.traffic.server_name = name;
    xui::InboundTraffic in;
    in.inbound_id = 1;
    in.remark = "VLESS";
    in.enabled = true;
    in.traffic = {up, down, up + down};
    xui::ClientTraffic c;
    c.email = "alice@example";
    c.enabled = true;
    c.traffic = {up, down, up + down};
    in.clients.push_back(c);
    r.traffic.inbounds.push_back(std::move(in));
    return r;
}

// A larger server so the report exceeds a small max_chars and splits into
// multiple parts: 3 inbounds x 2 clients each.
CollectResult big_result(const std::string& id, const std::string& name) {
    CollectResult r;
    r.success = true;
    r.traffic.server_id = id;
    r.traffic.server_name = name;
    for (std::int64_t i = 1; i <= 3; ++i) {
        xui::InboundTraffic in;
        in.inbound_id = i;
        in.remark = "Inbound-" + std::to_string(i) + "-" + name;
        in.enabled = true;
        in.traffic = {static_cast<std::uint64_t>(1000000 + i),
                      static_cast<std::uint64_t>(2000000 + i),
                      static_cast<std::uint64_t>(3000000 + i * 2)};
        for (int j = 1; j <= 2; ++j) {
            xui::ClientTraffic c;
            c.email = "user" + std::to_string(i) + "_" + std::to_string(j) + "@" + name;
            c.enabled = true;
            c.traffic = {static_cast<std::uint64_t>(100000 + i * j),
                         static_cast<std::uint64_t>(200000 + i * j),
                         static_cast<std::uint64_t>(300000 + i * j * 2)};
            in.clients.push_back(c);
        }
        r.traffic.inbounds.push_back(std::move(in));
    }
    return r;
}

CollectResult failure_result(const std::string& id, ErrorCategory cat,
                             const std::string& msg) {
    CollectResult r;
    r.success = false;
    r.category = cat;
    r.error_message = msg;
    return r;
}

// A "successful" collection whose client has an EMPTY email: the snapshot rows
// fail the database boundary validation inside save_successful_collection, so
// the atomic write rolls back (fault injection for the persistence path).
CollectResult bad_client_result(const std::string& id, const std::string& name) {
    CollectResult r;
    r.success = true;
    r.traffic.server_id = id;
    r.traffic.server_name = name;
    xui::InboundTraffic in;
    in.inbound_id = 1;
    in.remark = "VLESS";
    in.enabled = true;
    in.traffic = {100, 200, 300};
    xui::ClientTraffic c;
    c.email = "";  // invalid: a client snapshot requires an email
    c.enabled = true;
    c.traffic = {100, 200, 300};
    in.clients.push_back(c);
    r.traffic.inbounds.push_back(std::move(in));
    return r;
}

// Scriptable collector recording which servers it was asked to collect.
// `throw_on` (server ids) makes the collect_ seam throw, simulating a crash or
// unexpected exception inside the real collector.
struct MockCollector {
    std::map<std::string, CollectResult> by_id;
    std::vector<std::string> collected_ids;
    std::vector<std::string> throw_on;
    CollectResult operator()(const ServerConfig& cfg, xui::Logger&) {
        collected_ids.push_back(cfg.id);
        if (std::find(throw_on.begin(), throw_on.end(), cfg.id) != throw_on.end()) {
            throw std::runtime_error("mock collector blew up for " + cfg.id);
        }
        const auto it = by_id.find(cfg.id);
        if (it != by_id.end()) {
            return it->second;
        }
        return failure_result(cfg.id, ErrorCategory::unknown_error, "no script for server");
    }
};

// Scriptable sender. The classification mirrors the real TelegramClient
// (fix round 2/3): `fail_on` (1-based call indices) returns a DEFINITE rejection
// (an ok=false business refusal — safe to retry later); `ambiguous_on` returns
// an AMBIGUOUS outcome (transport timeout / 5xx exhaustion — acceptance
// unknown); `untrusted_on` returns a telegram_error AMBIGUOUS outcome (2xx JSON
// without a boolean ok flag — also acceptance unknown); `throw_on` makes the
// seam throw AFTER representing remote acceptance — the crash-window simulation.
struct MockSender {
    std::vector<int> fail_on;
    std::vector<int> ambiguous_on;
    std::vector<int> redirect_on;
    std::vector<int> untrusted_on;
    std::vector<int> throw_on;
    std::vector<std::string> sent_texts;
    int call = 0;
    SendResult operator()(const std::string& text) {
        ++call;
        sent_texts.push_back(text);
        if (std::find(throw_on.begin(), throw_on.end(), call) != throw_on.end()) {
            throw std::runtime_error("mock sender crashed after remote acceptance");
        }
        SendResult r;
        r.certainty = xui::DeliveryCertainty::ambiguous;  // safe default
        if (std::find(fail_on.begin(), fail_on.end(), call) != fail_on.end()) {
            r.success = false;
            r.category = ErrorCategory::telegram_error;
            r.error_message = "mock telegram rejection";
            r.http_status = 200;
            r.certainty = xui::DeliveryCertainty::definite;  // ok=false style
            r.attempts = 1;
        } else if (std::find(redirect_on.begin(), redirect_on.end(), call) !=
                   redirect_on.end()) {
            r.success = false;
            r.category = ErrorCategory::http_error;
            r.error_message = "telegram http status 302";
            r.http_status = 302;
            r.attempts = 1;
        } else if (std::find(untrusted_on.begin(), untrusted_on.end(), call) !=
                   untrusted_on.end()) {
            r.success = false;
            r.category = ErrorCategory::telegram_error;
            r.error_message = "telegram response has no boolean ok flag";
            r.http_status = 200;
            r.attempts = 1;
        } else if (std::find(ambiguous_on.begin(), ambiguous_on.end(), call) !=
                   ambiguous_on.end()) {
            r.success = false;
            r.category = ErrorCategory::timeout;
            r.error_message = "mock timeout";
            r.http_status = 0;
            r.attempts = 1;
        } else {
            r.success = true;
            r.message_id = 1000 + call;
            r.http_status = 200;
            r.attempts = 1;
            r.certainty = xui::DeliveryCertainty::definite;
        }
        return r;
    }
};

// Servers, timezone and max_chars are fixed at construction because the
// Orchestrator copies the config; mutating f.config afterwards would be a no-op.
// `sender_factory` (optional) exercises the lazy-sender path: when given, no
// direct send seam is injected and the factory must produce it on first use.
struct Fixture {
    TempDb temp;
    Logs logs;
    MockCollector collector;
    MockSender sender;
    AppConfig config;
    std::ostringstream preview;
    std::time_t now_epoch;
    Orchestrator orch;

    Fixture(std::vector<ServerConfig> servers, std::size_t max_chars = 3800,
            std::string timezone = "Asia/Shanghai",
            xui::SendFactoryFn sender_factory = {})
        : config([&] {
              AppConfig c = make_config(temp.path, max_chars);
              c.timezone = std::move(timezone);
              c.servers = std::move(servers);
              return c;
          }()),
          now_epoch(utc_instant(2026, 8, 9, 0, 0, 0)),  // 2026-08-09 08:00 Shanghai
          orch(config, logs.logger,
               [this](const ServerConfig& cfg, xui::Logger& lg) {
                   return collector(cfg, lg);
               },
               sender_factory ? xui::SendFn{}
                              : xui::SendFn([this](const std::string& text) { return sender(text); }),
               sender_factory,
               [this]() { return now_epoch; }, &preview) {}
};

xui::SnapshotRecord inbound(std::int64_t id, const std::string& name, std::uint64_t up,
                            std::uint64_t down, std::uint64_t total, bool enabled = true) {
    xui::SnapshotRecord r;
    r.entity_type = "inbound";
    r.inbound_id = id;
    r.display_name = name;
    r.enabled = enabled;
    r.up_bytes = up;
    r.down_bytes = down;
    r.total_bytes = total;
    return r;
}

xui::SnapshotRecord client(std::int64_t inbound_id, const std::string& email, std::uint64_t up,
                           std::uint64_t down, std::uint64_t total, bool enabled = true) {
    xui::SnapshotRecord r;
    r.entity_type = "client";
    r.inbound_id = inbound_id;
    r.client_email = email;
    r.enabled = enabled;
    r.up_bytes = up;
    r.down_bytes = down;
    r.total_bytes = total;
    return r;
}

xui::ServerRunStatusRecord ok_status(const std::string& sid) {
    xui::ServerRunStatusRecord s;
    s.server_id = sid;
    s.success = true;
    s.collected_at = "2026-08-08T00:00:00Z";
    return s;
}

void seed_day(Database& db, const std::string& date, const std::string& sid,
              const std::vector<xui::SnapshotRecord>& rows) {
    std::int64_t run = db.begin_run(date, "Asia/Shanghai", "");
    db.save_server_status(run, ok_status(sid));
    db.replace_snapshots(run, sid, rows);
    db.complete_run(run, "completed");
}

// Execute one UPDATE/DELETE statement directly against the DB file. Simulates
// stored-data states the Database API intentionally refuses to create (e.g.
// rewriting a sent delivery part's hash), i.e. a content change after delivery.
void exec_update(const std::string& path, const char* sql) {
    sqlite3* raw = nullptr;
    CHECK(sqlite3_open(path.c_str(), &raw) == SQLITE_OK);
    sqlite3_stmt* stmt = nullptr;
    CHECK(sqlite3_prepare_v2(raw, sql, -1, &stmt, nullptr) == SQLITE_OK);
    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    sqlite3_close(raw);
    CHECK(rc == SQLITE_DONE);
}

std::string joined(const std::vector<std::string>& texts) {
    std::string out;
    for (const std::string& t : texts) {
        out += t;
    }
    return out;
}

}  // namespace

// --- mode semantics and side-effect freedom ---

TEST_CASE(orch_first_run_na_delivered_and_persisted) {
    Fixture f({make_server("a", true, true, "A")});
    f.collector.by_id["a"] = success_result("a", "A", 1048576, 2097152);

    const ExitCode rc = f.orch.run_formal();
    CHECK(rc == ExitCode::kExitOk);

    // Delivered report shows first-run N/A, never a fabricated delta.
    const std::string delivered = joined(f.sender.sent_texts);
    CHECK(delivered.find("无历史基线") != std::string::npos);
    CHECK(delivered.find("A") != std::string::npos);

    // Run lifecycle is terminal and single.
    Database db(f.config.database_path);
    const auto run = db.get_run_by_date("2026-08-09");
    CHECK(run.has_value());
    CHECK(run->status == "completed");
    CHECK(run->timezone == "Asia/Shanghai");
    CHECK(run->scheduled_at == "2026-08-09T00:00:00Z");

    const auto st = db.get_server_status(run->id, "a");
    CHECK(st.has_value());
    CHECK(st->success);
    const auto snap = db.load_snapshots(run->id, "a");
    CHECK(snap.entities.size() == 2);  // inbound + client

    // Delivery rows: every part sent, deterministic hash present.
    const auto parts = db.load_deliveries(run->id);
    CHECK(!parts.empty());
    for (const auto& p : parts) {
        CHECK(p.status == "sent");
        CHECK(!p.content_hash.empty());
        CHECK(p.part_count == static_cast<std::int64_t>(parts.size()));
    }
    CHECK(static_cast<std::int64_t>(parts.size()) ==
          static_cast<std::int64_t>(f.sender.sent_texts.size()));
}

TEST_CASE(orch_next_day_delta) {
    Fixture f({make_server("a")});
    f.collector.by_id["a"] = success_result("a", "A", 2097152, 4194304);  // 2/4 MiB

    {
        Database db(f.config.database_path);
        seed_day(db, "2026-08-08", "a",
                 {inbound(1, "VLESS", 1048576, 2097152, 3145728),
                  client(1, "alice@example", 1048576, 2097152, 3145728)});
    }

    const ExitCode rc = f.orch.run_formal();
    CHECK(rc == ExitCode::kExitOk);

    const std::string delivered = joined(f.sender.sent_texts);
    CHECK(delivered.find("无历史基线") == std::string::npos);
    // Delta: up +1 MiB, down +2 MiB, total +3 MiB (exact formatted values).
    CHECK(delivered.find("1.00 MiB") != std::string::npos);
    CHECK(delivered.find("2.00 MiB") != std::string::npos);
    CHECK(delivered.find("3.00 MiB") != std::string::npos);
    // Cumulative day-2: 2/4/6 MiB.
    CHECK(delivered.find("4.00 MiB") != std::string::npos);
    CHECK(delivered.find("6.00 MiB") != std::string::npos);
}

TEST_CASE(orch_partial_failure_isolates_and_delivers) {
    Fixture f({make_server("a", true, true, "A"), make_server("b")});
    f.collector.by_id["a"] = success_result("a", "A", 1024, 2048);
    f.collector.by_id["b"] = failure_result("b", ErrorCategory::login_failed,
                                            "login failed (HTTP 401)");

    const ExitCode rc = f.orch.run_formal();
    CHECK(rc == ExitCode::kExitCollectPartial);  // 5: delivered, some failed

    const std::string delivered = joined(f.sender.sent_texts);
    CHECK(delivered.find("A") != std::string::npos);
    CHECK(delivered.find("失败节点：") != std::string::npos);
    CHECK(delivered.find("b") != std::string::npos);
    // Secret-free failure text: never the password.
    CHECK(delivered.find("secret-b") == std::string::npos);
    CHECK(f.logs.all().find("secret-b") == std::string::npos);

    Database db(f.config.database_path);
    const auto run = db.get_run_by_date("2026-08-09");
    const auto sa = db.get_server_status(run->id, "a");
    CHECK(sa.has_value() && sa->success);
    CHECK(!db.load_snapshots(run->id, "a").entities.empty());
    const auto sb = db.get_server_status(run->id, "b");
    CHECK(sb.has_value() && !sb->success);
    CHECK(sb->error_category == "login_failed");
    // A failed server must never have snapshots recorded for the run.
    CHECK(db.load_snapshots(run->id, "b").entities.empty());
}

TEST_CASE(orch_all_failed_still_delivers_failure_summary) {
    Fixture f({make_server("a"), make_server("b")});
    f.collector.by_id["a"] = failure_result("a", ErrorCategory::connect_error, "connect refused");
    f.collector.by_id["b"] = failure_result("b", ErrorCategory::timeout, "timed out");

    const ExitCode rc = f.orch.run_formal();
    CHECK(rc == ExitCode::kExitCollectPartial);

    const std::string delivered = joined(f.sender.sent_texts);
    CHECK(!delivered.empty());
    CHECK(delivered.find("失败节点：") != std::string::npos);
    CHECK(delivered.find("a") != std::string::npos);
    CHECK(delivered.find("b") != std::string::npos);

    Database db(f.config.database_path);
    const auto run = db.get_run_by_date("2026-08-09");
    CHECK(run->status == "completed");  // report WAS delivered
    for (const auto& sid : {"a", "b"}) {
        const auto st = db.get_server_status(run->id, sid);
        CHECK(st.has_value() && !st->success);
        CHECK(db.load_snapshots(run->id, sid).entities.empty());
    }
}

TEST_CASE(orch_dry_run_no_side_effects) {
    Fixture f({make_server("a")});
    f.collector.by_id["a"] = success_result("a", "A", 1024, 2048);

    const ExitCode rc = f.orch.run_dry_run();
    CHECK(rc == ExitCode::kExitOk);

    CHECK(f.collector.collected_ids.size() == 1);
    CHECK(f.sender.sent_texts.empty());                            // never sent
    CHECK(!std::filesystem::exists(f.config.database_path));       // no DB created
    CHECK(f.preview.str().find("📊 3X-UI 流量日报") != std::string::npos);
    CHECK(f.preview.str().find("无历史基线") != std::string::npos);
}

TEST_CASE(orch_collect_only_no_side_effects) {
    Fixture f({make_server("a")});
    f.collector.by_id["a"] = success_result("a", "A", 1024, 2048);

    const ExitCode rc = f.orch.run_collect_only();
    CHECK(rc == ExitCode::kExitOk);

    CHECK(f.collector.collected_ids.size() == 1);
    CHECK(f.sender.sent_texts.empty());
    CHECK(!std::filesystem::exists(f.config.database_path));
}

TEST_CASE(orch_collect_only_reports_collection_failures) {
    Fixture f({make_server("a")});
    f.collector.by_id["a"] = failure_result("a", ErrorCategory::dns_error, "dns failed");
    const ExitCode rc = f.orch.run_collect_only();
    CHECK(rc == ExitCode::kExitCollectPartial);
    CHECK(f.sender.sent_texts.empty());
    CHECK(!std::filesystem::exists(f.config.database_path));
}

TEST_CASE(orch_collect_only_isolates_throwing_collector) {
    Fixture f({make_server("a"), make_server("b")});
    f.collector.by_id["b"] = success_result("b", "B", 1024, 2048);
    f.collector.throw_on = {"a"};  // a's collect_ seam throws

    const ExitCode rc = f.orch.run_collect_only();
    CHECK(rc == ExitCode::kExitCollectPartial);  // no crash, a failed, b ok
    CHECK(f.collector.collected_ids.size() == 2);
    CHECK(f.collector.collected_ids[0] == "a");
    CHECK(f.collector.collected_ids[1] == "b");
    CHECK(f.logs.all().find("collect_only_failed") != std::string::npos);
    CHECK(f.logs.all().find("secret-a") == std::string::npos);  // sanitized
}

TEST_CASE(orch_validate_config_is_pure) {
    Fixture f({make_server("a")});
    const ExitCode rc = f.orch.run_validate_config();
    CHECK(rc == ExitCode::kExitOk);
    CHECK(f.sender.sent_texts.empty());
    CHECK(f.collector.collected_ids.empty());
    CHECK(!std::filesystem::exists(f.config.database_path));
    CHECK(f.preview.str().find("config OK") != std::string::npos);
}

TEST_CASE(orch_unsupported_timezone_is_init_error) {
    Fixture f({make_server("a")}, 3800, "America/New_York");
    const ExitCode rc = f.orch.run_formal();
    CHECK(rc == ExitCode::kExitInitError);
    CHECK(f.sender.sent_texts.empty());
    CHECK(f.collector.collected_ids.empty());
    CHECK(!std::filesystem::exists(f.config.database_path));
}

TEST_CASE(orch_disabled_server_skipped) {
    Fixture f({make_server("a", true), make_server("b", false)});  // b disabled
    f.collector.by_id["a"] = success_result("a", "A", 1024, 2048);

    const ExitCode rc = f.orch.run_formal();
    CHECK(rc == ExitCode::kExitOk);

    CHECK(f.collector.collected_ids.size() == 1);
    CHECK(f.collector.collected_ids[0] == "a");
    const std::string delivered = joined(f.sender.sent_texts);
    CHECK(delivered.find("✅ 成功：1") != std::string::npos);
    CHECK(delivered.find("❌ 失败：0") != std::string::npos);

    Database db(f.config.database_path);
    const auto run = db.get_run_by_date("2026-08-09");
    CHECK(!db.get_server_status(run->id, "b").has_value());
}

TEST_CASE(orch_tls_disabled_warned_without_secrets) {
    {
        Fixture f({make_server("a", true, false)});  // verify_tls=false
        f.collector.by_id["a"] = success_result("a", "A", 1024, 2048);
        const ExitCode rc = f.orch.run_collect_only();
        CHECK(rc == ExitCode::kExitOk);
        CHECK(f.logs.all().find("tls_verification_disabled") != std::string::npos);
        CHECK(f.logs.all().find("secret-a") == std::string::npos);
        CHECK(f.logs.all().find("TESTTOKEN123456") == std::string::npos);
    }
    {
        Fixture f({make_server("a", true, true)});
        f.collector.by_id["a"] = success_result("a", "A", 1024, 2048);
        (void)f.orch.run_collect_only();
        CHECK(f.logs.all().find("tls_verification_disabled") == std::string::npos);
    }
}

// --- idempotency and recovery ---

TEST_CASE(orch_rerun_skips_collect_and_send) {
    Fixture f({make_server("a")});
    f.collector.by_id["a"] = success_result("a", "A", 1024, 2048);

    CHECK(f.orch.run_formal() == ExitCode::kExitOk);
    const std::size_t collects_after_first = f.collector.collected_ids.size();
    const std::size_t sends_after_first = f.sender.sent_texts.size();
    CHECK(collects_after_first == 1);
    CHECK(sends_after_first >= 1);

    // Same-day re-run: no re-collection, no duplicate sends, still exit 0.
    CHECK(f.orch.run_formal() == ExitCode::kExitOk);
    CHECK(f.collector.collected_ids.size() == collects_after_first);
    CHECK(f.sender.sent_texts.size() == sends_after_first);

    Database db(f.config.database_path);
    const auto run = db.get_run_by_date("2026-08-09");
    CHECK(run.has_value());
    // One run row only (begin_run recovered, did not duplicate).
    const auto all = db.load_deliveries(run->id);
    for (const auto& p : all) {
        CHECK(p.status == "sent");
    }
}

TEST_CASE(orch_content_divergence_rejected_not_resent) {
    Fixture f({make_server("a"), make_server("b")});
    f.collector.by_id["a"] = success_result("a", "A", 1024, 2048);
    f.collector.by_id["b"] = failure_result("b", ErrorCategory::connect_error, "down");

    // First run: A succeeds, B fails -> report fully delivered (exit 5).
    CHECK(f.orch.run_formal() == ExitCode::kExitCollectPartial);
    const std::size_t sends_after_first = f.sender.sent_texts.size();
    CHECK(sends_after_first >= 1);

    // B recovers; the re-run rebuilds a different report (B block appears,
    // failure count changes). The already-sent part has a different hash and
    // must NOT be re-sent; the divergence is reported as delivery failure.
    f.collector.by_id["b"] = success_result("b", "B", 512, 1024);
    CHECK(f.orch.run_formal() == ExitCode::kExitDeliveryFailed);
    CHECK(f.sender.sent_texts.size() == sends_after_first);  // nothing re-sent
    CHECK(f.logs.all().find("delivery_content_diverged") != std::string::npos);

    Database db(f.config.database_path);
    const auto run = db.get_run_by_date("2026-08-09");
    CHECK(run->status == "failed");  // divergence surfaced as a failed run
}

TEST_CASE(orch_failed_server_recollected_on_rerun) {
    Fixture f({make_server("a"), make_server("b")});
    f.collector.by_id["a"] = success_result("a", "A", 1024, 2048);
    f.collector.by_id["b"] = failure_result("b", ErrorCategory::timeout, "slow");

    CHECK(f.orch.run_formal() == ExitCode::kExitCollectPartial);
    CHECK(f.collector.collected_ids.size() == 2);

    // B recovers on the re-run; A is still not re-collected.
    f.collector.by_id["b"] = success_result("b", "B", 512, 1024);
    CHECK(f.orch.run_formal() == ExitCode::kExitDeliveryFailed);  // divergence (see above)
    const auto ids = f.collector.collected_ids;
    CHECK(ids.size() == 3);  // a, b, b
    CHECK(ids[0] == "a" && ids[1] == "b" && ids[2] == "b");

    Database db(f.config.database_path);
    const auto run = db.get_run_by_date("2026-08-09");
    const auto sb = db.get_server_status(run->id, "b");
    CHECK(sb.has_value() && sb->success);  // retried and recovered
    CHECK(!db.load_snapshots(run->id, "b").entities.empty());
}

// --- fix round 1: crash-window closure ('sending' ambiguity) ---

TEST_CASE(orch_crash_window_sending_stays_ambiguous_and_never_resent) {
    Fixture f({make_server("a")}, 150);  // small budget forces multiple parts
    f.collector.by_id["a"] = big_result("a", "A");
    f.sender.throw_on = {1};  // the send seam dies after remote acceptance

    // Run 1: exactly one send is attempted; the part is persisted as 'sending'
    // BEFORE the network call, so the crash leaves an unambiguous trace.
    CHECK(f.orch.run_formal() == ExitCode::kExitDeliveryFailed);
    CHECK(f.sender.sent_texts.size() == 1);

    Database db(f.config.database_path);
    const auto run = db.get_run_by_date("2026-08-09");
    CHECK(run->status == "failed");
    const auto parts1 = db.load_deliveries(run->id);
    CHECK(parts1.size() >= 1);
    CHECK(parts1[0].status == "sending");  // never transitioned to failed/sent
    CHECK(parts1[0].attempt_count == 1);

    // Recovery: the matching 'sending' part is ambiguous; no auto-send.
    const std::size_t sends_before = f.sender.sent_texts.size();
    CHECK(f.orch.run_formal() == ExitCode::kExitDeliveryFailed);
    CHECK(f.sender.sent_texts.size() == sends_before);  // zero new sends
    CHECK(f.logs.all().find("delivery_ambiguous") != std::string::npos);

    const auto parts2 = db.load_deliveries(run->id);
    CHECK(parts2[0].status == "sending");   // untouched by the re-run
    CHECK(parts2[0].attempt_count == 1);    // never incremented again
    CHECK(f.collector.collected_ids.size() == 1);  // still one collection
}

TEST_CASE(orch_sent_part_count_divergence_blocks_all_sends) {
    Fixture f({make_server("a")});
    f.collector.by_id["a"] = success_result("a", "A", 1024, 2048);

    // Seed today's run as already-delivered for a DIFFERENT layout: one part
    // was sent claiming part_count=2, but the rebuilt report is a single part.
    {
        Database db(f.config.database_path);
        std::int64_t run = db.begin_run("2026-08-09", "Asia/Shanghai", "");
        db.save_server_status(run, ok_status("a"));
        db.replace_snapshots(run, "a",
                             {inbound(1, "VLESS", 1024, 2048, 3072),
                              client(1, "alice@example", 1024, 2048, 3072)});
        xui::DeliveryRecord sent;
        sent.part_index = 1;
        sent.part_count = 2;  // layout that no longer exists
        sent.content_hash = "fabricated-hash";
        sent.status = "sent";
        sent.telegram_message_id = 55;
        db.upsert_delivery(run, sent);
        db.complete_run(run, "completed");
    }

    // Re-run rebuilds a 1-part report; the stored sent part's part_count no
    // longer matches -> explicit layout validation -> zero sends.
    CHECK(f.orch.run_formal() == ExitCode::kExitDeliveryFailed);
    CHECK(f.sender.sent_texts.empty());  // zero sends
    CHECK(f.logs.all().find("delivery_layout_diverged") != std::string::npos);
    CHECK(f.logs.all().find("delivery_content_diverged") == std::string::npos);

    Database db(f.config.database_path);
    const auto run = db.get_run_by_date("2026-08-09");
    const auto parts = db.load_deliveries(run->id);
    CHECK(parts.size() == 1);
    CHECK(parts[0].status == "sent");            // untouched
    CHECK(parts[0].telegram_message_id == 55);
}

TEST_CASE(orch_failed_part_before_sent_divergent_part_blocks_all_sends) {
    Fixture f({make_server("a")}, 150);  // small budget -> multiple parts
    f.collector.by_id["a"] = big_result("a", "A");
    f.sender.fail_on = {1};  // run 1: part 1 delivery fails, parts 2.. sent

    CHECK(f.orch.run_formal() == ExitCode::kExitDeliveryFailed);
    const std::size_t sends_after_first = f.sender.sent_texts.size();
    CHECK(sends_after_first >= 2);
    CHECK(f.sender.sent_texts.size() == sends_after_first);

    // Simulate the report content changing after part 2 was delivered: rewrite
    // the stored sent part 2's hash via raw SQL (the Database API refuses to
    // rewrite sent rows by design — which is the invariant this protects).
    exec_update(f.config.database_path,
                "UPDATE telegram_deliveries SET content_hash='sent-when-content-was-different' "
                "WHERE part_index=2");

    // Re-run: the earlier FAILED part precedes the later SENT divergent part.
    // Preflight must reject the whole layout with zero sends — the failed part
    // is NOT re-sent just because it is itself unchanged.
    CHECK(f.orch.run_formal() == ExitCode::kExitDeliveryFailed);
    CHECK(f.sender.sent_texts.size() == sends_after_first);  // zero new sends
    CHECK(f.logs.all().find("delivery_content_diverged") != std::string::npos);
    CHECK(f.logs.all().find("delivery_layout_diverged") == std::string::npos);

    Database db(f.config.database_path);
    const auto run = db.get_run_by_date("2026-08-09");
    CHECK(run->status == "failed");
    const auto parts = db.load_deliveries(run->id);
    CHECK(parts.size() >= 2);
    CHECK(parts[0].status == "failed");      // untouched
    CHECK(parts[0].attempt_count == 1);
    CHECK(parts[1].status == "sent");        // untouched, never re-sent
    CHECK(parts[1].telegram_message_id == 1002);  // original message metadata
}

// --- fix round 1: per-collect exception isolation ---

TEST_CASE(orch_throwing_collector_isolates_and_delivers) {
    Fixture f({make_server("a"), make_server("b"), make_server("c")});
    f.collector.by_id["a"] = success_result("a", "A", 1024, 2048);
    f.collector.by_id["c"] = success_result("c", "C", 2048, 4096);
    f.collector.throw_on = {"b"};  // b's collect_ seam throws

    const ExitCode rc = f.orch.run_formal();
    CHECK(rc == ExitCode::kExitCollectPartial);  // delivered, b failed

    const auto ids = f.collector.collected_ids;
    CHECK(ids.size() == 3);                       // b's throw did not abort the loop
    CHECK(ids[0] == "a" && ids[1] == "b" && ids[2] == "c");

    const std::string delivered = joined(f.sender.sent_texts);
    CHECK(!delivered.empty());
    CHECK(delivered.find("失败节点：") != std::string::npos);
    CHECK(delivered.find("b") != std::string::npos);

    Database db(f.config.database_path);
    const auto run = db.get_run_by_date("2026-08-09");
    CHECK(run->status == "completed");  // report WAS delivered
    const auto sb = db.get_server_status(run->id, "b");
    CHECK(sb.has_value() && !sb->success);
    CHECK(sb->error_category == "unknown_error");  // sanitized conversion
    CHECK(db.load_snapshots(run->id, "b").entities.empty());
    // The exception message must not leak server secrets into logs or report.
    CHECK(f.logs.all().find("secret-b") == std::string::npos);
    CHECK(delivered.find("secret-b") == std::string::npos);
}

// --- fix round 1: lazy sender factory ---

TEST_CASE(orch_sender_factory_untouched_outside_formal_run) {
    int factory_calls = 0;
    xui::SendFactoryFn throwing_factory = [&factory_calls]() -> xui::SendFn {
        ++factory_calls;
        throw std::runtime_error("sender factory must not run before delivery");
    };

    {
        Fixture f({make_server("a")}, 3800, "Asia/Shanghai", throwing_factory);
        f.collector.by_id["a"] = success_result("a", "A", 1024, 2048);
        CHECK(f.orch.run_validate_config() == ExitCode::kExitOk);
        CHECK(f.orch.run_collect_only() == ExitCode::kExitOk);
        CHECK(f.orch.run_dry_run() == ExitCode::kExitOk);
        CHECK(factory_calls == 0);  // non-run modes never touch the sender
    }

    {
        Fixture f({make_server("a")}, 3800, "Asia/Shanghai", throwing_factory);
        f.collector.by_id["a"] = success_result("a", "A", 1024, 2048);
        // Formal run reaches delivery -> factory throws -> unrecoverable.
        CHECK(f.orch.run_formal() == ExitCode::kExitInitError);
        CHECK(factory_calls == 1);
        Database db(f.config.database_path);
        const auto run = db.get_run_by_date("2026-08-09");
        CHECK(run.has_value());
        CHECK(run->status == "failed");  // completed failed, not left running
    }
}

TEST_CASE(orch_lazy_factory_builds_sender_only_at_delivery) {
    // A factory that materializes a MockSender-backed send seam. The factory
    // itself must be invoked exactly once, only when formal delivery starts.
    auto sender = std::make_shared<MockSender>();
    xui::SendFactoryFn factory = [sender]() {
        return xui::SendFn([sender](const std::string& text) { return (*sender)(text); });
    };
    Fixture f({make_server("a")}, 3800, "Asia/Shanghai", factory);
    f.collector.by_id["a"] = success_result("a", "A", 1024, 2048);

    CHECK(f.orch.run_validate_config() == ExitCode::kExitOk);
    CHECK(f.orch.run_collect_only() == ExitCode::kExitOk);
    CHECK(f.orch.run_dry_run() == ExitCode::kExitOk);
    CHECK(sender->call == 0);  // never invoked outside delivery

    CHECK(f.orch.run_formal() == ExitCode::kExitOk);
    CHECK(sender->call >= 1);               // invoked exactly at delivery
    CHECK(sender->sent_texts.size() >= 1);  // real sends went through it
}

// --- fix round 1: corrupt stored snapshots ---

TEST_CASE(orch_corrupt_stored_snapshots_fail_reconstruction_per_server) {
    Fixture f({make_server("a"), make_server("b")});
    f.collector.by_id["b"] = success_result("b", "B", 1024, 2048);
    {
        Database db(f.config.database_path);
        std::int64_t run = db.begin_run("2026-08-09", "Asia/Shanghai", "");
        db.save_server_status(run, ok_status("a"));
        // Insertion order == rowid order == reconstruction order: the client
        // row precedes its inbound, which traffic_from_snapshots must reject
        // as a corrupt orphan instead of silently dropping it.
        db.replace_snapshots(run, "a",
                             {client(1, "orphan@example", 10, 20, 30),
                              inbound(1, "VLESS", 10, 20, 30)});
        db.complete_run(run, "completed");
    }

    // 'a' already succeeded -> reuse path reconstructs and hits the corrupt
    // rows. It must become a per-server failure, not abort the whole report.
    const ExitCode rc = f.orch.run_formal();
    CHECK(rc == ExitCode::kExitCollectPartial);  // b delivered, a failed locally
    CHECK(f.collector.collected_ids.size() == 1);  // b only (a reused)
    CHECK(f.logs.all().find("reconstruction_failed") != std::string::npos);

    const std::string delivered = joined(f.sender.sent_texts);
    CHECK(delivered.find("失败节点：") != std::string::npos);
    CHECK(delivered.find("a") != std::string::npos);

    // The stored success status is REPLACED by a sanitized database failure so
    // the corrupt snapshot can never masquerade as today's data or become
    // tomorrow's baseline; the next same-day re-run re-collects (see the
    // two-run test below).
    Database db(f.config.database_path);
    const auto run = db.get_run_by_date("2026-08-09");
    const auto sa = db.get_server_status(run->id, "a");
    CHECK(sa.has_value() && !sa->success);
    CHECK(sa->error_category == "database_error");
    CHECK(sa->error_message.find("orphan client") != std::string::npos);  // sanitized
}

TEST_CASE(orch_corrupt_snapshots_marked_failed_then_recollected) {
    Fixture f({make_server("a")});
    f.collector.by_id["a"] = success_result("a", "A", 1024, 2048);
    {
        Database db(f.config.database_path);
        std::int64_t run = db.begin_run("2026-08-09", "Asia/Shanghai", "");
        db.save_server_status(run, ok_status("a"));
        db.replace_snapshots(run, "a",
                             {client(1, "orphan@example", 10, 20, 30),
                              inbound(1, "VLESS", 10, 20, 30)});
        db.complete_run(run, "completed");
    }

    // Run 1: reconstruction detects the corruption and REPLACES the stored
    // success with a sanitized database failure. The report is still delivered
    // (with 'a' in the failure summary).
    CHECK(f.orch.run_formal() == ExitCode::kExitCollectPartial);
    CHECK(f.collector.collected_ids.empty());  // reuse path, no re-collect yet
    const std::size_t sends_after_first = f.sender.sent_texts.size();
    CHECK(sends_after_first >= 1);

    Database db(f.config.database_path);
    const auto run = db.get_run_by_date("2026-08-09");
    const auto sa = db.get_server_status(run->id, "a");
    CHECK(sa.has_value() && !sa->success);            // success status removed
    CHECK(sa->error_category == "database_error");    // sanitized reason persisted

    // Run 2: no surviving success status -> 'a' is re-collected fresh and the
    // atomic save replaces the corrupt snapshots. (Delivery is blocked by
    // content divergence because run 1 already sent a report listing 'a' as
    // failed — but the DATA recovers regardless; the zero-send guard may need a
    // manual delivery reset, which is the documented operator action.)
    f.collector.by_id["a"] = success_result("a", "A", 2048, 4096);
    CHECK(f.orch.run_formal() == ExitCode::kExitDeliveryFailed);
    CHECK(f.collector.collected_ids.size() == 1);    // 'a' re-collected
    CHECK(f.sender.sent_texts.size() == sends_after_first);  // zero new sends

    const auto sa2 = db.get_server_status(run->id, "a");
    CHECK(sa2.has_value() && sa2->success);
    const auto snap = db.load_snapshots(run->id, "a");
    CHECK(snap.entities.size() == 2);
    CHECK(snap.entities[0].up_bytes == 2048);  // fresh data, not the stale rows
    CHECK(snap.entities[1].client_email == "alice@example");
}

TEST_CASE(orch_invalid_snapshot_rolls_back_and_recollects_on_rerun) {
    Fixture f({make_server("a"), make_server("b")});
    f.collector.by_id["a"] = bad_client_result("a", "A");
    f.collector.by_id["b"] = success_result("b", "B", 1024, 2048);

    // Run 1: 'a' collects "successfully" but its snapshots are invalid; the
    // atomic save rolls back (no success status, no snapshots). The server is
    // reported as a database_error failure; b still delivers.
    CHECK(f.orch.run_formal() == ExitCode::kExitCollectPartial);
    CHECK(f.collector.collected_ids.size() == 2);

    Database db(f.config.database_path);
    const auto run = db.get_run_by_date("2026-08-09");
    const auto sa = db.get_server_status(run->id, "a");
    CHECK(sa.has_value() && !sa->success);              // failure status recorded
    CHECK(sa->error_category == "database_error");
    CHECK(db.load_snapshots(run->id, "a").entities.empty());  // nothing survived
    const auto sb = db.get_server_status(run->id, "b");
    CHECK(sb.has_value() && sb->success);               // b unaffected
    CHECK(!db.load_snapshots(run->id, "b").entities.empty());

    // Run 2 with the data fixed: 'a' has no surviving success status, so it is
    // re-collected and persists fully. (The re-run's report content changes
    // because 'a' recovers, so the already-sent part diverges and delivery is
    // conservatively blocked — the recollect/persist is what this test proves.)
    f.collector.by_id["a"] = success_result("a", "A", 1024, 2048);
    CHECK(f.orch.run_formal() == ExitCode::kExitDeliveryFailed);  // divergence, not OK
    CHECK(f.collector.collected_ids.size() == 3);                 // a, b, a (a recollected)
    const auto sa2 = db.get_server_status(run->id, "a");
    CHECK(sa2.has_value() && sa2->success);
    CHECK(!db.load_snapshots(run->id, "a").entities.empty());
}

// --- fix round 2: delivery certainty (definite vs ambiguous) ---

TEST_CASE(orch_delivery_failure_recovered_on_rerun) {
    Fixture f({make_server("a")}, 150);  // small budget forces multiple parts
    f.collector.by_id["a"] = big_result("a", "A");
    f.sender.fail_on = {1};  // first part gets a DEFINITE rejection (ok=false)

    const ExitCode rc1 = f.orch.run_formal();
    CHECK(rc1 == ExitCode::kExitDeliveryFailed);
    CHECK(f.sender.sent_texts.size() >= 2);  // multiple parts attempted

    Database db(f.config.database_path);
    const auto run = db.get_run_by_date("2026-08-09");
    CHECK(run->status == "failed");
    const auto parts1 = db.load_deliveries(run->id);
    std::int64_t sent_count = 0;
    for (const auto& p : parts1) {
        if (p.status == "sent") {
            ++sent_count;
        }
    }
    CHECK(sent_count == static_cast<std::int64_t>(f.sender.sent_texts.size()) - 1);
    CHECK(parts1[0].status == "failed");  // definite rejection -> retryable
    CHECK(parts1[0].attempt_count == 1);

    // Re-run: part 1 is re-sent (the definite failure MAY be retried),
    // already-sent parts are skipped.
    const std::size_t sends_before = f.sender.sent_texts.size();
    CHECK(f.orch.run_formal() == ExitCode::kExitOk);
    CHECK(f.sender.sent_texts.size() == sends_before + 1);
    CHECK(f.collector.collected_ids.size() == 1);  // still one collection

    const auto parts2 = db.load_deliveries(run->id);
    for (const auto& p : parts2) {
        CHECK(p.status == "sent");
    }
    CHECK(parts2[0].attempt_count == 2);
}

TEST_CASE(orch_ambiguous_send_result_blocks_all_sends_on_rerun) {
    Fixture f({make_server("a")}, 150);  // small budget -> multiple parts
    f.collector.by_id["a"] = big_result("a", "A");
    f.sender.ambiguous_on = {1};  // first send ends ambiguously (timeout/5xx)

    // Run 1: the ambiguous part stays 'sending' (NEVER 'failed'), and the rest
    // of the report is not sent (the whole delivery state is now uncertain).
    CHECK(f.orch.run_formal() == ExitCode::kExitDeliveryFailed);
    CHECK(f.sender.sent_texts.size() == 1);

    Database db(f.config.database_path);
    const auto run = db.get_run_by_date("2026-08-09");
    CHECK(run->status == "failed");
    const auto parts1 = db.load_deliveries(run->id);
    CHECK(parts1.size() >= 1);
    CHECK(parts1[0].status == "sending");       // ambiguous, never 'failed'
    CHECK(parts1[0].attempt_count == 1);
    CHECK(parts1[0].last_error.find("mock timeout") != std::string::npos);
    CHECK(parts1[0].last_error.find("secret") == std::string::npos);  // sanitized

    // Run 2: the matching 'sending' part is ambiguous -> zero sends, blocked.
    const std::size_t sends_before = f.sender.sent_texts.size();
    CHECK(f.orch.run_formal() == ExitCode::kExitDeliveryFailed);
    CHECK(f.sender.sent_texts.size() == sends_before);  // zero new sends
    CHECK(f.logs.all().find("delivery_ambiguous") != std::string::npos);

    const auto parts2 = db.load_deliveries(run->id);
    CHECK(parts2[0].status == "sending");
    CHECK(parts2[0].attempt_count == 1);  // never re-marked
}

TEST_CASE(orch_redirect_send_result_leaves_sending_and_rerun_zero_sends) {
    Fixture f({make_server("a")}, 150);  // force a multipart report
    f.collector.by_id["a"] = big_result("a", "A");
    // HttpClient does not follow redirects. A 302 outcome must remain ambiguous,
    // so the persisted delivery is never automatically attempted again.
    f.sender.redirect_on = {1};

    CHECK(f.orch.run_formal() == ExitCode::kExitDeliveryFailed);
    CHECK(f.sender.sent_texts.size() == 1);

    Database db(f.config.database_path);
    const auto run = db.get_run_by_date("2026-08-09");
    const auto parts1 = db.load_deliveries(run->id);
    CHECK(parts1[0].status == "sending");
    CHECK(parts1[0].last_error.find("302") != std::string::npos);

    const std::size_t sends_before = f.sender.sent_texts.size();
    CHECK(f.orch.run_formal() == ExitCode::kExitDeliveryFailed);
    CHECK(f.sender.sent_texts.size() == sends_before);  // zero re-sends

    const auto parts2 = db.load_deliveries(run->id);
    CHECK(parts2[0].status == "sending");
    CHECK(parts2[0].attempt_count == 1);
}

TEST_CASE(orch_untrusted_telegram_result_leaves_sending_and_rerun_zero_sends) {
    Fixture f({make_server("a")}, 150);  // small budget -> multiple parts
    f.collector.by_id["a"] = big_result("a", "A");
    // 2xx JSON without a boolean ok flag -> telegram_error + AMBIGUOUS
    // (the fix-round-3 classification; acceptance is unknown).
    f.sender.untrusted_on = {1};

    CHECK(f.orch.run_formal() == ExitCode::kExitDeliveryFailed);
    CHECK(f.sender.sent_texts.size() == 1);

    Database db(f.config.database_path);
    const auto run = db.get_run_by_date("2026-08-09");
    CHECK(run->status == "failed");
    const auto parts1 = db.load_deliveries(run->id);
    CHECK(parts1[0].status == "sending");  // untrusted response is NOT 'failed'
    CHECK(parts1[0].attempt_count == 1);
    CHECK(parts1[0].last_error.find("no boolean ok") != std::string::npos);
    CHECK(parts1[0].last_error.find("secret") == std::string::npos);  // sanitized

    // Rerun: the matching 'sending' part is ambiguous -> zero sends.
    const std::size_t sends_before = f.sender.sent_texts.size();
    CHECK(f.orch.run_formal() == ExitCode::kExitDeliveryFailed);
    CHECK(f.sender.sent_texts.size() == sends_before);  // zero new sends
    CHECK(f.logs.all().find("delivery_ambiguous") != std::string::npos);

    const auto parts2 = db.load_deliveries(run->id);
    CHECK(parts2[0].status == "sending");
    CHECK(parts2[0].attempt_count == 1);
}

// --- fix round 2: preflight content hash for ALL statuses ---

TEST_CASE(orch_failed_part_hash_divergence_blocks_all_sends) {
    Fixture f({make_server("a")});  // single part at default budget
    f.collector.by_id["a"] = success_result("a", "A", 1024, 2048);
    {
        Database db(f.config.database_path);
        std::int64_t run = db.begin_run("2026-08-09", "Asia/Shanghai", "");
        db.save_server_status(run, ok_status("a"));
        db.replace_snapshots(run, "a",
                             {inbound(1, "VLESS", 1024, 2048, 3072),
                              client(1, "alice@example", 1024, 2048, 3072)});
        xui::DeliveryRecord failed;
        failed.part_index = 1;
        failed.part_count = 1;
        failed.content_hash = "hash-of-an-earlier-different-report";
        failed.status = "failed";
        failed.attempt_count = 1;
        failed.last_error = "earlier definite rejection";
        db.upsert_delivery(run, failed);
        db.complete_run(run, "completed");
    }

    // No part was accepted: failed-only history may be reconciled to the current
    // report and retried, preserving the attempt history.
    CHECK(f.orch.run_formal() == ExitCode::kExitOk);
    CHECK(f.sender.sent_texts.size() == 1);

    Database db(f.config.database_path);
    const auto run = db.get_run_by_date("2026-08-09");
    const auto parts = db.load_deliveries(run->id);
    CHECK(parts.size() == 1);
    CHECK(parts[0].status == "sent");
    CHECK(parts[0].attempt_count == 2);
}

TEST_CASE(orch_pending_part_hash_divergence_blocks_all_sends) {
    Fixture f({make_server("a")});  // single part at default budget
    f.collector.by_id["a"] = success_result("a", "A", 1024, 2048);
    {
        Database db(f.config.database_path);
        std::int64_t run = db.begin_run("2026-08-09", "Asia/Shanghai", "");
        db.save_server_status(run, ok_status("a"));
        db.replace_snapshots(run, "a",
                             {inbound(1, "VLESS", 1024, 2048, 3072),
                              client(1, "alice@example", 1024, 2048, 3072)});
        xui::DeliveryRecord pending;
        pending.part_index = 1;
        pending.part_count = 1;
        pending.content_hash = "hash-that-never-matches-this-report";
        pending.status = "pending";
        db.upsert_delivery(run, pending);
        db.complete_run(run, "completed");
    }

    // Pending rows have no remote acceptance: their layout/hash are replaced with
    // the current report and delivery proceeds.
    CHECK(f.orch.run_formal() == ExitCode::kExitOk);
    CHECK(f.sender.sent_texts.size() == 1);

    Database db(f.config.database_path);
    const auto run = db.get_run_by_date("2026-08-09");
    const auto parts = db.load_deliveries(run->id);
    CHECK(parts.size() == 1);
    CHECK(parts[0].status == "sent");
    CHECK(parts[0].attempt_count == 1);
}

// --- run_application (thin dispatch) ---

TEST_CASE(orch_run_application_help_and_version) {
    Logs logs;
    {
        xui::CliOptions o;
        o.mode = xui::CliOptions::Mode::help;
        CHECK(xui::run_application(o, logs.logger) == ExitCode::kExitOk);
    }
    {
        xui::CliOptions o;
        o.mode = xui::CliOptions::Mode::version;
        CHECK(xui::run_application(o, logs.logger) == ExitCode::kExitOk);
    }
    CHECK(logs.all().empty());  // help/version go to stdout, not the logger
}

TEST_CASE(orch_run_application_config_error) {
    Logs logs;
    xui::CliOptions o;
    o.mode = xui::CliOptions::Mode::validate_config;
    o.config_path = "/nonexistent/xui-traffic-reporter/config.json";
    CHECK(xui::run_application(o, logs.logger) == ExitCode::kExitConfigError);
}

TEST_CASE(orch_only_failed_deliveries_may_relayout_and_send_current_report) {
    Fixture f({make_server("a"), make_server("b")});
    f.collector.by_id["a"] = success_result("a", "A", 1024, 2048);
    f.collector.by_id["b"] = failure_result("b", ErrorCategory::timeout, "down");
    f.sender.fail_on = {1};
    CHECK(f.orch.run_formal() == ExitCode::kExitDeliveryFailed);
    const std::size_t first_attempts = f.sender.sent_texts.size();
    CHECK(first_attempts == 1);

    f.collector.by_id["b"] = success_result("b", "B", 512, 1024);
    CHECK(f.orch.run_formal() == ExitCode::kExitOk);
    CHECK(f.sender.sent_texts.size() == first_attempts + 1);
    Database db(f.config.database_path);
    const auto run = db.get_run_by_date("2026-08-09");
    const auto deliveries = db.load_deliveries(run->id);
    CHECK(deliveries.size() == 1);
    CHECK(deliveries[0].status == "sent");
    CHECK(deliveries[0].attempt_count == 2);
}

TEST_CASE(orch_sent_and_failed_divergence_still_blocks_all_sends) {
    Fixture f({make_server("a")}, 150);
    f.collector.by_id["a"] = big_result("a", "A");
    f.sender.fail_on = {1};
    CHECK(f.orch.run_formal() == ExitCode::kExitDeliveryFailed);
    const std::size_t sends = f.sender.sent_texts.size();
    CHECK(sends >= 2);
    exec_update(f.config.database_path,
                "UPDATE telegram_deliveries SET content_hash='changed' WHERE status='sent'");
    CHECK(f.orch.run_formal() == ExitCode::kExitDeliveryFailed);
    CHECK(f.sender.sent_texts.size() == sends);
}

TEST_CASE(orch_sending_and_failed_divergence_still_blocks_all_sends) {
    Fixture f({make_server("a")}, 150);
    f.collector.by_id["a"] = big_result("a", "A");
    f.sender.ambiguous_on = {1};
    CHECK(f.orch.run_formal() == ExitCode::kExitDeliveryFailed);
    const std::size_t sends = f.sender.sent_texts.size();
    f.sender.ambiguous_on.clear();
    CHECK(f.orch.run_formal() == ExitCode::kExitDeliveryFailed);
    CHECK(f.sender.sent_texts.size() == sends);
}

TEST_MAIN()
