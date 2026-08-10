// Deterministic argv parsing and the stable, documented CLI texts
// (CLAUDE.md 3.8, 5). Error text never echoes argv values, so a mistaken
// command line cannot leak secrets into logs or systemd journal output.

#include "xui_reporter/cli.hpp"

#include <ostream>
#include <string>

namespace xui {

#ifndef XUI_VERSION
#define XUI_VERSION "unknown"
#endif

namespace {

bool is_mode(const std::string& arg) {
    return arg == "--help" || arg == "--version" || arg == "--validate-config" ||
           arg == "--collect-only" || arg == "--dry-run" || arg == "--run";
}

}  // namespace

bool parse_cli(int argc, char** argv, CliOptions& out, std::string& error) {
    out = CliOptions{};
    bool have_config = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--config") {
            if (have_config) {
                error = "usage: --config may be given only once";
                return false;
            }
            if (i + 1 >= argc || argv[i + 1][0] == '-') {
                // Never let a flag (e.g. a mode) be swallowed as the path.
                error = "usage: --config requires a value";
                return false;
            }
            out.config_path = argv[++i];
            have_config = true;
            continue;
        }
        if (is_mode(arg)) {
            if (out.mode != CliOptions::Mode::none) {
                error =
                    "usage: exactly one mode is required (--help, --version, "
                    "--validate-config, --collect-only, --dry-run, --run)";
                return false;
            }
            if (arg == "--help") {
                out.mode = CliOptions::Mode::help;
            } else if (arg == "--version") {
                out.mode = CliOptions::Mode::version;
            } else if (arg == "--validate-config") {
                out.mode = CliOptions::Mode::validate_config;
            } else if (arg == "--collect-only") {
                out.mode = CliOptions::Mode::collect_only;
            } else if (arg == "--dry-run") {
                out.mode = CliOptions::Mode::dry_run;
            } else {
                out.mode = CliOptions::Mode::run;
            }
            continue;
        }
        error = "usage: unknown option";
        return false;
    }

    if (out.mode == CliOptions::Mode::none) {
        error = "usage: no mode specified";
        return false;
    }
    const bool needs_config = out.mode == CliOptions::Mode::validate_config ||
                              out.mode == CliOptions::Mode::collect_only ||
                              out.mode == CliOptions::Mode::dry_run ||
                              out.mode == CliOptions::Mode::run;
    if (needs_config && !have_config) {
        error = "usage: --config is required for this mode";
        return false;
    }
    return true;
}

void print_usage(std::ostream& os) {
    os << "Usage: xui-traffic-reporter --config <path> <mode>\n"
          "\n"
          "Modes:\n"
          "  --validate-config   validate the config file and exit (no network)\n"
          "  --collect-only      collect traffic and print a summary (no database, no send)\n"
          "  --dry-run           collect and render the report preview (no database, no send)\n"
          "  --run               run the formal daily report (collect, store, deliver)\n"
          "  --help              show this help\n"
          "  --version           show the version\n"
          "\n"
          "--config is required for --validate-config, --collect-only, --dry-run and --run.\n";
}

void print_help(std::ostream& os) {
    os << "xui-traffic-reporter - daily 3X-UI traffic report to Telegram\n"
          "\n"
          "Collects cumulative traffic from every enabled 3X-UI panel in the config\n"
          "file, stores a daily Asia/Shanghai 08:00 snapshot in SQLite, computes\n"
          "previous-day deltas, renders the VPS -> inbound -> client report and\n"
          "delivers it to the configured Telegram group. Re-running --run on the same\n"
          "day is idempotent: already-sent message parts are never sent twice.\n"
          "\n"
          "Exit codes (stable contract, CLAUDE.md 3.8):\n"
          "  0  OK / validate-config ok / help / version / collect-only / dry-run done\n"
          "  2  usage error\n"
          "  3  configuration error\n"
          "  4  init error (database or unsupported timezone)\n"
          "  5  report fully delivered but one or more servers failed to collect\n"
          "  6  one or more message parts could not be delivered\n"
          "\n";
    print_usage(os);
}

void print_version(std::ostream& os) {
    os << "xui-traffic-reporter " << XUI_VERSION << "\n";
}

}  // namespace xui
