#pragma once

#include <cstddef>
#include <stdexcept>
#include <string>
#include <vector>

namespace xui {

// Thrown for any configuration problem. Messages are secret-safe: they may
// name the field and server id but never contain passwords, tokens, or
// other credential values.
class ConfigError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Per-server API path overrides, to cope with 3X-UI version / base-path
// differences. Paths are relative and joined onto base_url at call time.
struct ApiOverrides {
    std::string login_path = "login";
    std::string inbounds_path = "panel/api/inbounds/list";
};

struct TelegramConfig {
    std::string bot_token;
    std::string chat_id;
    std::string parse_mode = "HTML";
    std::size_t message_max_chars = 3800;
    int connect_timeout_seconds = 10;
    int request_timeout_seconds = 30;
    int retry_count = 3;
};

// Practical minimum for telegram.message_max_chars. Below this, a per-part
// context line (date + name + part i/n) plus the smallest compact header
// cannot fit, and build_report_parts would reject the value at runtime, so
// validate_config enforces the floor here to fail at config time instead.
// The default (3800) is far above it; values in [kMinMessageChars, 146] use a
// compact header/context, values >= 147 use the full verbose header.
inline constexpr std::size_t kMinMessageChars = 100;

struct ServerConfig {
    std::string id;            // stable, unique, non-empty
    std::string name;          // display name; defaults to id
    std::string base_url;      // http(s)://host[:port][/base-path/]
    std::string username;
    std::string password;
    bool verify_tls = true;    // TLS verification defaults ON per server
    bool enabled = true;
    int connect_timeout_seconds = 10;
    int request_timeout_seconds = 30;
    ApiOverrides api;
};

struct AppConfig {
    std::string timezone = "Asia/Shanghai";
    std::string database_path = "/var/lib/xui-traffic-reporter/traffic.db";
    std::string log_level = "info";
    TelegramConfig telegram;
    std::vector<ServerConfig> servers;
};

// Parse the JSON config file. Throws ConfigError on unreadable file,
// invalid JSON, or wrong-typed known fields. Unknown fields are ignored.
// Does NOT perform semantic validation; call validate_config() separately.
AppConfig load_config(const std::string& path);

// Semantic validation: required fields, duplicate server ids, URL and
// timeout sanity, log level. Throws ConfigError on the first problem.
void validate_config(const AppConfig& config);

// Join a base URL (with optional custom base path and trailing slash) and a
// relative path with a single '/', normalizing trailing/leading slashes.
std::string join_url(const std::string& base, const std::string& path);

}  // namespace xui
