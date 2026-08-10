#pragma once

#include <iosfwd>
#include <string>

namespace xui {

// Stable, documented process exit codes (CLAUDE.md 3.8). These are the
// contract systemd/journald and operators rely on, so they must not change
// between releases:
//
//   0  OK               validate-config ok; --help/--version; collect-only and
//                       dry-run done; formal run where every enabled server
//                       collected AND every message part was delivered.
//   2  USAGE            invalid CLI arguments (bad flag, wrong mode count,
//                       missing --config where required).
//   3  CONFIG_ERROR     config file unreadable, not valid JSON, or semantic
//                       validation failed.
//   4  INIT_ERROR       database could not be opened/initialized, or the
//                       configured timezone is not a supported fixed-offset
//                       zone (we never silently fall back to the host zone).
//   5  COLLECT_PARTIAL  formal run: the report was fully delivered but at least
//                       one server failed to collect (this includes the
//                       all-failed case). Deliberately non-zero so operators
//                       can see the degradation, yet never a systemd retry
//                       trigger: delivery is idempotent, so a re-run skips
//                       already-sent parts instead of duplicating them.
//   6  DELIVERY_FAILED  formal run: one or more message parts could not be
//                       delivered (Telegram final failure).
enum ExitCode : int {
    kExitOk = 0,
    kExitUsage = 2,
    kExitConfigError = 3,
    kExitInitError = 4,
    kExitCollectPartial = 5,
    kExitDeliveryFailed = 6,
};

// Result of deterministic argv parsing. Exactly one mode is always selected;
// --help and --version never require --config, the four config modes always do.
struct CliOptions {
    enum class Mode {
        none,             // never returned by a successful parse
        help,
        version,
        validate_config,
        collect_only,
        dry_run,
        run,
    };
    Mode mode = Mode::none;
    std::string config_path;   // empty unless --config was given
};

// Parse argv (argv[0] is skipped). On success `out` is populated and true is
// returned; on any violation `error` holds a secret-free description and false
// is returned. Never throws.
bool parse_cli(int argc, char** argv, CliOptions& out, std::string& error);

// Help/version/usage text (all secret-free, no config is read).
void print_usage(std::ostream& os);
void print_help(std::ostream& os);
void print_version(std::ostream& os);

}  // namespace xui
