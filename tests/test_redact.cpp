// Redaction helper tests.

#include "test_harness.hpp"
#include "xui_reporter/redact.hpp"

#include <string>
#include <vector>

TEST_CASE(mask_secret_never_leaks_value) {
    const std::string out = xui::redact::mask_secret("hunter2-super-secret");
    CHECK(out.find("hunter2-super-secret") == std::string::npos);
    CHECK(out.size() > 0);
}

TEST_CASE(mask_secret_handles_empty) {
    CHECK(xui::redact::mask_secret("").size() > 0);
}

TEST_CASE(redact_url_strips_query) {
    CHECK(xui::redact::redact_url("https://host/login?a=1&b=2") == "https://host/login");
}

TEST_CASE(redact_url_strips_userinfo) {
    CHECK(xui::redact::redact_url("https://user:pass@host/path") == "https://host/path");
}

TEST_CASE(redact_url_strips_userinfo_and_query) {
    CHECK(xui::redact::redact_url("https://user:secret@host/login?token=abc") ==
          "https://host/login");
}

TEST_CASE(redact_url_strips_fragment) {
    CHECK(xui::redact::redact_url("https://host/page#section") == "https://host/page");
}

TEST_CASE(redact_url_keeps_plain_url) {
    CHECK(xui::redact::redact_url("https://host/a/b") == "https://host/a/b");
}

TEST_CASE(redact_url_strips_query_without_scheme) {
    CHECK(xui::redact::redact_url("host/path?x=1") == "host/path");
}

TEST_CASE(sanitize_replaces_secrets) {
    const std::string out = xui::redact::sanitize(
        "password=hunter2 token=supersecret", std::vector<std::string>{"hunter2"});
    CHECK(out.find("hunter2") == std::string::npos);
    CHECK(out.find("***") != std::string::npos);
}

TEST_CASE(sanitize_no_secret_is_noop) {
    CHECK(xui::redact::sanitize("hello world", std::vector<std::string>{"nothing-here"}) ==
          "hello world");
}

TEST_CASE(sanitize_empty_secrets_is_noop) {
    CHECK(xui::redact::sanitize("hello world", {}) == "hello world");
}

TEST_CASE(sanitize_removes_each_secret) {
    const std::string out = xui::redact::sanitize(
        "a has tok-A and pass-B", std::vector<std::string>{"tok-A", "pass-B"});
    CHECK(out.find("tok-A") == std::string::npos);
    CHECK(out.find("pass-B") == std::string::npos);
}

TEST_CASE(sanitize_ignores_empty_secret_entry) {
    CHECK(xui::redact::sanitize("hello world", std::vector<std::string>{"", "world"}) ==
          "hello ***");
}

TEST_MAIN()
