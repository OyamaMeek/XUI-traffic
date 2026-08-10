// Telegram sendMessage via HttpClient (CLAUDE.md 3.2/3.7/3.8/8/11): finite
// retries for HTTP 429/5xx, never retrying an ok=false business rejection,
// authoritative `ok` flag that is only trusted with an integer message_id,
// and full token hygiene — the token is registered as a logger secret, the
// token-bearing URL never enters any log line or error message, and any
// Telegram-provided description is sanitized against all registered secrets
// before it can surface in SendResult fields.

#include "xui_reporter/telegram_client.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <utility>

namespace xui {

namespace {

std::string url_encode(const std::string& value) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() + 8);
    for (const unsigned char c : value) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

bool retryable_http_status(int status) {
    return status == 429 || status >= 500;
}

// Telegram's description text is user-facing; keep the copy short.
std::string truncate(const std::string& s, std::size_t max) {
    return s.size() <= max ? s : s.substr(0, max);
}

}  // namespace

TelegramClient::TelegramClient(TelegramConfig config, Logger& logger,
                               std::string base_url, int retry_backoff_seconds)
    : config_(std::move(config)),
      logger_(logger),
      base_url_(std::move(base_url)),
      retry_backoff_seconds_(std::max(0, retry_backoff_seconds)),
      http_(config_.connect_timeout_seconds, config_.request_timeout_seconds,
            /*verify_tls=*/true, /*retry_count=*/2) {
    // Defense in depth: the token is registered so any future log line that
    // accidentally carries it is redacted by the logger itself.
    if (config_.bot_token.size() >= 4) {
        logger_.add_secret(config_.bot_token);
    }
}

SendResult TelegramClient::send_message(const std::string& text) {
    SendResult res;

    if (config_.bot_token.empty() || config_.chat_id.empty()) {
        res.category = ErrorCategory::config_error;
        res.error_message = "telegram configuration missing bot token or chat id";
        // Local validation before any request: nothing could have been sent.
        res.certainty = DeliveryCertainty::definite;
        logger_.error("telegram", "event=send_config_error");
        return res;
    }

    // The URL embeds the token; it is deliberately never logged or surfaced in
    // an error message.
    const std::string url = base_url_ + "/bot" + config_.bot_token + "/sendMessage";
    std::string body = "chat_id=" + url_encode(config_.chat_id) +
                       "&text=" + url_encode(text);
    if (!config_.parse_mode.empty() && config_.parse_mode != "None") {
        body += "&parse_mode=" + url_encode(config_.parse_mode);
    }

    const int attempts = 1 + std::max(0, config_.retry_count);
    logger_.info("telegram", "event=send_started");

    for (int attempt = 1; attempt <= attempts; ++attempt) {
        const HttpResponse resp = http_.request("POST", url, body,
                                                "application/x-www-form-urlencoded");

        // Transport failure (DNS/connect/timeout) — already retried inside
        // HttpClient; not retried here. The request left the process, so the
        // remote may have accepted the message: ambiguous.
        if (resp.category != ErrorCategory::none) {
            res.success = false;
            res.category = resp.category;
            res.error_message = resp.error_message;
            res.http_status = resp.http_status;
            res.attempts = attempt;
            res.certainty = DeliveryCertainty::ambiguous;
            logger_.error("telegram", "event=send_failed category=" +
                                          std::string(error_category_name(res.category)));
            return res;
        }

        res.http_status = resp.http_status;

        // HTTP 429 / 5xx are transient: retry up to retry_count extra times.
        if (retryable_http_status(resp.http_status)) {
            if (attempt < attempts) {
                logger_.warn("telegram",
                             "event=send_retrying http_status=" +
                                 std::to_string(resp.http_status) +
                                 " attempt=" + std::to_string(attempt) + "/" +
                                 std::to_string(attempts));
                if (retry_backoff_seconds_ > 0) {
                    std::this_thread::sleep_for(std::chrono::seconds(
                        static_cast<long long>(retry_backoff_seconds_) * attempt));
                }
                continue;
            }
            res.success = false;
            res.category = ErrorCategory::http_error;
            res.error_message = "telegram http status " + std::to_string(resp.http_status);
            res.attempts = attempts;
            // 429/5xx exhaustion: the request was retried and still failed;
            // acceptance is unknown -> ambiguous.
            res.certainty = DeliveryCertainty::ambiguous;
            logger_.error("telegram", "event=send_failed category=http_error http_status=" +
                                          std::to_string(resp.http_status));
            return res;
        }

        // Only terminal non-429 HTTP 4xx responses are definitive rejections.
        // HttpClient intentionally does not follow redirects, and 1xx/3xx,
        // status 0, and every other non-2xx result cannot prove whether a
        // message was accepted by a proxy or Telegram; keep them ambiguous so
        // the orchestrator preserves the 'sending' state instead of re-sending.
        if (resp.http_status < 200 || resp.http_status >= 300) {
            res.success = false;
            res.category = ErrorCategory::http_error;
            res.error_message = "telegram http status " + std::to_string(resp.http_status);
            res.attempts = attempt;
            res.certainty = resp.http_status >= 400 && resp.http_status < 500 &&
                                    resp.http_status != 429
                                ? DeliveryCertainty::definite
                                : DeliveryCertainty::ambiguous;
            logger_.error("telegram", "event=send_failed category=http_error http_status=" +
                                          std::to_string(resp.http_status));
            return res;
        }

        // HTTP 2xx: the JSON `ok` flag is authoritative, but ONLY when the
        // response is a trusted structure: a JSON object whose `ok` field is a
        // boolean. Anything else — a non-object root, a missing / non-boolean /
        // null `ok`, or an unparseable body — is untrusted and acceptance is
        // unknown: telegram_error + ambiguous (the caller must not auto-send).
        // Only an explicit boolean ok=false is a DEFINITE rejection.
        try {
            const nlohmann::json doc = nlohmann::json::parse(resp.body);

            if (!doc.is_object()) {
                res.success = false;
                res.category = ErrorCategory::telegram_error;
                res.error_message = "telegram returned a non-object response";
                res.attempts = attempt;
                res.certainty = DeliveryCertainty::ambiguous;
                logger_.error("telegram", "event=send_rejected category=telegram_error "
                                          "reason=non_object_root");
                return res;
            }
            if (!doc.contains("ok") || !doc.at("ok").is_boolean()) {
                res.success = false;
                res.category = ErrorCategory::telegram_error;
                res.error_message = "telegram response has no boolean ok flag";
                res.attempts = attempt;
                res.certainty = DeliveryCertainty::ambiguous;
                logger_.error("telegram", "event=send_rejected category=telegram_error "
                                          "reason=missing_or_nonboolean_ok");
                return res;
            }
            if (doc.at("ok").get<bool>()) {
                // ok=true: delivery is only confirmable with an integer
                // result.message_id; a missing or wrong-typed id means we
                // cannot confirm delivery, and the message may already be in
                // the chat -> ambiguous.
                const bool has_id = doc.contains("result") && doc.at("result").is_object() &&
                                    doc.at("result").contains("message_id") &&
                                    doc.at("result").at("message_id").is_number_integer();
                if (!has_id) {
                    res.success = false;
                    res.category = ErrorCategory::telegram_error;
                    res.error_message = "telegram ok=true but no integer message_id";
                    res.attempts = attempt;
                    res.certainty = DeliveryCertainty::ambiguous;
                    logger_.error("telegram", "event=send_rejected category=telegram_error "
                                              "reason=missing_message_id");
                    return res;
                }
                res.success = true;
                res.category = ErrorCategory::none;
                res.message_id = doc.at("result").at("message_id").get<std::int64_t>();
                res.attempts = attempt;
                // Delivered with a confirmed id: the outcome is certain.
                res.certainty = DeliveryCertainty::definite;
                logger_.info("telegram", "event=send_succeeded message_id=" +
                                             std::to_string(*res.message_id));
                return res;
            }

            // ok=false: deterministic business rejection, never retried even on
            // HTTP 200, and a DEFINITE refusal (safe to retry later). The
            // description comes from the server and is untrusted: it is
            // sanitized against every registered secret (including the bot
            // token) before it can reach SendResult fields, so a proxy echoing
            // credentials never leaks them.
            res.success = false;
            res.category = ErrorCategory::telegram_error;
            res.certainty = DeliveryCertainty::definite;
            if (doc.contains("description") && doc.at("description").is_string()) {
                const std::string clean = logger_.sanitize(
                    doc.at("description").get<std::string>());
                res.description = clean;
                res.error_message = truncate(clean, 200);
            }
            res.attempts = attempt;
            logger_.error("telegram", "event=send_rejected category=telegram_error");
            return res;
        } catch (const nlohmann::json::exception&) {
            // Non-JSON body or wrong-typed fields on a 2xx response: the
            // response is untrusted and acceptance is unknown -> ambiguous.
            res.success = false;
            res.category = ErrorCategory::telegram_error;
            res.error_message = "telegram returned an unparseable response";
            res.attempts = attempt;
            res.certainty = DeliveryCertainty::ambiguous;
            logger_.error("telegram", "event=send_failed category=telegram_error");
            return res;
        }
    }

    return res;  // unreachable
}

}  // namespace xui
