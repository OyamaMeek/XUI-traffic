// TelegramClient sendMessage tests against the local scripted mock server:
// business success and message_id parsing, business rejection (ok=false on
// HTTP 200, never retried), finite retries on HTTP 429/5xx, non-JSON
// responses, transport failures, correct form-encoded request bodies, and the
// guarantee that the bot token and its URL never appear in logs or errors.

#include "test_harness.hpp"
#include "mock_http_server.hpp"
#include "xui_reporter/telegram_client.hpp"

#include <sstream>
#include <string>
#include <vector>

namespace {

struct Logs {
    std::ostringstream out;
    std::ostringstream err;
    xui::Logger logger;
    Logs() : logger(xui::LogLevel::trace, &out, &err) {}
    std::string all() const { return out.str() + err.str(); }
};

xui::TelegramConfig make_tg(int retry_count = 0) {
    xui::TelegramConfig c;
    c.bot_token = "TESTTOKEN123456";  // >= 4 chars so the logger registers it
    c.chat_id = "-1001234567890";
    c.parse_mode = "HTML";
    c.message_max_chars = 3800;
    c.connect_timeout_seconds = 2;
    c.request_timeout_seconds = 5;
    c.retry_count = retry_count;
    return c;
}

mock::PlannedResponse ok_response(std::int64_t message_id = 123) {
    mock::PlannedResponse r;
    r.status = 200;
    r.body = "{\"ok\":true,\"result\":{\"message_id\":" + std::to_string(message_id) + "}}";
    return r;
}

mock::PlannedResponse rejection(const std::string& description) {
    mock::PlannedResponse r;
    r.status = 200;
    r.body = "{\"ok\":false,\"description\":\"" + description + "\"}";
    return r;
}

mock::PlannedResponse http_response(int status, const std::string& body = "{}") {
    mock::PlannedResponse r;
    r.status = status;
    r.body = body;
    return r;
}

}  // namespace

TEST_CASE(telegram_success_parses_message_id) {
    mock::MockHttpServer srv({ok_response(987)});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    xui::TelegramClient client(make_tg(), logs.logger,
                               "http://127.0.0.1:" + std::to_string(srv.port()), 0);
    const xui::SendResult res = client.send_message("hello <b>world</b>");

    CHECK(res.success);
    CHECK(res.category == xui::ErrorCategory::none);
    CHECK(res.message_id.has_value());
    CHECK(*res.message_id == 987);
    CHECK(res.attempts == 1);
    // Delivery confirmed: the outcome is certain (not an ambiguity).
    CHECK(res.certainty == xui::DeliveryCertainty::definite);

    const auto reqs = srv.requests();
    CHECK(reqs.size() == 1);
    CHECK(reqs[0].method == "POST");
    CHECK(reqs[0].target.find("/botTESTTOKEN123456/sendMessage") != std::string::npos);
    CHECK(reqs[0].content_type.find("application/x-www-form-urlencoded") != std::string::npos);
    CHECK(reqs[0].body.find("chat_id=-1001234567890") != std::string::npos);
    CHECK(reqs[0].body.find("text=hello%20%3Cb%3Eworld%3C%2Fb%3E") != std::string::npos);
    CHECK(reqs[0].body.find("parse_mode=HTML") != std::string::npos);

    // The token and the token-bearing URL must never surface in logs.
    CHECK(logs.all().find("TESTTOKEN123456") == std::string::npos);
    CHECK(logs.all().find("botTESTTOKEN123456") == std::string::npos);
    srv.stop();
}

TEST_CASE(telegram_business_failure_is_not_retried) {
    mock::MockHttpServer srv({rejection("Bad Request: can't parse entities")});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    xui::TelegramClient client(make_tg(/*retry_count=*/3), logs.logger,
                               "http://127.0.0.1:" + std::to_string(srv.port()), 0);
    const xui::SendResult res = client.send_message("text");

    CHECK(!res.success);
    CHECK(res.category == xui::ErrorCategory::telegram_error);
    CHECK(res.description.has_value());
    CHECK(res.description->find("can't parse entities") != std::string::npos);
    CHECK(res.http_status == 200);
    // Business rejection is deterministic: exactly one request.
    CHECK(srv.requests().size() == 1);
    // ok=false on HTTP 200 is a DEFINITE rejection: safe to retry later.
    CHECK(res.certainty == xui::DeliveryCertainty::definite);
    CHECK(logs.all().find("TESTTOKEN123456") == std::string::npos);
    srv.stop();
}

TEST_CASE(telegram_http500_retries_then_recovers) {
    mock::MockHttpServer srv({http_response(500), ok_response(55)});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    xui::TelegramClient client(make_tg(/*retry_count=*/1), logs.logger,
                               "http://127.0.0.1:" + std::to_string(srv.port()), 0);
    const xui::SendResult res = client.send_message("text");

    CHECK(res.success);
    CHECK(res.attempts == 2);
    CHECK(*res.message_id == 55);
    CHECK(srv.requests().size() == 2);
    srv.stop();
}

TEST_CASE(telegram_http500_exhausts_retries) {
    mock::MockHttpServer srv({http_response(500), http_response(500), http_response(500)});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    xui::TelegramClient client(make_tg(/*retry_count=*/2), logs.logger,
                               "http://127.0.0.1:" + std::to_string(srv.port()), 0);
    const xui::SendResult res = client.send_message("text");

    CHECK(!res.success);
    CHECK(res.category == xui::ErrorCategory::http_error);
    CHECK(res.attempts == 3);
    CHECK(res.http_status == 500);
    CHECK(srv.requests().size() == 3);
    // 5xx exhaustion: acceptance is unknown -> ambiguous (must not auto-send).
    CHECK(res.certainty == xui::DeliveryCertainty::ambiguous);
    srv.stop();
}

TEST_CASE(telegram_http429_exhaust_is_ambiguous) {
    mock::MockHttpServer srv({http_response(429), http_response(429), http_response(429)});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    xui::TelegramClient client(make_tg(/*retry_count=*/2), logs.logger,
                               "http://127.0.0.1:" + std::to_string(srv.port()), 0);
    const xui::SendResult res = client.send_message("text");

    CHECK(!res.success);
    CHECK(res.http_status == 429);
    CHECK(res.certainty == xui::DeliveryCertainty::ambiguous);
    CHECK(srv.requests().size() == 3);
    srv.stop();
}

TEST_CASE(telegram_http429_retries) {
    mock::MockHttpServer srv({http_response(429), ok_response(7)});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    xui::TelegramClient client(make_tg(/*retry_count=*/1), logs.logger,
                               "http://127.0.0.1:" + std::to_string(srv.port()), 0);
    const xui::SendResult res = client.send_message("text");

    CHECK(res.success);
    CHECK(res.attempts == 2);
    CHECK(srv.requests().size() == 2);
    srv.stop();
}

TEST_CASE(telegram_bad_request_http400_is_not_retried) {
    mock::MockHttpServer srv({http_response(400, "{\"ok\":false}")});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    xui::TelegramClient client(make_tg(/*retry_count=*/3), logs.logger,
                               "http://127.0.0.1:" + std::to_string(srv.port()), 0);
    const xui::SendResult res = client.send_message("text");

    CHECK(!res.success);
    CHECK(res.category == xui::ErrorCategory::http_error);
    CHECK(res.http_status == 400);
    CHECK(srv.requests().size() == 1);  // 400 is not retryable
    // A terminal HTTP 4xx is a DEFINITE rejection (the server responded
    // deterministically; the message was not accepted).
    CHECK(res.certainty == xui::DeliveryCertainty::definite);
    srv.stop();
}

// Catches the unsafe branch that treats every non-2xx response as a definite
// refusal. HttpClient does not follow redirects, so a 302 leaves acceptance
// unknown and must block automatic re-delivery.
TEST_CASE(telegram_http302_is_ambiguous) {
    mock::MockHttpServer srv({http_response(302, "redirect")});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    xui::TelegramClient client(make_tg(/*retry_count=*/3), logs.logger,
                               "http://127.0.0.1:" + std::to_string(srv.port()), 0);
    const xui::SendResult res = client.send_message("text");

    CHECK(!res.success);
    CHECK(res.category == xui::ErrorCategory::http_error);
    CHECK(res.http_status == 302);
    CHECK(res.attempts == 1);
    CHECK(srv.requests().size() == 1);  // redirects are not retried or followed
    CHECK(res.certainty == xui::DeliveryCertainty::ambiguous);
    srv.stop();
}

TEST_CASE(telegram_non_json_http200_is_an_error) {
    mock::MockHttpServer srv({http_response(200, "<html>not json</html>")});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    xui::TelegramClient client(make_tg(), logs.logger,
                               "http://127.0.0.1:" + std::to_string(srv.port()), 0);
    const xui::SendResult res = client.send_message("text");

    CHECK(!res.success);
    CHECK(res.category == xui::ErrorCategory::telegram_error);
    // A 2xx that is not valid trusted JSON is UNTRUSTED: acceptance is unknown.
    CHECK(res.certainty == xui::DeliveryCertainty::ambiguous);
    srv.stop();
}

TEST_CASE(telegram_missing_ok_field_is_ambiguous) {
    mock::PlannedResponse r;
    r.status = 200;
    r.body = "{\"result\":{\"message_id\":1}}";  // no ok field at all
    mock::MockHttpServer srv({r});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    xui::TelegramClient client(make_tg(), logs.logger,
                               "http://127.0.0.1:" + std::to_string(srv.port()), 0);
    const xui::SendResult res = client.send_message("text");

    // Without a boolean ok flag the response is untrusted: acceptance unknown.
    CHECK(!res.success);
    CHECK(res.category == xui::ErrorCategory::telegram_error);
    CHECK(res.certainty == xui::DeliveryCertainty::ambiguous);
    srv.stop();
}

TEST_CASE(telegram_string_ok_is_ambiguous) {
    mock::PlannedResponse r;
    r.status = 200;
    r.body = "{\"ok\":\"false\"}";  // ok is a string, not a boolean
    mock::MockHttpServer srv({r});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    xui::TelegramClient client(make_tg(), logs.logger,
                               "http://127.0.0.1:" + std::to_string(srv.port()), 0);
    const xui::SendResult res = client.send_message("text");

    CHECK(!res.success);
    CHECK(res.category == xui::ErrorCategory::telegram_error);
    CHECK(res.certainty == xui::DeliveryCertainty::ambiguous);
    srv.stop();
}

TEST_CASE(telegram_null_ok_is_ambiguous) {
    mock::PlannedResponse r;
    r.status = 200;
    r.body = "{\"ok\":null}";  // ok is null, not a boolean
    mock::MockHttpServer srv({r});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    xui::TelegramClient client(make_tg(), logs.logger,
                               "http://127.0.0.1:" + std::to_string(srv.port()), 0);
    const xui::SendResult res = client.send_message("text");

    CHECK(!res.success);
    CHECK(res.category == xui::ErrorCategory::telegram_error);
    CHECK(res.certainty == xui::DeliveryCertainty::ambiguous);
    srv.stop();
}

TEST_CASE(telegram_non_object_root_is_ambiguous) {
    mock::PlannedResponse r;
    r.status = 200;
    r.body = "[1,2,3]";  // valid JSON, but the root is not an object
    mock::MockHttpServer srv({r});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    xui::TelegramClient client(make_tg(), logs.logger,
                               "http://127.0.0.1:" + std::to_string(srv.port()), 0);
    const xui::SendResult res = client.send_message("text");

    CHECK(!res.success);
    CHECK(res.category == xui::ErrorCategory::telegram_error);
    CHECK(res.certainty == xui::DeliveryCertainty::ambiguous);
    srv.stop();
}

TEST_CASE(telegram_transport_failure_is_categorized) {
    Logs logs;
    xui::TelegramClient client(make_tg(), logs.logger,
                               "http://127.0.0.1:" + std::to_string(mock::closed_port()), 0);
    const xui::SendResult res = client.send_message("text");

    CHECK(!res.success);
    CHECK(res.category == xui::ErrorCategory::connect_error);
    // Transport failure AFTER the request left: the remote may have accepted it.
    CHECK(res.certainty == xui::DeliveryCertainty::ambiguous);
    CHECK(res.error_message.find("token") == std::string::npos);
    CHECK(res.error_message.find("TESTTOKEN123456") == std::string::npos);
    CHECK(logs.all().find("TESTTOKEN123456") == std::string::npos);
    CHECK(logs.all().find("botTESTTOKEN123456") == std::string::npos);
}

TEST_CASE(telegram_config_missing_token_is_definite) {
    Logs logs;
    xui::TelegramConfig cfg = make_tg();
    cfg.bot_token = "";
    xui::TelegramClient client(cfg, logs.logger,
                               "http://127.0.0.1:" + std::to_string(mock::closed_port()), 0);
    const xui::SendResult res = client.send_message("text");

    CHECK(!res.success);
    CHECK(res.category == xui::ErrorCategory::config_error);
    // Local validation before any request: nothing was (or could be) sent.
    CHECK(res.certainty == xui::DeliveryCertainty::definite);
}

TEST_CASE(telegram_parse_mode_omitted_when_none) {
    mock::MockHttpServer srv({ok_response(1)});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    xui::TelegramConfig cfg = make_tg();
    cfg.parse_mode = "None";
    xui::TelegramClient client(cfg, logs.logger,
                               "http://127.0.0.1:" + std::to_string(srv.port()), 0);
    const xui::SendResult res = client.send_message("text");

    CHECK(res.success);
    CHECK(srv.requests().size() == 1);
    CHECK(srv.requests()[0].body.find("parse_mode") == std::string::npos);
    srv.stop();
}

TEST_CASE(telegram_ok_true_without_message_id_is_error) {
    mock::PlannedResponse r;
    r.status = 200;
    r.body = "{\"ok\":true,\"result\":{}}";
    mock::MockHttpServer srv({r});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    xui::TelegramClient client(make_tg(), logs.logger,
                               "http://127.0.0.1:" + std::to_string(srv.port()), 0);
    const xui::SendResult res = client.send_message("text");

    // ok=true without a message_id means delivery cannot be confirmed; this is
    // a business rejection, not a success — and acceptance is UNKNOWN.
    CHECK(!res.success);
    CHECK(res.category == xui::ErrorCategory::telegram_error);
    CHECK(!res.message_id.has_value());
    CHECK(res.certainty == xui::DeliveryCertainty::ambiguous);
    srv.stop();
}

TEST_CASE(telegram_ok_true_with_noninteger_message_id_is_error) {
    mock::PlannedResponse r;
    r.status = 200;
    r.body = "{\"ok\":true,\"result\":{\"message_id\":\"987\"}}";
    mock::MockHttpServer srv({r});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    xui::TelegramClient client(make_tg(), logs.logger,
                               "http://127.0.0.1:" + std::to_string(srv.port()), 0);
    const xui::SendResult res = client.send_message("text");

    CHECK(!res.success);
    CHECK(res.category == xui::ErrorCategory::telegram_error);
    CHECK(!res.message_id.has_value());
    CHECK(res.certainty == xui::DeliveryCertainty::ambiguous);
    srv.stop();
}

TEST_CASE(telegram_ok_true_without_result_object_is_error) {
    mock::PlannedResponse r;
    r.status = 200;
    r.body = "{\"ok\":true}";
    mock::MockHttpServer srv({r});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    xui::TelegramClient client(make_tg(), logs.logger,
                               "http://127.0.0.1:" + std::to_string(srv.port()), 0);
    const xui::SendResult res = client.send_message("text");

    CHECK(!res.success);
    CHECK(res.category == xui::ErrorCategory::telegram_error);
    CHECK(res.certainty == xui::DeliveryCertainty::ambiguous);
    srv.stop();
}

TEST_CASE(telegram_description_echoed_sentinels_are_sanitized) {
    // A hostile/proxy Telegram endpoint echoes the bot token, the panel
    // password, and a cookie back in its error description. None of them may
    // survive into SendResult or the logs. The password and cookie are
    // registered on the shared logger by the caller (as the 3X-UI client
    // would do in production); the bot token is registered by TelegramClient.
    const std::string password = "SUPERSECRETPASSWORD";
    const std::string cookie = "session=COOKIEVALUE123";
    mock::PlannedResponse r;
    r.status = 200;
    r.body = "{\"ok\":false,\"description\":\"proxy leak token=TESTTOKEN123456 "
             "url=https://api.telegram.org/botTESTTOKEN123456/sendMessage "
             "password=" + password + " cookie=" + cookie + "\"}";
    mock::MockHttpServer srv({r});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    logs.logger.add_secret(password);
    logs.logger.add_secret(cookie);
    xui::TelegramClient client(make_tg(), logs.logger,
                               "http://127.0.0.1:" + std::to_string(srv.port()), 0);
    const xui::SendResult res = client.send_message("text");

    CHECK(!res.success);
    CHECK(res.category == xui::ErrorCategory::telegram_error);
    if (res.description.has_value()) {
        CHECK(res.description->find("TESTTOKEN123456") == std::string::npos);
        CHECK(res.description->find(password) == std::string::npos);
        CHECK(res.description->find(cookie) == std::string::npos);
    }
    CHECK(res.error_message.find("TESTTOKEN123456") == std::string::npos);
    CHECK(res.error_message.find(password) == std::string::npos);
    CHECK(res.error_message.find(cookie) == std::string::npos);
    const std::string all = logs.all();
    CHECK(all.find("TESTTOKEN123456") == std::string::npos);
    CHECK(all.find("botTESTTOKEN123456") == std::string::npos);
    CHECK(all.find(password) == std::string::npos);
    CHECK(all.find(cookie) == std::string::npos);
    CHECK(res.certainty == xui::DeliveryCertainty::definite);  // ok=false rejection
    srv.stop();
}

TEST_MAIN()
