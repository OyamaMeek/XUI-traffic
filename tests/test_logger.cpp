// Logger behavior tests: line structure, level filtering, stream routing,
// secret redaction, and log-level parsing.

#include "test_harness.hpp"
#include "xui_reporter/logger.hpp"

#include <sstream>
#include <string>

namespace {

struct Capture {
    std::ostringstream out;
    std::ostringstream err;
};

}  // namespace

TEST_CASE(logger_writes_level_module_message) {
    Capture c;
    xui::Logger log(xui::LogLevel::info, &c.out, &c.err);
    log.info("config", "loaded");

    std::string line = c.out.str();
    CHECK(line.find("INFO") != std::string::npos);
    CHECK(line.find("config") != std::string::npos);
    CHECK(line.find("loaded") != std::string::npos);
    CHECK(c.err.str().empty());  // info goes to stdout, not stderr
}

TEST_CASE(logger_routes_warn_error_to_stderr) {
    Capture c;
    xui::Logger log(xui::LogLevel::trace, &c.out, &c.err);
    log.trace("m", "tmsg");
    log.info("m", "imsg");
    log.warn("m", "wmsg");
    log.error("m", "emsg");

    CHECK(c.out.str().find("tmsg") != std::string::npos);
    CHECK(c.out.str().find("imsg") != std::string::npos);
    CHECK(c.out.str().find("wmsg") == std::string::npos);
    CHECK(c.out.str().find("emsg") == std::string::npos);

    CHECK(c.err.str().find("wmsg") != std::string::npos);
    CHECK(c.err.str().find("emsg") != std::string::npos);
    CHECK(c.err.str().find("imsg") == std::string::npos);
}

TEST_CASE(logger_filters_below_configured_level) {
    Capture c;
    xui::Logger log(xui::LogLevel::warn, &c.out, &c.err);
    log.trace("m", "tmsg");
    log.debug("m", "dmsg");
    log.info("m", "imsg");
    log.warn("m", "wmsg");
    log.error("m", "emsg");

    CHECK(c.out.str().empty());
    CHECK(c.err.str().find("wmsg") != std::string::npos);
    CHECK(c.err.str().find("emsg") != std::string::npos);
    CHECK(c.err.str().find("tmsg") == std::string::npos);
    CHECK(c.err.str().find("dmsg") == std::string::npos);
    CHECK(c.err.str().find("imsg") == std::string::npos);
}

TEST_CASE(logger_set_level_affects_filtering) {
    Capture c;
    xui::Logger log(xui::LogLevel::info, &c.out, &c.err);
    log.info("m", "before");
    log.set_level(xui::LogLevel::error);
    log.info("m", "after-info");
    log.error("m", "after-error");

    CHECK(c.out.str().find("before") != std::string::npos);
    CHECK(c.out.str().find("after-info") == std::string::npos);
    CHECK(c.err.str().find("after-error") != std::string::npos);
}

TEST_CASE(logger_redacts_registered_secrets) {
    Capture c;
    xui::Logger log(xui::LogLevel::info, &c.out, &c.err);
    log.add_secret("hunter2");
    log.info("auth", "login request carried hunter2 and something");

    std::string line = c.out.str();
    CHECK(line.find("hunter2") == std::string::npos);
    CHECK(line.find("***") != std::string::npos);
    CHECK(line.find("something") != std::string::npos);
}

TEST_CASE(logger_redacts_multiple_secrets) {
    Capture c;
    xui::Logger log(xui::LogLevel::info, &c.out, &c.err);
    log.add_secret("token-A");
    log.add_secret("pass-B");
    log.info("t", "token-A + pass-B inside the line");

    std::string line = c.out.str();
    CHECK(line.find("token-A") == std::string::npos);
    CHECK(line.find("pass-B") == std::string::npos);
    CHECK(line.find("inside the line") != std::string::npos);
}

TEST_CASE(parse_log_level_accepts_names) {
    CHECK(xui::parse_log_level("trace") == xui::LogLevel::trace);
    CHECK(xui::parse_log_level("debug") == xui::LogLevel::debug);
    CHECK(xui::parse_log_level("info") == xui::LogLevel::info);
    CHECK(xui::parse_log_level("warn") == xui::LogLevel::warn);
    CHECK(xui::parse_log_level("warning") == xui::LogLevel::warn);
    CHECK(xui::parse_log_level("error") == xui::LogLevel::error);
    CHECK(xui::parse_log_level("INFO") == xui::LogLevel::info);
    CHECK(xui::parse_log_level("Debug") == xui::LogLevel::debug);
}

TEST_CASE(parse_log_level_rejects_unknown) {
    bool threw = false;
    try {
        (void)xui::parse_log_level("verbose");
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);
}

TEST_MAIN()
