#pragma once

#include <cstddef>
#include <string>

namespace xui {

// Error categories for network and 3X-UI operations (CLAUDE.md 3.8).
// `none` means the HTTP transaction produced a response with any status.
enum class ErrorCategory {
    none = 0,
    config_error,
    dns_error,
    connect_error,
    timeout,
    tls_error,
    login_failed,
    http_error,
    unauthorized,
    api_error,
    json_parse_error,
    schema_error,
    database_error,
    telegram_error,
    unknown_error,
};

// Stable, secret-safe name for a category (e.g. "login_failed").
const char* error_category_name(ErrorCategory category);

// Result of a single HTTP request. When `category` is `none` an HTTP response
// was received (check `http_status`); otherwise no usable response arrived and
// `error_message` holds a short, secret-safe description (no passwords,
// tokens, cookies, or credential-bearing URLs).
struct HttpResponse {
    int http_status = 0;       // 0 when no HTTP response was received
    std::string body;
    ErrorCategory category = ErrorCategory::none;
    std::string error_message;

    // True when an HTTP response with a 2xx status was received.
    bool ok() const noexcept {
        return category == ErrorCategory::none && http_status >= 200 && http_status < 300;
    }
};

// RAII wrapper around one libcurl easy handle with its own isolated in-memory
// cookie engine. One instance = one cookie jar; servers must use separate
// instances so cookies can never leak across panels. Instances are neither
// copyable nor movable.
//
// Timeouts and retries are finite. Transient transport failures (DNS,
// connect, timeout) are retried up to `retry_count` additional times; TLS,
// config, and HTTP-status outcomes are never retried here because the policy
// for those belongs to the caller (e.g. exactly one relogin on 401).
// Redirects are not followed. Response bodies are capped at
// `max_response_bytes` to bound memory use.
class HttpClient {
public:
    explicit HttpClient(int connect_timeout_seconds = 10,
                        int request_timeout_seconds = 30,
                        bool verify_tls = true,
                        int retry_count = 2,
                        std::size_t max_response_bytes = 16u * 1024u * 1024u);
    ~HttpClient();

    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;
    HttpClient(HttpClient&&) = delete;
    HttpClient& operator=(HttpClient&&) = delete;

    // Perform one logical request. `method` is "GET" or "POST"; `body` and
    // `content_type` are used only for POST. Never throws for network errors.
    HttpResponse request(const std::string& method,
                         const std::string& url,
                         const std::string& body = {},
                         const std::string& content_type = {});

private:
    HttpResponse perform_once(const std::string& method, const std::string& url,
                              const std::string& body, const std::string& content_type);

    // Opaque libcurl handles. `CURL` is `typedef void CURL` and `curl_slist`
    // is a struct, so both are stored as void* to keep the curl headers out
    // of the public interface; the .cpp casts them back. `holds_global_ref_`
    // tracks a reference on the process-wide curl_global_init/cleanup guard
    // (acquired in the constructor, released in the destructor).
    void* curl_;
    void* headers_;
    bool holds_global_ref_ = false;
    int connect_timeout_seconds_;
    int request_timeout_seconds_;
    bool verify_tls_;
    int retry_count_;
    std::size_t max_response_bytes_;
};

}  // namespace xui
