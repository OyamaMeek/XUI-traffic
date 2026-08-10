// 3X-UI login + inbounds collection over libcurl, with a per-call isolated
// cookie session, exactly one relogin on an unauthorized inbounds response,
// and secret-safe logging (CLAUDE.md 3.2, 3.8, 8).

#include "xui_reporter/three_xui_client.hpp"

#include <cctype>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

namespace xui {

namespace {

// application/x-www-form-urlencoded percent-encoding. Unreserved characters
// are kept verbatim; everything else (including space, '@', '/') is %-encoded.
std::string url_encode(const std::string& s) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size());
    for (const unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

// Tri-state view of the JSON `success` business flag (CLAUDE.md 3.2). Used to
// distinguish "panel said no" (api_failure) from "not even JSON" (not_json),
// which must map to different error categories. Never throws.
enum class BusinessStatus { ok, api_failure, not_json };

BusinessStatus business_status(const std::string& body) {
    try {
        const nlohmann::json j = nlohmann::json::parse(body);
        const auto it = j.find("success");
        if (it != j.end() && it->is_boolean() && it->get<bool>()) {
            return BusinessStatus::ok;
        }
        return BusinessStatus::api_failure;
    } catch (const nlohmann::json::exception&) {
        return BusinessStatus::not_json;
    }
}

// HTTP statuses treated as an expired/unauthorized session on the inbounds
// request, which triggers exactly one re-login.
bool is_unauthorized(int http_status) {
    return http_status == 401 || http_status == 403;
}

// Conservative detection for panels that report an expired session in a 200
// JSON business failure. It only recognizes explicit authentication/session
// wording; unrelated success=false responses remain api_error.
bool business_unauthorized(const std::string& body) {
    try {
        const nlohmann::json j = nlohmann::json::parse(body);
        if (j.value("success", true)) return false;
        std::string message;
        for (const char* key : {"msg", "message"}) {
            const auto it = j.find(key);
            if (it != j.end() && it->is_string()) { message += it->get<std::string>(); message += ' '; }
        }
        std::string normalized;
        normalized.reserve(message.size());
        for (unsigned char c : message) normalized.push_back(static_cast<char>(std::tolower(c)));
        static const char* terms[] = {"unauthorized", "not logged in", "not login", "login required",
                                      "session expired", "session invalid", "invalid session", "未登录", "登录失效", "会话过期", "会话失效"};
        for (const char* term : terms) if (normalized.find(term) != std::string::npos) return true;
    } catch (const nlohmann::json::exception&) { }
    return false;
}

// Build a failed CollectResult, log the collection-failure event with only
// secret-safe fields, and hand it back.
CollectResult fail(CollectResult result, ErrorCategory category, int http_status,
                   const std::string& message, Logger& logger, const std::string& server_id) {
    result.success = false;
    result.category = category;
    result.http_status = http_status;
    result.error_message = message;
    std::string line = "server=" + server_id + " event=collection_failed category=" +
                       error_category_name(category);
    if (http_status > 0) {
        line += " http_status=" + std::to_string(http_status);
    }
    logger.error("three_xui", line);
    return result;
}

CollectResult login_failure(CollectResult result, int http_status, Logger& logger,
                            const std::string& server_id) {
    result.success = false;
    result.category = ErrorCategory::login_failed;
    result.http_status = http_status;
    result.error_message = "login failed (HTTP " + std::to_string(http_status) + ")";
    logger.error("three_xui", "server=" + server_id + " event=login_failed http_status=" +
                                  std::to_string(http_status));
    return result;
}

}  // namespace

CollectResult ThreeXuiClient::collect(const ServerConfig& config, Logger& logger) {
    CollectResult result;
    result.traffic.server_id = config.id;
    result.traffic.server_name = config.name;

    // Defense in depth: the password must never surface in any log line even
    // if a future log call accidentally includes it.
    logger.add_secret(config.password);

    if (!config.verify_tls) {
        logger.warn("three_xui", "server=" + config.id + " event=tls_verification_disabled");
    }

    // One isolated libcurl session (and cookie jar) per server per call.
    HttpClient http(config.connect_timeout_seconds, config.request_timeout_seconds,
                    config.verify_tls);

    const std::string login_url = join_url(config.base_url, config.api.login_path);
    const std::string inbounds_url = join_url(config.base_url, config.api.inbounds_path);
    const std::string login_body =
        "username=" + url_encode(config.username) + "&password=" + url_encode(config.password);

    // --- Login ---
    logger.info("three_xui", "server=" + config.id + " event=login_started");
    HttpResponse login = http.request("POST", login_url, login_body,
                                      "application/x-www-form-urlencoded");
    if (login.category != ErrorCategory::none) {
        return fail(std::move(result), login.category, login.http_status, login.error_message,
                    logger, config.id);
    }
    if (login.http_status != 200 || business_status(login.body) != BusinessStatus::ok) {
        return login_failure(std::move(result), login.http_status, logger, config.id);
    }

    // --- Inbounds (exactly one relogin if the session went stale) ---
    HttpResponse inbounds = http.request("GET", inbounds_url);
    if (inbounds.category == ErrorCategory::none &&
        (is_unauthorized(inbounds.http_status) ||
         (inbounds.http_status == 200 && business_unauthorized(inbounds.body)))) {
        logger.info("three_xui", "server=" + config.id + " event=relogin_started");
        HttpResponse relogin = http.request("POST", login_url, login_body,
                                            "application/x-www-form-urlencoded");
        if (relogin.category != ErrorCategory::none) {
            return fail(std::move(result), relogin.category, relogin.http_status,
                        relogin.error_message, logger, config.id);
        }
        if (relogin.http_status != 200 || business_status(relogin.body) != BusinessStatus::ok) {
            return login_failure(std::move(result), relogin.http_status, logger, config.id);
        }
        inbounds = http.request("GET", inbounds_url);
        if (inbounds.category == ErrorCategory::none &&
        (is_unauthorized(inbounds.http_status) ||
         (inbounds.http_status == 200 && business_unauthorized(inbounds.body)))) {
            return fail(std::move(result), ErrorCategory::unauthorized, inbounds.http_status,
                        "session unauthorized after re-login", logger, config.id);
        }
    }

    if (inbounds.category != ErrorCategory::none) {
        return fail(std::move(result), inbounds.category, inbounds.http_status,
                    inbounds.error_message, logger, config.id);
    }
    if (inbounds.http_status != 200) {
        return fail(std::move(result), ErrorCategory::http_error, inbounds.http_status,
                    "inbounds request failed (HTTP " + std::to_string(inbounds.http_status) + ")",
                    logger, config.id);
    }

    // Distinguish "panel said no" from "response is not JSON at all".
    switch (business_status(inbounds.body)) {
        case BusinessStatus::ok:
            break;
        case BusinessStatus::api_failure:
            return fail(std::move(result), ErrorCategory::api_error, 200,
                        "inbounds response reported failure", logger, config.id);
        case BusinessStatus::not_json:
            return fail(std::move(result), ErrorCategory::json_parse_error, 200,
                        "inbounds response is not valid JSON", logger, config.id);
    }

    try {
        result.traffic =
            parse_inbounds_response(inbounds.body, config.id, config.name, result.warnings);
    } catch (const ParserError& e) {
        return fail(std::move(result), e.category(), 200, e.what(), logger, config.id);
    }

    result.success = true;
    result.category = ErrorCategory::none;
    std::size_t client_count = 0;
    for (const InboundTraffic& in : result.traffic.inbounds) {
        client_count += in.clients.size();
    }
    logger.info("three_xui", "server=" + config.id + " event=collection_succeeded inbounds=" +
                                 std::to_string(result.traffic.inbounds.size()) +
                                 " clients=" + std::to_string(client_count));
    return result;
}

}  // namespace xui
