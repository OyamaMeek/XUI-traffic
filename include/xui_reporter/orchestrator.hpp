#pragma once

#include "xui_reporter/cli.hpp"
#include "xui_reporter/config.hpp"
#include "xui_reporter/database.hpp"
#include "xui_reporter/http_client.hpp"
#include "xui_reporter/logger.hpp"
#include "xui_reporter/report_formatter.hpp"
#include "xui_reporter/telegram_client.hpp"
#include "xui_reporter/three_xui_client.hpp"

#include <ctime>
#include <functional>
#include <iosfwd>
#include <memory>
#include <string>
#include <vector>

namespace xui {

// Function seams so the orchestrator is fully integration-testable without
// credentials or network (CLAUDE.md 4.2 "main.cpp 只负责编排"). Production
// defaults hit the real ThreeXuiClient and TelegramClient.
using CollectFn = std::function<CollectResult(const ServerConfig&, Logger&)>;
using SendFn = std::function<SendResult(const std::string&)>;
using NowFn = std::function<std::time_t()>;

// Lazy sender factory: builds the SendFn only when a formal --run actually
// reaches delivery. Production installs a factory that constructs the real
// TelegramClient on first use, so validate/collect-only/dry-run never touch
// curl or register the bot token as a logger secret (CLAUDE.md 8/11).
using SendFactoryFn = std::function<SendFn()>;

// Default now: the system clock. std::time needs an argument on POSIX, so this
// wrapper keeps the seam portable (default_now() == std::time(nullptr)).
std::time_t default_now();

// Default collector backed by the real ThreeXuiClient.
CollectResult default_collect(const ServerConfig& config, Logger& logger);

// Orchestrates the four config modes. The class is created per invocation and
// used once; it is not meant to be copied or reused across runs.
//
// Modes (CLAUDE.md 5):
//   validate_config  - no network, no database, no Telegram; reports validity.
//   collect_only     - collects every enabled server fresh, logs a redacted
//                      summary; no database writes, no Telegram.
//   dry_run          - collects fresh and renders the full report preview;
//                      no database writes, no Telegram.
//   run              - the formal daily report: create/recover today's run,
//                      collect, store per-server statuses and snapshots,
//                      compute continuous-baseline deltas, render and deliver
//                      parts with hash-based skip-already-sent idempotency.
//
// Exit codes are the documented values in cli.hpp. Database and timezone
// initialization failures are reported through the return value here and
// surfaced by run_application as kExitInitError.
class Orchestrator {
public:
    // `out` receives operator-facing diagnostics (collect-only summary, dry-run
    // preview, validate-config confirmation); null suppresses them. A direct
    // `send` seam (tests) bypasses lazy construction entirely. When `send` is
    // null a `sender_factory` builds the SendFn on first use; when both are
    // null the production lazy factory constructs a real TelegramClient against
    // `telegram_base_url` (overridable for tests).
    Orchestrator(AppConfig config, Logger& logger,
                 CollectFn collect = default_collect,
                 SendFn send = {},
                 SendFactoryFn sender_factory = {},
                 NowFn now = default_now,
                 std::ostream* out = nullptr,
                 std::string telegram_base_url = "https://api.telegram.org");

    ExitCode run_validate_config();
    ExitCode run_collect_only();
    ExitCode run_dry_run();
    ExitCode run_formal();

private:
    // Collect each enabled server into report inputs. When `db` is non-null
    // (formal run): a server that already collected successfully in `run_id`
    // is NOT re-collected - its stored snapshots are today's 08:00 baseline
    // and re-collecting would advance it; the report is rebuilt from the
    // stored rows so already-delivered parts stay content-stable. Servers
    // without a successful status are (re)collected, statuses and snapshots
    // are persisted, and failures are appended to `failures`.
    std::vector<ServerReportInput> collect_for_report(
        Database* db, std::int64_t run_id, const std::string& report_date,
        std::vector<ServerFailure>& failures, int& enabled_count, int& success_count,
        int& failure_count);

    // Derive the previous-day baseline status for one server (read-only).
    ServerBaseline derive_baseline(Database& db, const std::string& report_date,
                                   const std::string& server_id) const;

    // Deliver every report part with idempotent skip-already-sent, recording
    // attempts/results in telegram_deliveries. Returns true when every part was
    // delivered (or was already sent with a matching hash). A sent part whose
    // hash changed is a content divergence: refused, never re-sent. Before ANY
    // send every stored delivery row is preflighted against the freshly
    // rendered layout (valid 1-based indexes, identical part_count) and content
    // (matching hash for every status whenever a sent/sending row exists); if
    // all rows are only failed/pending, no remote acceptance exists and a
    // changed layout is transactionally replaced before retry. A stuck 'sending'
    // part is ambiguous and blocks all sends. A failed send is transitioned to
    // 'failed' only when the result is a definite rejection
    // (remote certainly did not accept, safe to retry); an ambiguous result or
    // exception leaves the row 'sending' with a sanitized error and blocks
    // future auto-send. The real TelegramClient is materialized lazily here.
    bool deliver_parts(Database& db, std::int64_t run_id,
                       const std::vector<ReportPart>& parts);

    // Materialize the send function exactly once, from the injected factory or
    // the production lazy TelegramClient factory. Returns false when no sender
    // is available; a throwing factory propagates (unrecoverable). Never
    // called by validate/collect-only/dry-run.
    bool ensure_send();

    // Mark the run failed when the database is usable, swallowing persistence
    // errors so the primary failure (e.g. an aborted delivery) is not masked.
    void mark_run_failed(Database& db, std::int64_t run_id);

    // Log once per invocation when any enabled server disables TLS verification
    // (CLAUDE.md 2.2); no server names or secrets, just a count.
    void warn_tls_disabled();

    AppConfig config_;
    Logger& logger_;
    CollectFn collect_;
    SendFn send_;
    SendFactoryFn sender_factory_;
    NowFn now_;
    std::ostream* out_;
    std::string telegram_base_url_;
    std::unique_ptr<TelegramClient> telegram_;  // lazily created real client
};

// Top-level dispatch for a successfully parsed CliOptions. help/version need
// no config; the four config modes load + validate the config, construct the
// Orchestrator and delegate. All configuration, timezone and database
// failures are mapped to the documented exit codes. Never throws.
ExitCode run_application(const CliOptions& options, Logger& logger,
                         std::ostream* out = nullptr);

}  // namespace xui
