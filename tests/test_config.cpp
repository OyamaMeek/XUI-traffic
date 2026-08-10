// Config loading / validation / URL-joining tests.

#include "test_harness.hpp"
#include "xui_reporter/config.hpp"
#include "xui_reporter/models.hpp"

#include <filesystem>
#include <fstream>
#include <string>

namespace {

// Write `content` to a uniquely named temp JSON file and return its path.
std::string write_temp(const std::string& tag, const std::string& content) {
    static int counter = 0;
    std::error_code ec;
    auto dir = std::filesystem::temp_directory_path(ec);
    if (ec) dir = ".";
    auto path = dir / ("xui_config_" + tag + "_" + std::to_string(++counter) + ".json");
    std::ofstream out(path);
    out << content;
    return path.string();
}

const char* kValidJson = R"({
  "timezone": "Asia/Shanghai",
  "database_path": "/var/lib/xui-traffic-reporter/traffic.db",
  "log_level": "info",
  "telegram": {
    "bot_token": "123456:TEST-TOKEN",
    "chat_id": "-1001234567890",
    "parse_mode": "HTML",
    "message_max_chars": 3800,
    "connect_timeout_seconds": 10,
    "request_timeout_seconds": 30,
    "retry_count": 3
  },
  "servers": [
    {
      "id": "vps-hk-01",
      "name": "香港-01",
      "base_url": "https://example.com/custom-path/",
      "username": "reporter",
      "password": "s3cr3t-pass",
      "verify_tls": false,
      "enabled": true,
      "connect_timeout_seconds": 8,
      "request_timeout_seconds": 25,
      "api": {
        "login_path": "login",
        "inbounds_path": "panel/api/inbounds/list"
      }
    },
    {
      "id": "vps-us-02",
      "base_url": "https://203.0.113.10:8443",
      "username": "monitor",
      "password": "s3cr3t-pass-2"
    }
  ]
})";

const char* kMinimalJson = R"({
  "telegram": { "bot_token": "TOK_MIN", "chat_id": "-1000000" },
  "servers": [
    { "id": "s1", "base_url": "https://example.com", "username": "u", "password": "p" }
  ]
})";

}  // namespace

// --- load_config: happy path with hand-derived literal expectations ---

TEST_CASE(valid_config_loads_all_fields) {
    auto cfg = xui::load_config(write_temp("valid", kValidJson));

    CHECK(cfg.timezone == "Asia/Shanghai");
    CHECK(cfg.database_path == "/var/lib/xui-traffic-reporter/traffic.db");
    CHECK(cfg.log_level == "info");

    CHECK(cfg.telegram.bot_token == "123456:TEST-TOKEN");
    CHECK(cfg.telegram.chat_id == "-1001234567890");
    CHECK(cfg.telegram.parse_mode == "HTML");
    CHECK(cfg.telegram.message_max_chars == 3800);
    CHECK(cfg.telegram.connect_timeout_seconds == 10);
    CHECK(cfg.telegram.request_timeout_seconds == 30);
    CHECK(cfg.telegram.retry_count == 3);

    CHECK(cfg.servers.size() == 2);

    const auto& s0 = cfg.servers[0];
    CHECK(s0.id == "vps-hk-01");
    CHECK(s0.name == "香港-01");
    CHECK(s0.base_url == "https://example.com/custom-path/");
    CHECK(s0.username == "reporter");
    CHECK(s0.password == "s3cr3t-pass");
    CHECK(s0.verify_tls == false);
    CHECK(s0.enabled == true);
    CHECK(s0.connect_timeout_seconds == 8);
    CHECK(s0.request_timeout_seconds == 25);
    CHECK(s0.api.login_path == "login");
    CHECK(s0.api.inbounds_path == "panel/api/inbounds/list");

    const auto& s1 = cfg.servers[1];
    CHECK(s1.id == "vps-us-02");
    CHECK(s1.name == "vps-us-02");       // name defaults to id
    CHECK(s1.verify_tls == true);        // defaults ON
    CHECK(s1.enabled == true);
    CHECK(s1.connect_timeout_seconds == 10);  // defaults applied
    CHECK(s1.request_timeout_seconds == 30);
    CHECK(s1.api.login_path == "login");
    CHECK(s1.api.inbounds_path == "panel/api/inbounds/list");

    xui::validate_config(cfg);  // must not throw
}

TEST_CASE(defaults_applied_on_minimal_config) {
    auto cfg = xui::load_config(write_temp("minimal", kMinimalJson));

    CHECK(cfg.timezone == "Asia/Shanghai");
    CHECK(cfg.database_path == "/var/lib/xui-traffic-reporter/traffic.db");
    CHECK(cfg.log_level == "info");
    CHECK(cfg.telegram.parse_mode == "HTML");
    CHECK(cfg.telegram.message_max_chars == 3800);
    CHECK(cfg.telegram.connect_timeout_seconds == 10);
    CHECK(cfg.telegram.request_timeout_seconds == 30);
    CHECK(cfg.telegram.retry_count == 3);

    CHECK(cfg.servers.size() == 1);
    CHECK(cfg.servers[0].name == "s1");
    CHECK(cfg.servers[0].verify_tls == true);
    CHECK(cfg.servers[0].api.login_path == "login");
    CHECK(cfg.servers[0].api.inbounds_path == "panel/api/inbounds/list");

    xui::validate_config(cfg);
}

TEST_CASE(verify_tls_defaults_true) {
    auto cfg = xui::load_config(write_temp("vtls", R"({
      "telegram": { "bot_token": "T", "chat_id": "-100" },
      "servers": [ { "id": "s1", "base_url": "https://h", "username": "u", "password": "p" } ]
    })"));
    CHECK(cfg.servers[0].verify_tls == true);
}

TEST_CASE(unknown_fields_ignored) {
    auto cfg = xui::load_config(write_temp("unknown", R"({
      "future_top_level": { "a": 1 },
      "telegram": { "bot_token": "tok", "chat_id": "-100", "some_new_field": true },
      "servers": [
        { "id": "s1", "base_url": "https://h", "username": "u", "password": "p",
          "future_server_field": [1,2,3] }
      ]
    })"));
    CHECK(cfg.servers.size() == 1);
    CHECK(cfg.telegram.bot_token == "tok");
    xui::validate_config(cfg);
}

// --- load_config: malformed inputs ---

TEST_CASE(missing_file_throws) {
    CHECK_THROWS_AS(xui::load_config("/nonexistent/xui-config-test-does-not-exist.json"),
                    xui::ConfigError);
}

TEST_CASE(invalid_json_throws) {
    CHECK_THROWS_AS(xui::load_config(write_temp("badjson", "{ not valid json")),
                    xui::ConfigError);
}

TEST_CASE(parse_error_never_leaks_secret) {
    // nlohmann parse errors embed the "last read" token in what(). When the
    // failing token is the secret-bearing string itself (e.g. an unterminated
    // string or a bad escape), that would leak a password/token prefix into
    // the ConfigError message. load_config must emit a value-free message.
    const char* cases[] = {
        // unterminated string holding the sentinel
        R"({"bot_token": "SENTINEL_TOK_1234567890ABCDEF)",
        // forbidden escape inside the secret string
        R"({"bot_token": "SENTINEL_TOK_1234567890ABCDEF\q", "chat_id": "-100"})",
    };
    for (const char* json : cases) {
        std::string msg;
        try {
            xui::load_config(write_temp("parseleak", json));
            CHECK(false);
        } catch (const xui::ConfigError& e) {
            msg = e.what();
        }
        CHECK(msg.find("SENTINEL_TOK_1234567890ABCDEF") == std::string::npos);
        CHECK(msg.find("SENTINEL_TOK_1234") == std::string::npos);
    }
}

TEST_CASE(wrong_type_throws) {
    // bot_token as a number; servers[].id as an object
    CHECK_THROWS_AS(xui::load_config(write_temp("wrongtype", R"({
      "telegram": { "bot_token": 12345, "chat_id": "-100" },
      "servers": [ { "id": { "oops": true }, "base_url": "https://h",
                     "username": "u", "password": "p" } ]
    })")), xui::ConfigError);
}

TEST_CASE(top_level_must_be_object) {
    CHECK_THROWS_AS(xui::load_config(write_temp("array", "[1,2,3]")), xui::ConfigError);
}

// --- validate_config: required fields / semantic rules ---

TEST_CASE(missing_bot_token_throws) {
    auto cfg = xui::load_config(write_temp("notoken", R"({
      "telegram": { "chat_id": "-100" },
      "servers": [ { "id": "s1", "base_url": "https://h", "username": "u", "password": "p" } ]
    })"));
    bool threw = false;
    std::string msg;
    try {
        xui::validate_config(cfg);
    } catch (const xui::ConfigError& e) {
        threw = true;
        msg = e.what();
    }
    CHECK(threw);
    CHECK(msg.find("bot_token") != std::string::npos);
}

TEST_CASE(missing_chat_id_throws) {
    auto cfg = xui::load_config(write_temp("nochat", R"({
      "telegram": { "bot_token": "T" },
      "servers": [ { "id": "s1", "base_url": "https://h", "username": "u", "password": "p" } ]
    })"));
    CHECK_THROWS_AS(xui::validate_config(cfg), xui::ConfigError);
}

TEST_CASE(duplicate_server_id_throws) {
    auto cfg = xui::load_config(write_temp("dup", R"({
      "telegram": { "bot_token": "T", "chat_id": "-100" },
      "servers": [
        { "id": "vps-a", "base_url": "https://h1", "username": "u", "password": "p" },
        { "id": "vps-a", "base_url": "https://h2", "username": "u", "password": "p" }
      ]
    })"));
    bool threw = false;
    std::string msg;
    try {
        xui::validate_config(cfg);
    } catch (const xui::ConfigError& e) {
        threw = true;
        msg = e.what();
    }
    CHECK(threw);
    CHECK(msg.find("vps-a") != std::string::npos);
}

TEST_CASE(empty_servers_throws) {
    auto cfg = xui::load_config(write_temp("nohosts", R"({
      "telegram": { "bot_token": "T", "chat_id": "-100" },
      "servers": []
    })"));
    CHECK_THROWS_AS(xui::validate_config(cfg), xui::ConfigError);
}

TEST_CASE(missing_server_id_throws) {
    auto cfg = xui::load_config(write_temp("noid", R"({
      "telegram": { "bot_token": "T", "chat_id": "-100" },
      "servers": [ { "base_url": "https://h", "username": "u", "password": "p" } ]
    })"));
    CHECK_THROWS_AS(xui::validate_config(cfg), xui::ConfigError);
}

TEST_CASE(missing_server_credentials_throws) {
    auto cfg = xui::load_config(write_temp("nocred", R"({
      "telegram": { "bot_token": "T", "chat_id": "-100" },
      "servers": [ { "id": "s1", "base_url": "https://h", "password": "p" } ]
    })"));
    CHECK_THROWS_AS(xui::validate_config(cfg), xui::ConfigError);
}

TEST_CASE(invalid_base_url_throws) {
    const char* bad[] = {"", "not-a-url", "ftp://host", "https://", "http://",
                         "https://has space.com", "//missing-scheme.com"};
    for (int i = 0; const char* url : bad) {
        auto cfg = xui::load_config(write_temp("badurl" + std::to_string(++i), R"({
          "telegram": { "bot_token": "T", "chat_id": "-100" },
          "servers": [ { "id": "s1", "base_url": ")" + std::string(url) +
                        R"(", "username": "u", "password": "p" } ]
        })"));
        bool threw = false;
        try {
            xui::validate_config(cfg);
        } catch (const xui::ConfigError&) {
            threw = true;
        }
        CHECK(threw);
    }
}

TEST_CASE(invalid_timeouts_throw) {
    const char* bad_timeouts[] = {
        R"({"telegram": {"bot_token":"T","chat_id":"-100","connect_timeout_seconds":0},
            "servers":[{"id":"s1","base_url":"https://h","username":"u","password":"p"}]})",
        R"({"telegram": {"bot_token":"T","chat_id":"-100","connect_timeout_seconds":-5},
            "servers":[{"id":"s1","base_url":"https://h","username":"u","password":"p"}]})",
        R"({"telegram": {"bot_token":"T","chat_id":"-100","request_timeout_seconds":0},
            "servers":[{"id":"s1","base_url":"https://h","username":"u","password":"p"}]})",
        R"({"telegram": {"bot_token":"T","chat_id":"-100","message_max_chars":0},
            "servers":[{"id":"s1","base_url":"https://h","username":"u","password":"p"}]})",
        R"({"telegram": {"bot_token":"T","chat_id":"-100","retry_count":-1},
            "servers":[{"id":"s1","base_url":"https://h","username":"u","password":"p"}]})",
        R"({"telegram": {"bot_token":"T","chat_id":"-100"},
            "servers":[{"id":"s1","base_url":"https://h","username":"u","password":"p",
                        "request_timeout_seconds":0}]})",
    };
    for (const char* json : bad_timeouts) {
        auto cfg = xui::load_config(write_temp("badtimeout", json));
        bool threw = false;
        try {
            xui::validate_config(cfg);
        } catch (const xui::ConfigError&) {
            threw = true;
        }
        CHECK(threw);
    }
}

TEST_CASE(message_max_chars_below_minimum_throws) {
    // Below the documented practical minimum (100) a per-part context line
    // plus the compact header cannot fit, so validate_config fails at config
    // time instead of letting build_report_parts reject it at runtime.
    const std::string server_json =
        R"("servers":[{"id":"s1","base_url":"https://h","username":"u","password":"p"}])";

    bool threw = false;
    auto below = xui::load_config(
        write_temp("minchars",
                   R"({"telegram": {"bot_token":"T","chat_id":"-100","message_max_chars":99},)" +
                       server_json + "}"));
    try {
        xui::validate_config(below);
    } catch (const xui::ConfigError&) {
        threw = true;
    }
    CHECK(threw);

    // Exactly at the minimum is accepted.
    auto at_min = xui::load_config(
        write_temp("minchars",
                   R"({"telegram": {"bot_token":"T","chat_id":"-100","message_max_chars":100},)" +
                       server_json + "}"));
    xui::validate_config(at_min);
    CHECK(at_min.telegram.message_max_chars == xui::kMinMessageChars);
}

TEST_CASE(nonpositive_server_connect_timeout_throws) {
    // server connect_timeout_seconds must be > 0 (binding validation rule).
    const char* bad[] = {
        R"({"telegram": {"bot_token":"T","chat_id":"-100"},
            "servers":[{"id":"s1","base_url":"https://h","username":"u","password":"p",
                        "connect_timeout_seconds":0}]})",
        R"({"telegram": {"bot_token":"T","chat_id":"-100"},
            "servers":[{"id":"s1","base_url":"https://h","username":"u","password":"p",
                        "connect_timeout_seconds":-3}]})",
    };
    for (const char* json : bad) {
        auto cfg = xui::load_config(write_temp("badconnto", json));
        bool threw = false;
        try {
            xui::validate_config(cfg);
        } catch (const xui::ConfigError&) {
            threw = true;
        }
        CHECK(threw);
    }
}

TEST_CASE(invalid_log_level_throws) {
    auto cfg = xui::load_config(write_temp("badloglevel", R"({
      "log_level": "noisy",
      "telegram": { "bot_token": "T", "chat_id": "-100" },
      "servers": [ { "id": "s1", "base_url": "https://h", "username": "u", "password": "p" } ]
    })"));
    CHECK_THROWS_AS(xui::validate_config(cfg), xui::ConfigError);
}

// --- secret-safe errors ---

TEST_CASE(validation_errors_never_contain_secrets) {
    auto cfg = xui::load_config(write_temp("secret", R"({
      "telegram": { "bot_token": "TOK_ABC_12345", "chat_id": "-100" },
      "servers": [
        { "id": "s1", "base_url": "https://h1", "username": "u", "password": "PASS_ABC_12345" },
        { "id": "s1", "base_url": "https://h2", "username": "u", "password": "OTHER_PASS_999" }
      ]
    })"));
    std::string msg;
    try {
        xui::validate_config(cfg);
        CHECK(false);
    } catch (const xui::ConfigError& e) {
        msg = e.what();
    }
    CHECK(msg.find("TOK_ABC_12345") == std::string::npos);
    CHECK(msg.find("PASS_ABC_12345") == std::string::npos);
    CHECK(msg.find("OTHER_PASS_999") == std::string::npos);
    CHECK(msg.find("duplicate server id") != std::string::npos);
}

TEST_CASE(load_errors_never_contain_secrets) {
    // A type error on a field whose sibling holds a secret must not leak it.
    std::string json = R"({
      "telegram": { "bot_token": "TOK_XYZ_777", "chat_id": 12345 },
      "servers": [ { "id": "s1", "base_url": "https://h", "username": "u",
                     "password": "PASS_XYZ_777" } ]
    })";
    std::string msg;
    try {
        xui::load_config(write_temp("secreterr", json));
        CHECK(false);
    } catch (const xui::ConfigError& e) {
        msg = e.what();
    }
    CHECK(msg.find("TOK_XYZ_777") == std::string::npos);
    CHECK(msg.find("PASS_XYZ_777") == std::string::npos);
}

// --- join_url ---

TEST_CASE(join_url_trailing_slash_base) {
    CHECK(xui::join_url("https://example.com/custom-path/", "login") ==
          "https://example.com/custom-path/login");
}

TEST_CASE(join_url_no_trailing_slash_base) {
    CHECK(xui::join_url("https://example.com/custom-path", "login") ==
          "https://example.com/custom-path/login");
}

TEST_CASE(join_url_leading_slash_path) {
    CHECK(xui::join_url("https://example.com/custom-path/", "/login") ==
          "https://example.com/custom-path/login");
}

TEST_CASE(join_url_root_base) {
    CHECK(xui::join_url("https://example.com/", "login") ==
          "https://example.com/login");
}

TEST_CASE(join_url_empty_path) {
    CHECK(xui::join_url("https://example.com/custom-path/", "") ==
          "https://example.com/custom-path");
}

TEST_CASE(join_url_scheme_less_base) {
    CHECK(xui::join_url("example.com/x/", "login") == "example.com/x/login");
}

TEST_CASE(join_url_inbounds_path) {
    CHECK(xui::join_url("https://example.com/custom-path/", "panel/api/inbounds/list") ==
          "https://example.com/custom-path/panel/api/inbounds/list");
}

// --- models: compile + shape guard for later tasks ---

TEST_CASE(models_contract_compiles) {
    xui::TrafficCounter tc;
    CHECK(tc.up == 0 && tc.down == 0 && tc.total == 0);

    xui::ClientTraffic ct;
    ct.email = "alice@example";
    ct.traffic.up = 100;
    CHECK(ct.enabled == true);
    CHECK(ct.email == "alice@example");
    CHECK(ct.traffic.up == 100);

    xui::InboundTraffic in;
    in.inbound_id = 7;
    in.remark = "HK-VLESS";
    in.clients.push_back(ct);
    CHECK(in.clients.size() == 1);
    CHECK(in.clients[0].email == "alice@example");

    xui::ServerTraffic st;
    st.server_id = "vps-hk-01";
    st.inbounds.push_back(in);
    CHECK(st.inbounds.size() == 1);
    CHECK(st.inbounds[0].inbound_id == 7);
}

TEST_MAIN()
