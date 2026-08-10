#pragma once

#include "xui_reporter/config.hpp"
#include "xui_reporter/http_client.hpp"
#include "xui_reporter/logger.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace xui {

// Delivery certainty / retry safety of a failed sendMessage call. Telegram has
// no idempotency key, so the caller may only auto-retry a failed part when it
// is certain the remote did NOT accept the message. Anything that leaves
// acceptance unknown must stay blocked until an operator inspects the chat.
enum class DeliveryCertainty {
    // The message was certainly NOT accepted: a deterministic business
    // rejection (HTTP 200 with ok=false), a local pre-request validation
    // error, or a terminal HTTP 4xx (non-429) response. Safe to retry later.
    definite = 0,
    // Remote acceptance is unknown: a transport failure (dns/connect/timeout/
    // TLS) after the request left, HTTP 429/5xx retry exhaustion, a malformed
    // or untrusted response, or an exception. The delivery MUST NOT be
    // auto-sent again; it needs operator inspection.
    ambiguous = 1,
};

// Outcome of one sendMessage call.
struct SendResult {
    bool success = false;
    ErrorCategory category = ErrorCategory::unknown_error;
    std::string error_message;                 // short, sanitized
    std::optional<std::int64_t> message_id;    // set when Telegram returned ok=true
    std::optional<std::string> description;    // Telegram "description" when ok=false
    int http_status = 0;
    int attempts = 0;
    // Classifies a failed send for the caller's retry decision. Defaults to
    // the SAFE value (ambiguous) so a sender that forgets to classify can never
    // cause an unsafe auto-retry; the real TelegramClient always sets it.
    DeliveryCertainty certainty = DeliveryCertainty::ambiguous;
};

// Sends Telegram sendMessage requests through HttpClient (libcurl). The bot
// token is never logged and never appears in error messages; the token-bearing
// API URL is constructed per call and redacted before any log line, and the
// token is additionally registered as a logger secret as defense in depth.
//
// Retry policy (all finite, CLAUDE.md 3.2/3.8):
//   - transient transport failures (dns/connect/timeout) are retried inside
//     HttpClient up to its own retry_count and are not retried here;
//   - HTTP 429 and 5xx responses are retried up to retry_count extra times
//     with a short backoff;
//   - a JSON business failure (ok=false) is never retried: it is a
//     deterministic API refusal;
//   - the JSON `ok` flag is authoritative even when the HTTP status is 200,
//     and `result.message_id` is parsed when ok=true so delivery can be made
//     idempotent by the caller (CLAUDE.md 3.7.9/3.7.10).
//
// Every result classifies `certainty` for the caller's retry decision: a
// DEFINITE failure (ok=false, local validation, terminal non-429 4xx) means
// the message was certainly not accepted and may be retried later; an
// AMBIGUOUS failure (transport after request, 429/5xx exhaustion, malformed
// response, missing message_id) means acceptance is unknown and the delivery
// must be blocked until an operator inspects the chat.
class TelegramClient {
public:
    // `base_url` defaults to the Telegram Bot API and may be overridden in
    // tests to point at a local mock server. `retry_backoff_seconds` scales
    // the per-attempt backoff (0 disables sleeping, useful in tests).
    TelegramClient(TelegramConfig config, Logger& logger,
                   std::string base_url = "https://api.telegram.org",
                   int retry_backoff_seconds = 1);

    SendResult send_message(const std::string& text);

private:
    TelegramConfig config_;
    Logger& logger_;
    std::string base_url_;
    int retry_backoff_seconds_;
    HttpClient http_;
};

}  // namespace xui
