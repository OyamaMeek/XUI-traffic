// HTTP client and 3X-UI collection tests. These exercise libcurl end-to-end
// against a local scripted mock server (no external network): cookie-engine
// reuse and isolation, TLS controls, timeouts and finite retries, response
// size cap, HTTP/business status checks, login, exactly one unauthorized
// relogin, normalized collection, and log redaction.

#include "test_harness.hpp"
#include "mock_http_server.hpp"
#include "xui_reporter/http_client.hpp"
#include "xui_reporter/three_xui_client.hpp"

#include <atomic>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

xui::ServerConfig make_cfg(int port, bool verify_tls = true,
                           const std::string& password = "S3CRET-PASS-XYZ") {
    xui::ServerConfig c;
    c.id = "vps-test";
    c.name = "测试-VPS";
    c.base_url = "http://127.0.0.1:" + std::to_string(port);
    c.username = "reporter";
    c.password = password;
    c.verify_tls = verify_tls;
    c.connect_timeout_seconds = 2;
    c.request_timeout_seconds = 5;
    return c;
}

struct Logs {
    std::ostringstream out;
    std::ostringstream err;
    xui::Logger logger;
    Logs() : logger(xui::LogLevel::trace, &out, &err) {}
    std::string all() const { return out.str() + err.str(); }
};

mock::PlannedResponse login_ok(const std::string& cookie = "") {
    mock::PlannedResponse r;
    r.status = 200;
    r.body = R"({"success":true,"msg":""})";
    if (!cookie.empty()) {
        r.set_cookie = cookie + "; Path=/";
    }
    return r;
}

mock::PlannedResponse login_denied() {
    mock::PlannedResponse r;
    r.status = 200;
    r.body = R"({"success":false,"msg":"bad credentials"})";
    return r;
}

mock::PlannedResponse inbounds_ok() {
    mock::PlannedResponse r;
    r.status = 200;
    r.body = R"({"success":true,"msg":"","obj":[
      {"id":1,"up":100,"down":200,"total":300,"remark":"HK-VLESS","enable":true,"protocol":"vless",
       "settings":{"clients":[{"id":"u1","email":"alice@example","enable":true}]},
       "clientStats":[{"id":"u1","email":"alice@example","up":10,"down":20,"total":30}]}
    ]})";
    return r;
}

// Run a mock server, build a config pointing at it, collect, and stop.
xui::CollectResult collect_against(mock::MockHttpServer& srv, xui::Logger& logger,
                                   bool verify_tls = true,
                                   const xui::ServerConfig* cfg_override = nullptr) {
    xui::ServerConfig cfg = cfg_override ? *cfg_override : make_cfg(srv.port(), verify_tls);
    xui::ThreeXuiClient client;
    return client.collect(cfg, logger);
}

}  // namespace

// --- HttpClient: direct behavior ---

TEST_CASE(http_client_get_returns_body_and_status) {
    mock::PlannedResponse ok;
    ok.body = R"({"hello":"world"})";
    mock::MockHttpServer srv({ok});
    CHECK(srv.start());
    srv.run();

    xui::HttpClient http(2, 5, true);
    auto r = http.request("GET", "http://127.0.0.1:" + std::to_string(srv.port()) + "/x");
    CHECK(r.ok());
    CHECK(r.http_status == 200);
    CHECK(r.body.find("hello") != std::string::npos);

    auto reqs = srv.requests();
    CHECK(reqs.size() == 1);
    CHECK(reqs[0].method == "GET");
    CHECK(reqs[0].target == "/x");
    srv.stop();
}

TEST_CASE(http_client_post_sends_body_and_content_type) {
    mock::PlannedResponse ok;
    ok.body = "{}";
    mock::MockHttpServer srv({ok});
    CHECK(srv.start());
    srv.run();

    xui::HttpClient http(2, 5, true);
    auto r = http.request("POST", "http://127.0.0.1:" + std::to_string(srv.port()) + "/login",
                          "a=1&b=2", "application/x-www-form-urlencoded");
    CHECK(r.ok());

    auto reqs = srv.requests();
    CHECK(reqs.size() == 1);
    CHECK(reqs[0].method == "POST");
    CHECK(reqs[0].target == "/login");
    CHECK(reqs[0].body == "a=1&b=2");
    CHECK(reqs[0].content_type.find("application/x-www-form-urlencoded") != std::string::npos);
    srv.stop();
}

TEST_CASE(http_client_connection_refused_is_connect_error) {
    xui::HttpClient http(2, 5, true);
    const int port = mock::closed_port();
    CHECK(port > 0);
    auto r = http.request("GET", "http://127.0.0.1:" + std::to_string(port) + "/x");
    CHECK(!r.ok());
    CHECK(r.category == xui::ErrorCategory::connect_error);
    CHECK(r.http_status == 0);
    CHECK(!r.error_message.empty());
}

TEST_CASE(http_client_https_to_plain_server_is_tls_error) {
    mock::PlannedResponse plain;   // plaintext HTTP reply to a TLS handshake
    plain.immediate = true;
    plain.status = 200;
    plain.content_type = "text/plain";
    plain.body = "plain";
    mock::MockHttpServer srv({plain});
    CHECK(srv.start());
    srv.run();

    xui::HttpClient http(2, 5, true, 2);   // retries must NOT apply to TLS
    auto r = http.request("GET", "https://127.0.0.1:" + std::to_string(srv.port()) + "/x");
    CHECK(r.category == xui::ErrorCategory::tls_error);
    srv.stop();
}

TEST_CASE(http_client_retries_transient_timeout) {
    mock::PlannedResponse slow;
    slow.status = 200;
    slow.body = "{}";
    slow.delay_ms = 3000;   // longer than the client request timeout
    mock::PlannedResponse fast;
    fast.status = 200;
    fast.body = "{}";
    mock::MockHttpServer srv({slow, fast});
    CHECK(srv.start());
    srv.run();

    xui::HttpClient http(2, 1, true, 1);   // 1s request timeout, 1 retry
    auto r = http.request("GET", "http://127.0.0.1:" + std::to_string(srv.port()) + "/x");
    CHECK(r.ok());
    CHECK(srv.requests().size() == 2);     // timed out once, retried once
    srv.stop();
}

TEST_CASE(http_client_enforces_response_cap) {
    mock::PlannedResponse big;
    big.body.assign(5000, 'a');
    mock::MockHttpServer srv({big});
    CHECK(srv.start());
    srv.run();

    xui::HttpClient http(2, 5, true, 0, 1000);   // cap at 1000 bytes
    auto r = http.request("GET", "http://127.0.0.1:" + std::to_string(srv.port()) + "/x");
    CHECK(!r.ok());
    CHECK(r.category == xui::ErrorCategory::http_error);   // intentional cap, useful category
    CHECK(r.error_message.find("maximum size") != std::string::npos);
    CHECK(srv.requests().size() == 1);
    srv.stop();
}

// A response larger than the cap must be rejected even when it arrives in
// many small chunks, and must never be classified as something ambiguous.
TEST_CASE(http_client_tiny_cap_rejects_oversized_response) {
    mock::PlannedResponse big;
    big.body.assign(20000, 'b');
    mock::MockHttpServer srv({big});
    CHECK(srv.start());
    srv.run();

    xui::HttpClient http(2, 5, true, 0, 256);    // very small cap
    auto r = http.request("GET", "http://127.0.0.1:" + std::to_string(srv.port()) + "/x");
    CHECK(!r.ok());
    CHECK(r.category == xui::ErrorCategory::http_error);
    CHECK(srv.requests().size() == 1);
    srv.stop();
}

TEST_CASE(http_client_cookie_engine_reuse_within_instance) {
    mock::PlannedResponse set;
    set.status = 200;
    set.body = "{}";
    set.set_cookie = "session=abc; Path=/";
    mock::PlannedResponse next;
    next.status = 200;
    next.body = "{}";
    mock::MockHttpServer srv({set, next});
    CHECK(srv.start());
    srv.run();

    xui::HttpClient http(2, 5, true);
    auto r1 = http.request("GET", "http://127.0.0.1:" + std::to_string(srv.port()) + "/a");
    auto r2 = http.request("GET", "http://127.0.0.1:" + std::to_string(srv.port()) + "/b");
    CHECK(r1.ok());
    CHECK(r2.ok());

    auto reqs = srv.requests();
    CHECK(reqs.size() == 2);
    CHECK(reqs[0].cookie_header.empty());
    CHECK(reqs[1].cookie_header.find("session=abc") != std::string::npos);
    srv.stop();
}

// --- ThreeXuiClient: happy path, cookies, paths, and logs ---

TEST_CASE(collect_success_flow_uses_login_cookie_and_parses) {
    mock::MockHttpServer srv({login_ok("session=old_session"), inbounds_ok()});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    auto r = collect_against(srv, logs.logger);

    CHECK(r.success);
    CHECK(r.category == xui::ErrorCategory::none);
    CHECK(r.traffic.server_id == "vps-test");
    CHECK(r.traffic.server_name == "测试-VPS");
    CHECK(r.traffic.inbounds.size() == 1);
    CHECK(r.traffic.inbounds[0].inbound_id == 1);
    CHECK(r.traffic.inbounds[0].traffic.up == 100);
    CHECK(r.traffic.inbounds[0].clients.size() == 1);
    CHECK(r.traffic.inbounds[0].clients[0].email == "alice@example");
    CHECK(r.traffic.inbounds[0].clients[0].traffic.down == 20);

    auto reqs = srv.requests();
    CHECK(reqs.size() == 2);
    CHECK(reqs[0].method == "POST");
    CHECK(reqs[0].target == "/login");
    CHECK(reqs[0].body == "username=reporter&password=S3CRET-PASS-XYZ");
    CHECK(reqs[1].method == "GET");
    CHECK(reqs[1].target == "/panel/api/inbounds/list");
    CHECK(reqs[0].cookie_header.empty());
    CHECK(reqs[1].cookie_header.find("session=old_session") != std::string::npos);

    const std::string all = logs.all();
    CHECK(all.find("event=login_started") != std::string::npos);
    CHECK(all.find("event=collection_succeeded") != std::string::npos);
    CHECK(all.find("S3CRET-PASS-XYZ") == std::string::npos);   // password never logged
    srv.stop();
}

TEST_CASE(collect_uses_custom_base_path) {
    mock::MockHttpServer srv({login_ok(), inbounds_ok()});
    CHECK(srv.start());
    srv.run();

    xui::ServerConfig cfg = make_cfg(srv.port());
    cfg.base_url = "http://127.0.0.1:" + std::to_string(srv.port()) + "/custom/base/";
    Logs logs;
    auto r = collect_against(srv, logs.logger, true, &cfg);

    CHECK(r.success);
    auto reqs = srv.requests();
    CHECK(reqs.size() == 2);
    CHECK(reqs[0].target == "/custom/base/login");
    CHECK(reqs[1].target == "/custom/base/panel/api/inbounds/list");
    srv.stop();
}

TEST_CASE(collect_encodes_special_char_credentials) {
    mock::MockHttpServer srv({login_ok(), inbounds_ok()});
    CHECK(srv.start());
    srv.run();

    xui::ServerConfig cfg = make_cfg(srv.port(), true, "p@ss w/rd");
    Logs logs;
    auto r = collect_against(srv, logs.logger, true, &cfg);
    CHECK(r.success);

    auto reqs = srv.requests();
    CHECK(reqs[0].body == "username=reporter&password=p%40ss%20w%2Frd");
    CHECK(logs.all().find("p@ss") == std::string::npos);
    srv.stop();
}

TEST_CASE(collect_warns_when_tls_verification_disabled) {
    mock::MockHttpServer srv({login_ok(), inbounds_ok()});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    auto r = collect_against(srv, logs.logger, false);
    CHECK(r.success);
    CHECK(logs.err.str().find("event=tls_verification_disabled") != std::string::npos);
    srv.stop();
}

// --- ThreeXuiClient: failures ---

TEST_CASE(collect_login_http_401_fails) {
    mock::PlannedResponse denied;
    denied.status = 401;
    denied.body = "unauthorized";
    mock::MockHttpServer srv({denied});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    auto r = collect_against(srv, logs.logger);

    CHECK(!r.success);
    CHECK(r.category == xui::ErrorCategory::login_failed);
    CHECK(r.http_status == 401);
    CHECK(srv.requests().size() == 1);          // no inbounds attempt
    CHECK(logs.err.str().find("event=login_failed") != std::string::npos);
    srv.stop();
}

TEST_CASE(collect_login_business_failure_is_login_failed) {
    mock::MockHttpServer srv({login_denied()});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    auto r = collect_against(srv, logs.logger);
    CHECK(!r.success);
    CHECK(r.category == xui::ErrorCategory::login_failed);
    CHECK(r.http_status == 200);                 // panel rejected despite HTTP 200
    srv.stop();
}

TEST_CASE(collect_unauthorized_relogins_once_and_succeeds) {
    mock::PlannedResponse login1 = login_ok("session=old");
    mock::PlannedResponse unauthorized;
    unauthorized.status = 401;
    unauthorized.body = "session expired";
    mock::PlannedResponse login2 = login_ok("session=new");
    mock::MockHttpServer srv({login1, unauthorized, login2, inbounds_ok()});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    auto r = collect_against(srv, logs.logger);

    CHECK(r.success);
    auto reqs = srv.requests();
    CHECK(reqs.size() == 4);
    CHECK(reqs[0].target == "/login");
    CHECK(reqs[1].target == "/panel/api/inbounds/list");
    CHECK(reqs[2].target == "/login");
    CHECK(reqs[3].target == "/panel/api/inbounds/list");
    CHECK(reqs[3].cookie_header.find("session=new") != std::string::npos);
    CHECK(logs.all().find("event=relogin_started") != std::string::npos);
    srv.stop();
}

TEST_CASE(collect_unauthorized_twice_fails_after_single_relogin) {
    mock::PlannedResponse login1 = login_ok("session=old");
    mock::PlannedResponse unauthorized1;
    unauthorized1.status = 401;
    unauthorized1.body = "nope";
    mock::PlannedResponse login2 = login_ok("session=new");
    mock::PlannedResponse unauthorized2;
    unauthorized2.status = 401;
    unauthorized2.body = "still nope";
    mock::MockHttpServer srv({login1, unauthorized1, login2, unauthorized2});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    auto r = collect_against(srv, logs.logger);

    CHECK(!r.success);
    CHECK(r.category == xui::ErrorCategory::unauthorized);
    auto reqs = srv.requests();
    CHECK(reqs.size() == 4);                     // exactly one relogin, no third login
    int login_count = 0;
    for (const auto& q : reqs) {
        if (q.target == "/login") {
            ++login_count;
        }
    }
    CHECK(login_count == 2);
    srv.stop();
}

TEST_CASE(collect_unauthorized_403_relogins_once_and_succeeds) {
    mock::PlannedResponse login1 = login_ok("session=old");
    mock::PlannedResponse forbidden;
    forbidden.status = 403;
    forbidden.body = "session expired";
    mock::PlannedResponse login2 = login_ok("session=new");
    mock::MockHttpServer srv({login1, forbidden, login2, inbounds_ok()});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    auto r = collect_against(srv, logs.logger);

    CHECK(r.success);
    auto reqs = srv.requests();
    CHECK(reqs.size() == 4);
    CHECK(reqs[0].target == "/login");
    CHECK(reqs[1].target == "/panel/api/inbounds/list");
    CHECK(reqs[2].target == "/login");
    CHECK(reqs[3].target == "/panel/api/inbounds/list");
    CHECK(reqs[3].cookie_header.find("session=new") != std::string::npos);
    CHECK(logs.all().find("event=relogin_started") != std::string::npos);
    srv.stop();
}

TEST_CASE(collect_403_twice_fails_after_single_relogin) {
    mock::PlannedResponse login1 = login_ok("session=old");
    mock::PlannedResponse forbidden1;
    forbidden1.status = 403;
    forbidden1.body = "nope";
    mock::PlannedResponse login2 = login_ok("session=new");
    mock::PlannedResponse forbidden2;
    forbidden2.status = 403;
    forbidden2.body = "still nope";
    mock::MockHttpServer srv({login1, forbidden1, login2, forbidden2});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    auto r = collect_against(srv, logs.logger);

    CHECK(!r.success);
    CHECK(r.category == xui::ErrorCategory::unauthorized);
    auto reqs = srv.requests();
    CHECK(reqs.size() == 4);                     // exactly one relogin, no third login
    int login_count = 0;
    for (const auto& q : reqs) {
        if (q.target == "/login") {
            ++login_count;
        }
    }
    CHECK(login_count == 2);
    srv.stop();
}

TEST_CASE(collect_inbounds_http_500_is_http_error) {
    mock::PlannedResponse login = login_ok();
    mock::PlannedResponse oops;
    oops.status = 500;
    oops.body = "boom";
    mock::MockHttpServer srv({login, oops});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    auto r = collect_against(srv, logs.logger);
    CHECK(!r.success);
    CHECK(r.category == xui::ErrorCategory::http_error);
    CHECK(r.http_status == 500);
    srv.stop();
}

TEST_CASE(collect_business_failure_is_api_error) {
    mock::PlannedResponse login = login_ok();
    mock::PlannedResponse denied;
    denied.status = 200;
    denied.body = R"({"success":false,"msg":"forbidden"})";
    mock::MockHttpServer srv({login, denied});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    auto r = collect_against(srv, logs.logger);
    CHECK(!r.success);
    CHECK(r.category == xui::ErrorCategory::api_error);
    srv.stop();
}

TEST_CASE(collect_invalid_json_inbounds_is_json_parse_error) {
    mock::PlannedResponse login = login_ok();
    mock::PlannedResponse garbage;
    garbage.status = 200;
    garbage.body = "{ not json";
    mock::MockHttpServer srv({login, garbage});
    CHECK(srv.start());
    srv.run();

    Logs logs;
    auto r = collect_against(srv, logs.logger);
    CHECK(!r.success);
    CHECK(r.category == xui::ErrorCategory::json_parse_error);
    srv.stop();
}

TEST_CASE(collect_connection_refused_is_connect_error) {
    Logs logs;
    const int port = mock::closed_port();
    CHECK(port > 0);
    xui::ServerConfig cfg = make_cfg(port);
    xui::ThreeXuiClient client;
    auto r = client.collect(cfg, logs.logger);
    CHECK(!r.success);
    CHECK(r.category == xui::ErrorCategory::connect_error);
    CHECK(logs.err.str().find("event=collection_failed") != std::string::npos);
}

// Many sequential requests through the per-connection mock handler threads:
// every connection must be recorded exactly once, in plan order, and the
// server must shut down cleanly (owned, joined handler threads).
TEST_CASE(mock_server_many_sequential_requests_stress) {
    std::vector<mock::PlannedResponse> plan;
    for (int i = 0; i < 50; ++i) {
        mock::PlannedResponse r;
        r.status = 200;
        r.body = R"({"n":)" + std::to_string(i) + "}";
        plan.push_back(std::move(r));
    }
    mock::MockHttpServer srv(std::move(plan));
    CHECK(srv.start());
    srv.run();

    xui::HttpClient http(2, 5, true);
    for (int i = 0; i < 50; ++i) {
        auto r = http.request("GET", "http://127.0.0.1:" + std::to_string(srv.port()) + "/n");
        CHECK(r.ok());
        CHECK(r.body.find(std::to_string(i)) != std::string::npos);
    }
    auto reqs = srv.requests();
    CHECK(reqs.size() == 50);
    for (const auto& q : reqs) {
        CHECK(q.target == "/n");
        CHECK(q.method == "GET");
    }
    srv.stop();
}

// Process-wide libcurl init/cleanup must be reference counted and thread
// safe: constructing and destroying clients from several threads while making
// requests, then using a fresh client after the last destruction, must all
// succeed. This exercises the curl_global_init/curl_global_cleanup RAII
// ownership.
TEST_CASE(http_client_global_init_lifetime_and_concurrent_use) {
    // Plan far more responses than connections so concurrent request bursts
    // can never exhaust the plan (an exhausted plan falls back to 404).
    mock::PlannedResponse ok;
    ok.status = 200;
    ok.body = "{}";
    std::vector<mock::PlannedResponse> plan(64, ok);
    mock::MockHttpServer srv(std::move(plan));
    CHECK(srv.start());
    srv.run();

    const int kThreads = 4;
    const int kIters = 8;
    std::vector<std::thread> workers;
    std::atomic<int> failures{0};
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&] {
            for (int i = 0; i < kIters; ++i) {
                xui::HttpClient http(2, 5, true);
                auto r =
                    http.request("GET", "http://127.0.0.1:" + std::to_string(srv.port()) + "/x");
                if (!r.ok()) {
                    failures.fetch_add(1);
                }
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }
    CHECK(failures.load() == 0);

    // The last client above released the process-wide init; a fresh client
    // must still initialize and work.
    xui::HttpClient http(2, 5, true);
    auto r = http.request("GET", "http://127.0.0.1:" + std::to_string(srv.port()) + "/x");
    CHECK(r.ok());
    CHECK(srv.requests().size() == static_cast<std::size_t>(kThreads * kIters + 1));
    srv.stop();
}

TEST_CASE(collect_business_unauthorized_relogins_once_and_succeeds) {
    mock::PlannedResponse expired;
    expired.status = 200;
    expired.body = R"({"success":false,"msg":"session expired"})";
    mock::MockHttpServer srv({login_ok("session=old"), expired, login_ok("session=new"), inbounds_ok()});
    CHECK(srv.start());
    srv.run();
    Logs logs;
    const auto r = collect_against(srv, logs.logger);
    CHECK(r.success);
    CHECK(srv.requests().size() == 4);
    CHECK(logs.all().find("event=relogin_started") != std::string::npos);
    srv.stop();
}

TEST_CASE(collect_repeated_business_unauthorized_stops_after_single_relogin) {
    mock::PlannedResponse expired;
    expired.status = 200;
    expired.body = R"({"success":false,"message":"login required"})";
    mock::MockHttpServer srv({login_ok(), expired, login_ok(), expired});
    CHECK(srv.start());
    srv.run();
    Logs logs;
    const auto r = collect_against(srv, logs.logger);
    CHECK(!r.success);
    CHECK(r.category == xui::ErrorCategory::unauthorized);
    CHECK(srv.requests().size() == 4);
    srv.stop();
}

TEST_CASE(collect_unrelated_business_failure_does_not_relogin) {
    mock::PlannedResponse failure;
    failure.status = 200;
    failure.body = R"({"success":false,"msg":"inbound query unavailable"})";
    mock::MockHttpServer srv({login_ok(), failure});
    CHECK(srv.start());
    srv.run();
    Logs logs;
    const auto r = collect_against(srv, logs.logger);
    CHECK(!r.success);
    CHECK(r.category == xui::ErrorCategory::api_error);
    CHECK(srv.requests().size() == 2);
    CHECK(logs.all().find("event=relogin_started") == std::string::npos);
    srv.stop();
}

TEST_MAIN()
