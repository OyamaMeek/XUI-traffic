// Deterministic CLI parsing and exit-code semantics (CLAUDE.md 5, 3.8).

#include "test_harness.hpp"
#include "xui_reporter/cli.hpp"

#include <sstream>
#include <string>
#include <vector>

namespace {

using xui::CliOptions;
using xui::ExitCode;
using xui::parse_cli;

// parse_cli treats argv[0] as the program name and never looks at it, so the
// helper must synthesize one (the error-path tests below build argv by hand and
// already include "prog").
CliOptions parse(const std::vector<std::string>& args, std::string& error) {
    std::vector<std::string> full;
    full.reserve(args.size() + 1);
    full.push_back("prog");
    full.insert(full.end(), args.begin(), args.end());
    std::vector<char*> argv;
    argv.reserve(full.size());
    for (std::string& a : full) {
        argv.push_back(a.data());
    }
    CliOptions out;
    const bool ok = parse_cli(static_cast<int>(argv.size()), argv.data(), out, error);
    CHECK(ok);
    return out;
}

}  // namespace

TEST_CASE(cli_run_mode) {
    std::string error;
    const CliOptions o = parse({"--config", "/tmp/c.json", "--run"}, error);
    CHECK(o.mode == CliOptions::Mode::run);
    CHECK(o.config_path == "/tmp/c.json");
}

TEST_CASE(cli_validate_config_mode) {
    std::string error;
    const CliOptions o = parse({"--config", "/tmp/c.json", "--validate-config"}, error);
    CHECK(o.mode == CliOptions::Mode::validate_config);
    CHECK(o.config_path == "/tmp/c.json");
}

TEST_CASE(cli_collect_only_mode) {
    std::string error;
    const CliOptions o = parse({"--collect-only", "--config", "x.json"}, error);
    CHECK(o.mode == CliOptions::Mode::collect_only);
    CHECK(o.config_path == "x.json");
}

TEST_CASE(cli_dry_run_mode) {
    std::string error;
    const CliOptions o = parse({"--dry-run", "--config", "x.json"}, error);
    CHECK(o.mode == CliOptions::Mode::dry_run);
    CHECK(o.config_path == "x.json");
}

TEST_CASE(cli_help_no_config_required) {
    std::string error;
    const CliOptions o = parse({"--help"}, error);
    CHECK(o.mode == CliOptions::Mode::help);
    CHECK(o.config_path.empty());
}

TEST_CASE(cli_version_no_config_required) {
    std::string error;
    const CliOptions o = parse({"--version"}, error);
    CHECK(o.mode == CliOptions::Mode::version);
    CHECK(o.config_path.empty());
}

TEST_CASE(cli_missing_config_is_usage_error) {
    std::string error;
    CliOptions out;
    std::vector<char*> argv = {const_cast<char*>("prog"), const_cast<char*>("--run")};
    CHECK(!parse_cli(2, argv.data(), out, error));
    CHECK(!error.empty());
}

TEST_CASE(cli_config_without_mode_is_usage_error) {
    std::string error;
    CliOptions out;
    std::vector<char*> argv = {const_cast<char*>("prog"), const_cast<char*>("--config"),
                               const_cast<char*>("x.json")};
    CHECK(!parse_cli(3, argv.data(), out, error));
    CHECK(!error.empty());
}

TEST_CASE(cli_two_modes_is_usage_error) {
    std::string error;
    CliOptions out;
    std::vector<char*> argv = {const_cast<char*>("prog"), const_cast<char*>("--run"),
                               const_cast<char*>("--dry-run")};
    CHECK(!parse_cli(3, argv.data(), out, error));
    CHECK(!error.empty());
}

TEST_CASE(cli_unknown_flag_is_usage_error) {
    std::string error;
    CliOptions out;
    std::vector<char*> argv = {const_cast<char*>("prog"), const_cast<char*>("--frobnicate")};
    CHECK(!parse_cli(2, argv.data(), out, error));
    CHECK(!error.empty());
}

TEST_CASE(cli_config_flag_missing_value_is_usage_error) {
    std::string error;
    CliOptions out;
    std::vector<char*> argv = {const_cast<char*>("prog"), const_cast<char*>("--config")};
    CHECK(!parse_cli(2, argv.data(), out, error));
    CHECK(!error.empty());
}

TEST_CASE(cli_error_text_never_contains_argv_values) {
    // The parse error must be a fixed message, not a reflection of user input
    // (which could carry secrets on the command line).
    std::string error;
    CliOptions out;
    std::vector<char*> argv = {const_cast<char*>("prog"), const_cast<char*>("--run"),
                               const_cast<char*>("--config"), const_cast<char*>("--dry-run")};
    CHECK(!parse_cli(4, argv.data(), out, error));
    CHECK(error.find("--dry-run") == std::string::npos);
}

TEST_CASE(cli_help_and_version_text_are_secret_free) {
    std::ostringstream os;
    xui::print_help(os);
    xui::print_usage(os);
    xui::print_version(os);
    const std::string all = os.str();
    CHECK(!all.empty());
    // The docs must not leak any placeholder credential either.
    CHECK(all.find("TOKEN") == std::string::npos);
    CHECK(all.find("PASSWORD") == std::string::npos);
}

TEST_CASE(cli_exit_codes_are_stable) {
    CHECK(static_cast<int>(ExitCode::kExitOk) == 0);
    CHECK(static_cast<int>(ExitCode::kExitUsage) == 2);
    CHECK(static_cast<int>(ExitCode::kExitConfigError) == 3);
    CHECK(static_cast<int>(ExitCode::kExitInitError) == 4);
    CHECK(static_cast<int>(ExitCode::kExitCollectPartial) == 5);
    CHECK(static_cast<int>(ExitCode::kExitDeliveryFailed) == 6);
}

TEST_MAIN()
