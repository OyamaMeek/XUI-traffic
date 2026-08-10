#include "xui_reporter/http_client.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <stdexcept>
#include <string>

namespace xui {

namespace {

// Process-wide libcurl init/cleanup, reference counted and mutex guarded so
// concurrent HttpClient construction is safe (curl_global_init is not itself
// thread safe). The first construction calls curl_global_init; the last
// destruction calls curl_global_cleanup. Returns false only when
// curl_global_init itself failed, in which case the caller aborts without
// touching any handle or secret.
std::mutex g_curl_mu;
int g_curl_refs = 0;
bool g_curl_init_ok = false;

bool curl_acquire_global() {
    std::lock_guard<std::mutex> lock(g_curl_mu);
    if (g_curl_refs == 0) {
        // Initialize only on the first reference and only take the reference
        // after init succeeds, so a failed curl_global_init leaves the
        // process in a retryable state rather than with a leaked refcount.
        if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
            g_curl_init_ok = false;
            return false;
        }
        g_curl_init_ok = true;
    }
    ++g_curl_refs;
    return true;
}

void curl_release_global() {
    std::lock_guard<std::mutex> lock(g_curl_mu);
    if (--g_curl_refs == 0) {
        curl_global_cleanup();
        g_curl_init_ok = false;
    }
}

struct WriteContext {
    std::string* body;
    std::size_t cap;
    bool overflow = false;
};

// Append to the response buffer, aborting the transfer when the cap is hit.
// All size arithmetic is overflow-safe: a chunk whose byte count cannot be
// represented, or that would push the buffer past the cap, aborts the
// transfer (returning 0 signals the abort to libcurl).
size_t write_callback(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* ctx = static_cast<WriteContext*>(userdata);
    if (size == 0 || nmemb == 0 || nmemb > SIZE_MAX / size) {
        ctx->overflow = true;
        return 0;
    }
    const size_t n = size * nmemb;
    if (n > ctx->cap || ctx->body->size() > ctx->cap - n) {
        ctx->overflow = true;
        return 0;
    }
    ctx->body->append(ptr, n);
    return n;
}

ErrorCategory categorize(CURLcode code) {
    switch (code) {
        case CURLE_OK:
            return ErrorCategory::none;
        case CURLE_COULDNT_RESOLVE_HOST:
        case CURLE_COULDNT_RESOLVE_PROXY:
            return ErrorCategory::dns_error;
        case CURLE_OPERATION_TIMEDOUT:
            return ErrorCategory::timeout;
        case CURLE_SSL_CONNECT_ERROR:
        case CURLE_PEER_FAILED_VERIFICATION:
        case CURLE_SSL_CERTPROBLEM:
        case CURLE_SSL_CIPHER:
        case CURLE_SSL_INVALIDCERTSTATUS:
        case CURLE_SSL_ISSUER_ERROR:
        case CURLE_SSL_PINNEDPUBKEYNOTMATCH:
            return ErrorCategory::tls_error;
        case CURLE_COULDNT_CONNECT:
        case CURLE_SEND_ERROR:
        case CURLE_RECV_ERROR:
        case CURLE_GOT_NOTHING:
            return ErrorCategory::connect_error;
        case CURLE_URL_MALFORMAT:
            return ErrorCategory::config_error;
        default:
            return ErrorCategory::unknown_error;
    }
}

// CURLE_SSL_CACERT is deprecated and, since libcurl 7.66, is only an alias of
// CURLE_PEER_FAILED_VERIFICATION (a preprocessor macro on Debian/Homebrew
// builds, an enum alias in Apple's fork). A `case CURLE_SSL_CACERT:` label
// would therefore duplicate the PEER_FAILED_VERIFICATION case above and fail
// to compile. If a future libcurl ever defines CURLE_SSL_CACERT as its own
// distinct value again, this assertion fails and the case must be restored.
#if defined(CURLE_SSL_CACERT)
static_assert(CURLE_SSL_CACERT == CURLE_PEER_FAILED_VERIFICATION,
              "CURLE_SSL_CACERT is no longer an alias of CURLE_PEER_FAILED_VERIFICATION; "
              "add its case back to categorize()");
#endif

// Short, secret-safe message for a transport error. Deliberately never
// embeds curl's textual error or the request URL.
const char* describe(ErrorCategory category) {
    switch (category) {
        case ErrorCategory::config_error:
            return "invalid request URL";
        case ErrorCategory::dns_error:
            return "could not resolve host";
        case ErrorCategory::connect_error:
            return "connection failed";
        case ErrorCategory::timeout:
            return "request timed out";
        case ErrorCategory::tls_error:
            return "TLS verification failed";
        default:
            return "network error";
    }
}

// Only transient transport failures deserve an automatic retry.
bool retryable(ErrorCategory category) {
    return category == ErrorCategory::dns_error || category == ErrorCategory::connect_error ||
           category == ErrorCategory::timeout;
}

}  // namespace

const char* error_category_name(ErrorCategory category) {
    switch (category) {
        case ErrorCategory::none:
            return "none";
        case ErrorCategory::config_error:
            return "config_error";
        case ErrorCategory::dns_error:
            return "dns_error";
        case ErrorCategory::connect_error:
            return "connect_error";
        case ErrorCategory::timeout:
            return "timeout";
        case ErrorCategory::tls_error:
            return "tls_error";
        case ErrorCategory::login_failed:
            return "login_failed";
        case ErrorCategory::http_error:
            return "http_error";
        case ErrorCategory::unauthorized:
            return "unauthorized";
        case ErrorCategory::api_error:
            return "api_error";
        case ErrorCategory::json_parse_error:
            return "json_parse_error";
        case ErrorCategory::schema_error:
            return "schema_error";
        case ErrorCategory::database_error:
            return "database_error";
        case ErrorCategory::telegram_error:
            return "telegram_error";
        case ErrorCategory::unknown_error:
            return "unknown_error";
    }
    return "unknown_error";
}

HttpClient::HttpClient(int connect_timeout_seconds, int request_timeout_seconds, bool verify_tls,
                       int retry_count, std::size_t max_response_bytes)
    : curl_(nullptr),
      headers_(nullptr),
      holds_global_ref_(false),
      connect_timeout_seconds_(connect_timeout_seconds),
      request_timeout_seconds_(request_timeout_seconds),
      verify_tls_(verify_tls),
      retry_count_(std::max(0, retry_count)),
      max_response_bytes_(max_response_bytes) {
    // Acquire a reference on the process-wide libcurl init. On failure nothing
    // has been allocated yet and the constructor aborts with a generic,
    // secret-free message.
    if (!curl_acquire_global()) {
        throw std::runtime_error("libcurl failed to initialize");
    }
    holds_global_ref_ = true;

    curl_ = curl_easy_init();
    if (curl_ == nullptr) {
        curl_release_global();
        holds_global_ref_ = false;
        throw std::runtime_error("libcurl failed to create an easy handle");
    }

    // Isolated in-memory cookie engine: CURLOPT_COOKIEFILE with an empty file
    // name enables the engine without reading or writing any file.
    curl_easy_setopt(curl_, CURLOPT_COOKIEFILE, "");
    curl_easy_setopt(curl_, CURLOPT_NOSIGNAL, 1L);
    // Never follow redirects: a redirect to another host must not receive
    // our credentials.
    curl_easy_setopt(curl_, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl_, CURLOPT_USERAGENT, "xui-traffic-reporter/0.1");

    curl_easy_setopt(curl_, CURLOPT_TIMEOUT_MS,
                     static_cast<long>(request_timeout_seconds_) * 1000L);
    curl_easy_setopt(curl_, CURLOPT_CONNECTTIMEOUT_MS,
                     static_cast<long>(connect_timeout_seconds_) * 1000L);

    // TLS verification defaults ON; disabled only per configured server.
    curl_easy_setopt(curl_, CURLOPT_SSL_VERIFYPEER, verify_tls_ ? 1L : 0L);
    curl_easy_setopt(curl_, CURLOPT_SSL_VERIFYHOST, verify_tls_ ? 2L : 0L);

    curl_easy_setopt(curl_, CURLOPT_WRITEFUNCTION, write_callback);
}

HttpClient::~HttpClient() {
    if (headers_ != nullptr) {
        curl_slist_free_all(static_cast<struct curl_slist*>(headers_));
    }
    if (curl_ != nullptr) {
        curl_easy_cleanup(curl_);
    }
    if (holds_global_ref_) {
        holds_global_ref_ = false;
        curl_release_global();
    }
}

HttpResponse HttpClient::perform_once(const std::string& method, const std::string& url,
                                      const std::string& body, const std::string& content_type) {
    HttpResponse result;

    // Rebuild the header list every request so a previous Content-Type or
    // Expect override never leaks into a later request.
    if (headers_ != nullptr) {
        curl_slist_free_all(static_cast<struct curl_slist*>(headers_));
        headers_ = nullptr;
        curl_easy_setopt(curl_, CURLOPT_HTTPHEADER, nullptr);
    }

    curl_easy_setopt(curl_, CURLOPT_URL, url.c_str());

    if (method == "POST") {
        // Disable Expect: 100-continue so scripted/test HTTP servers are not
        // surprised; small bodies never need it.
        auto* list = static_cast<struct curl_slist*>(headers_);
        list = curl_slist_append(list, "Expect:");
        if (!content_type.empty()) {
            list = curl_slist_append(list, ("Content-Type: " + content_type).c_str());
        }
        headers_ = list;
        curl_easy_setopt(curl_, CURLOPT_HTTPHEADER, headers_);
        curl_easy_setopt(curl_, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
        curl_easy_setopt(curl_, CURLOPT_COPYPOSTFIELDS, body.c_str());
    } else {
        curl_easy_setopt(curl_, CURLOPT_HTTPGET, 1L);
    }

    WriteContext ctx{&result.body, max_response_bytes_, false};
    curl_easy_setopt(curl_, CURLOPT_WRITEDATA, &ctx);

    const CURLcode rc = curl_easy_perform(curl_);

    if (ctx.overflow) {
        result.category = ErrorCategory::http_error;
        result.error_message =
            "response exceeded maximum size of " + std::to_string(max_response_bytes_) + " bytes";
        return result;
    }

    long code = 0;
    curl_easy_getinfo(curl_, CURLINFO_RESPONSE_CODE, &code);
    result.http_status = (code > 0) ? static_cast<int>(code) : 0;

    if (rc != CURLE_OK) {
        result.category = categorize(rc);
        result.error_message = describe(result.category);
    } else {
        result.category = ErrorCategory::none;
    }
    return result;
}

HttpResponse HttpClient::request(const std::string& method, const std::string& url,
                                 const std::string& body, const std::string& content_type) {
    const int attempts = 1 + retry_count_;
    HttpResponse last;
    for (int i = 0; i < attempts; ++i) {
        last = perform_once(method, url, body, content_type);
        if (last.category == ErrorCategory::none || !retryable(last.category)) {
            return last;
        }
        // Transient transport failure: allow the next attempt.
    }
    return last;
}

}  // namespace xui
