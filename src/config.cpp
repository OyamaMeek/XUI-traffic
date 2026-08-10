#include "xui_reporter/config.hpp"
#include "xui_reporter/logger.hpp"

#include <algorithm>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace xui {

namespace {

// Minimal but strict http(s) URL sanity check: correct scheme, non-empty
// authority, no spaces or control characters. Enough to catch typos before
// any network access; full parsing is left to libcurl at request time.
bool is_valid_http_url(const std::string& url) {
    std::string rest;
    if (url.rfind("http://", 0) == 0) {
        rest = url.substr(7);
    } else if (url.rfind("https://", 0) == 0) {
        rest = url.substr(8);
    } else {
        return false;
    }
    if (rest.empty()) {
        return false;
    }
    const std::size_t auth_end = rest.find_first_of("/?#");
    const std::string authority = rest.substr(0, auth_end);
    if (authority.empty()) {
        return false;
    }
    for (const char c : authority) {
        if (static_cast<unsigned char>(c) <= 0x20 || c == ' ') {
            return false;
        }
    }
    return true;
}

// Secret-safe error: names the JSON path, never the offending value.
[[noreturn]] void json_error(const char* where) {
    throw ConfigError(std::string("config: invalid value for ") + where);
}

}  // namespace

AppConfig load_config(const std::string& path) {
    std::ifstream in(path);
    if (!in) {
        throw ConfigError("config: cannot open file " + path);
    }

    nlohmann::json root;
    try {
        in >> root;
    } catch (const nlohmann::json::parse_error& e) {
        // Value-free on purpose: nlohmann's what() embeds the "last read"
        // token, which for a malformed string is the secret value itself and
        // would leak a password/token prefix. Only the numeric byte position
        // is safe to report.
        throw ConfigError("config: file " + path + " is not valid JSON (parse error at byte " +
                          std::to_string(e.byte) + ")");
    } catch (const nlohmann::json::exception&) {
        throw ConfigError("config: file " + path + " is not valid JSON");
    }
    if (!root.is_object()) {
        throw ConfigError("config: file " + path + " must contain a JSON object at the top level");
    }

    AppConfig cfg;
    try {
        cfg.timezone = root.value("timezone", std::string("Asia/Shanghai"));
        cfg.database_path =
            root.value("database_path", std::string("/var/lib/xui-traffic-reporter/traffic.db"));
        cfg.log_level = root.value("log_level", std::string("info"));

        if (root.contains("telegram")) {
            const nlohmann::json& tg = root.at("telegram");
            if (!tg.is_object()) {
                json_error("telegram (must be an object)");
            }
            cfg.telegram.bot_token = tg.value("bot_token", std::string());
            cfg.telegram.chat_id = tg.value("chat_id", std::string());
            cfg.telegram.parse_mode = tg.value("parse_mode", std::string("HTML"));
            cfg.telegram.message_max_chars = tg.value("message_max_chars", std::size_t{3800});
            cfg.telegram.connect_timeout_seconds = tg.value("connect_timeout_seconds", 10);
            cfg.telegram.request_timeout_seconds = tg.value("request_timeout_seconds", 30);
            cfg.telegram.retry_count = tg.value("retry_count", 3);
        }

        if (root.contains("servers")) {
            if (!root.at("servers").is_array()) {
                json_error("servers (must be an array)");
            }
            for (const nlohmann::json& s : root.at("servers")) {
                if (!s.is_object()) {
                    json_error("servers[] (must be objects)");
                }
                ServerConfig sc;
                sc.id = s.value("id", std::string());
                sc.name = s.value("name", sc.id);
                sc.base_url = s.value("base_url", std::string());
                sc.username = s.value("username", std::string());
                sc.password = s.value("password", std::string());
                sc.verify_tls = s.value("verify_tls", true);
                sc.enabled = s.value("enabled", true);
                sc.connect_timeout_seconds = s.value("connect_timeout_seconds", 10);
                sc.request_timeout_seconds = s.value("request_timeout_seconds", 30);
                if (s.contains("api")) {
                    const nlohmann::json& a = s.at("api");
                    if (!a.is_object()) {
                        json_error("servers[].api (must be an object)");
                    }
                    sc.api.login_path = a.value("login_path", std::string("login"));
                    sc.api.inbounds_path =
                        a.value("inbounds_path", std::string("panel/api/inbounds/list"));
                }
                cfg.servers.push_back(std::move(sc));
            }
        }
    } catch (const nlohmann::json::exception&) {
        // Also value-free: never forward nlohmann's what() here either, so a
        // future library message that embeds a value cannot leak a secret.
        throw ConfigError("config: invalid value for a config field");
    }

    return cfg;
}

void validate_config(const AppConfig& config) {
    if (config.timezone.empty()) {
        throw ConfigError("config: timezone must not be empty");
    }
    if (config.database_path.empty()) {
        throw ConfigError("config: database_path must not be empty");
    }
    try {
        (void)parse_log_level(config.log_level);
    } catch (const std::invalid_argument&) {
        throw ConfigError("config: log_level must be one of trace, debug, info, warn, error");
    }

    if (config.telegram.bot_token.empty()) {
        throw ConfigError("config: telegram.bot_token is required");
    }
    if (config.telegram.chat_id.empty()) {
        throw ConfigError("config: telegram.chat_id is required");
    }
    if (config.telegram.message_max_chars < kMinMessageChars) {
        throw ConfigError("config: telegram.message_max_chars must be >= " +
                          std::to_string(kMinMessageChars) +
                          " (a per-part context line plus the compact header cannot fit below that)");
    }
    if (config.telegram.connect_timeout_seconds <= 0) {
        throw ConfigError("config: telegram.connect_timeout_seconds must be > 0");
    }
    if (config.telegram.request_timeout_seconds <= 0) {
        throw ConfigError("config: telegram.request_timeout_seconds must be > 0");
    }
    if (config.telegram.retry_count < 0) {
        throw ConfigError("config: telegram.retry_count must be >= 0");
    }

    if (config.servers.empty()) {
        throw ConfigError("config: at least one server is required");
    }

    std::vector<std::string> seen_ids;
    seen_ids.reserve(config.servers.size());
    for (const ServerConfig& s : config.servers) {
        if (s.id.empty()) {
            throw ConfigError("config: servers[].id must not be empty");
        }
        if (std::find(seen_ids.begin(), seen_ids.end(), s.id) != seen_ids.end()) {
            throw ConfigError("config: duplicate server id '" + s.id + "'");
        }
        seen_ids.push_back(s.id);

        if (s.username.empty()) {
            throw ConfigError("config: servers['" + s.id + "'].username must not be empty");
        }
        if (s.password.empty()) {
            throw ConfigError("config: servers['" + s.id + "'].password must not be empty");
        }
        if (!is_valid_http_url(s.base_url)) {
            throw ConfigError("config: servers['" + s.id +
                              "'].base_url is not a valid http(s) URL");
        }
        if (s.connect_timeout_seconds <= 0) {
            throw ConfigError("config: servers['" + s.id +
                              "'].connect_timeout_seconds must be > 0");
        }
        if (s.request_timeout_seconds <= 0) {
            throw ConfigError("config: servers['" + s.id +
                              "'].request_timeout_seconds must be > 0");
        }
        if (s.api.login_path.empty()) {
            throw ConfigError("config: servers['" + s.id + "'].api.login_path must not be empty");
        }
        if (s.api.inbounds_path.empty()) {
            throw ConfigError("config: servers['" + s.id +
                              "'].api.inbounds_path must not be empty");
        }
    }
}

std::string join_url(const std::string& base, const std::string& path) {
    std::string b = base;
    while (!b.empty() && b.back() == '/') {
        b.pop_back();
    }
    std::string p = path;
    while (!p.empty() && p.front() == '/') {
        p.erase(0, 1);
    }
    if (b.empty()) {
        return p;
    }
    if (p.empty()) {
        return b;
    }
    return b + "/" + p;
}

}  // namespace xui
