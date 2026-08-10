// 3X-UI inbounds response normalization tests (CLAUDE.md 9.2). Uses the
// synthetic fixtures under tests/fixtures plus inline variant JSON. Covers
// standard/variant/malformed settings, missing totals, wrong numeric types,
// unknown fields, empty lists, and the settings/clientStats email merge.

#include "test_harness.hpp"
#include "xui_reporter/three_xui_parser.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#ifndef XUI_FIXTURES_DIR
#define XUI_FIXTURES_DIR "tests/fixtures"
#endif

namespace {

std::string read_fixture(const std::string& name) {
    std::ifstream in(std::filesystem::path(XUI_FIXTURES_DIR) / name);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

using Warnings = std::vector<xui::ParseWarning>;

// Convenience: parse `raw` and assert it does not throw.
xui::ServerTraffic parse_ok(const std::string& raw, Warnings* out = nullptr) {
    Warnings w;
    auto st = xui::parse_inbounds_response(raw, "vps-test", "测试-VPS", w);
    if (out) {
        *out = std::move(w);
    }
    return st;
}

bool warnings_mention(const Warnings& w, const std::string& needle) {
    for (const auto& ww : w) {
        if (ww.message.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

}  // namespace

// --- standard modern response fixture ---

TEST_CASE(standard_response_current_fixture) {
    Warnings w;
    auto st = parse_ok(read_fixture("inbounds_current.json"), &w);

    CHECK(st.server_id == "vps-test");
    CHECK(st.server_name == "测试-VPS");
    CHECK(st.inbounds.size() == 1);
    CHECK(w.empty());

    const auto& in = st.inbounds[0];
    CHECK(in.inbound_id == 1);
    CHECK(in.remark == "HK-VLESS");
    CHECK(in.protocol == "vless");
    CHECK(in.enabled == true);
    CHECK(in.traffic.up == 107374182400ULL);
    CHECK(in.traffic.down == 322122547200ULL);
    CHECK(in.traffic.total == 429496729600ULL);

    CHECK(in.clients.size() == 2);
    CHECK(in.clients[0].email == "alice@example");
    CHECK(in.clients[0].enabled == true);
    CHECK(in.clients[0].traffic.up == 6442450944ULL);
    CHECK(in.clients[0].traffic.down == 8589934592ULL);
    CHECK(in.clients[0].traffic.total == 15032385536ULL);

    CHECK(in.clients[1].email == "bob@example");
    CHECK(in.clients[1].enabled == false);
    CHECK(in.clients[1].traffic.up == 1073741824ULL);
    CHECK(in.clients[1].traffic.down == 2147483648ULL);
    CHECK(in.clients[1].traffic.total == 3221225472ULL);
}

// --- variant fixture: string settings, "enabled" alias, missing total,
//     unknown fields, stats-only client appended ---

TEST_CASE(variant_response_fixture) {
    Warnings w;
    auto st = parse_ok(read_fixture("inbounds_variant.json"), &w);

    CHECK(st.inbounds.size() == 1);
    CHECK(w.empty());

    const auto& in = st.inbounds[0];
    CHECK(in.inbound_id == 2);
    CHECK(in.remark == "SG-TROJAN");
    CHECK(in.protocol == "trojan");
    CHECK(in.enabled == true);               // "enabled" alias honored
    CHECK(in.traffic.up == 300);
    CHECK(in.traffic.down == 400);
    CHECK(in.traffic.total == 700);          // missing total computed as up+down

    // settings string parsed; settings order preserved; carol enriched by
    // clientStats; dave (configured, no stats) shown as zero; eve is
    // stats-only and appended.
    CHECK(in.clients.size() == 3);
    CHECK(in.clients[0].email == "carol@example");
    CHECK(in.clients[0].traffic.up == 10);
    CHECK(in.clients[0].traffic.down == 20);
    CHECK(in.clients[0].traffic.total == 30);   // computed from stats up+down
    CHECK(in.clients[1].email == "dave@example");
    CHECK(in.clients[1].enabled == true);
    CHECK(in.clients[1].traffic.up == 0);
    CHECK(in.clients[1].traffic.down == 0);
    CHECK(in.clients[1].traffic.total == 0);
    CHECK(in.clients[2].email == "eve@example");
    CHECK(in.clients[2].enabled == true);
    CHECK(in.clients[2].traffic.up == 5);
    CHECK(in.clients[2].traffic.down == 6);
    CHECK(in.clients[2].traffic.total == 11);
}

// --- malformed settings fixture: broken settings string recovered with a
//     warning, inbound and clientStats still preserved ---

TEST_CASE(malformed_settings_fixture) {
    Warnings w;
    auto st = parse_ok(read_fixture("malformed_settings.json"), &w);

    CHECK(st.inbounds.size() == 2);
    CHECK(warnings_mention(w, "settings"));

    const auto& broken = st.inbounds[0];
    CHECK(broken.inbound_id == 3);
    CHECK(broken.traffic.up == 10);
    CHECK(broken.traffic.down == 20);
    CHECK(broken.traffic.total == 30);
    // settings string was malformed, but clientStats are still merged
    CHECK(broken.clients.size() == 1);
    CHECK(broken.clients[0].email == "fran@example");
    CHECK(broken.clients[0].traffic.up == 7);
    CHECK(broken.clients[0].traffic.down == 8);
    CHECK(broken.clients[0].traffic.total == 15);

    const auto& ok = st.inbounds[1];
    CHECK(ok.inbound_id == 4);
    CHECK(ok.clients.size() == 1);
    CHECK(ok.clients[0].email == "grace@example");
    CHECK(ok.clients[0].traffic.up == 9);
    CHECK(ok.clients[0].traffic.down == 10);
    CHECK(ok.clients[0].traffic.total == 19);
}

// --- empty inbounds list ---

TEST_CASE(empty_inbounds_list_ok) {
    Warnings w;
    auto st = parse_ok(read_fixture("inbounds_empty.json"), &w);
    CHECK(st.inbounds.empty());
    CHECK(w.empty());
    CHECK(st.server_id == "vps-test");
}

// --- configured client with no clientStats shows as zero ---

TEST_CASE(configured_client_without_stats_shown_as_zero) {
    const std::string raw = R"({
      "success": true,
      "obj": [{
        "id": 5, "up": 0, "down": 0, "total": 0, "remark": "EMPTY", "enable": true,
        "settings": { "clients": [ { "id": "u", "email": "zoe@example", "enable": true } ] }
      }]
    })";
    auto st = parse_ok(raw);
    CHECK(st.inbounds.size() == 1);
    CHECK(st.inbounds[0].clients.size() == 1);
    CHECK(st.inbounds[0].clients[0].email == "zoe@example");
    CHECK(st.inbounds[0].clients[0].traffic.up == 0);
    CHECK(st.inbounds[0].clients[0].traffic.down == 0);
    CHECK(st.inbounds[0].clients[0].traffic.total == 0);
}

// --- missing total is computed; present total is respected verbatim ---

TEST_CASE(missing_total_computed_from_up_down) {
    const std::string raw = R"({
      "success": true,
      "obj": [ { "id": 6, "up": 123, "down": 456, "remark": "COMP", "enable": true,
                 "settings": {"clients": []}, "clientStats": [] } ]
    })";
    auto st = parse_ok(raw);
    CHECK(st.inbounds[0].traffic.up == 123);
    CHECK(st.inbounds[0].traffic.down == 456);
    CHECK(st.inbounds[0].traffic.total == 579);
}

TEST_CASE(total_present_is_respected_verbatim) {
    const std::string raw = R"({
      "success": true,
      "obj": [ { "id": 7, "up": 10, "down": 20, "total": 999, "remark": "T",
                 "enable": true, "settings": {"clients": []}, "clientStats": [] } ]
    })";
    auto st = parse_ok(raw);
    CHECK(st.inbounds[0].traffic.total == 999);   // not recomputed as 30
}

// --- overflow protection ---

TEST_CASE(total_overflow_clamps_with_warning) {
    Warnings w;
    const std::string raw = R"({
      "success": true,
      "obj": [ { "id": 8,
                 "up": 18446744073709551615, "down": 100, "remark": "OF",
                 "enable": true, "settings": {"clients": []}, "clientStats": [] } ]
    })";
    auto st = parse_ok(raw, &w);
    CHECK(st.inbounds[0].traffic.up == UINT64_MAX);
    CHECK(st.inbounds[0].traffic.down == 100);
    CHECK(st.inbounds[0].traffic.total == UINT64_MAX);   // clamped
    CHECK(warnings_mention(w, "overflow"));
}

TEST_CASE(max_uint64_boundary_preserved) {
    const std::string raw = R"({
      "success": true,
      "obj": [ { "id": 9, "up": 18446744073709551615, "down": 0,
                 "total": 18446744073709551615, "remark": "MAX",
                 "enable": true, "settings": {"clients": []}, "clientStats": [] } ]
    })";
    auto st = parse_ok(raw);
    CHECK(st.inbounds[0].traffic.up == UINT64_MAX);
    CHECK(st.inbounds[0].traffic.total == UINT64_MAX);
}

// --- numeric string parsing ---

TEST_CASE(string_numeric_values_parsed) {
    const std::string raw = R"({
      "success": true,
      "obj": [ { "id": 10, "up": "1000", "down": "2000", "remark": "STR",
                 "enable": true, "settings": {"clients": []}, "clientStats": [] } ]
    })";
    auto st = parse_ok(raw);
    CHECK(st.inbounds[0].traffic.up == 1000);
    CHECK(st.inbounds[0].traffic.down == 2000);
    CHECK(st.inbounds[0].traffic.total == 3000);
}

TEST_CASE(string_uint64_max_parsed_without_overflow) {
    const std::string raw = R"({
      "success": true,
      "obj": [ { "id": 11, "up": "18446744073709551615", "down": 0, "remark": "SMAX",
                 "enable": true, "settings": {"clients": []}, "clientStats": [] } ]
    })";
    auto st = parse_ok(raw);
    CHECK(st.inbounds[0].traffic.up == UINT64_MAX);
}

// --- wrong numeric types produce zero + warning, never a throw ---

TEST_CASE(wrong_numeric_types_produce_zero_and_warning) {
    Warnings w;
    const std::string raw = R"({
      "success": true,
      "obj": [ { "id": 12,
                 "up": 1.5, "down": -3, "total": "abc",
                 "remark": "BAD", "enable": true,
                 "settings": {"clients": []}, "clientStats": [] } ]
    })";
    auto st = parse_ok(raw, &w);
    CHECK(st.inbounds.size() == 1);
    CHECK(st.inbounds[0].traffic.up == 0);
    CHECK(st.inbounds[0].traffic.down == 0);
    CHECK(st.inbounds[0].traffic.total == 0);
    CHECK(w.size() >= 3);
}

// --- unknown extra fields are ignored ---

TEST_CASE(unknown_extra_fields_ignored) {
    const std::string raw = R"({
      "success": true, "future_root": {"x": 1},
      "obj": [ { "id": 13, "up": 1, "down": 2, "total": 3, "remark": "U",
                 "enable": true, "future_inbound": [1,2,3],
                 "settings": { "clients": [ { "id": "u", "email": "u@x",
                     "enable": true, "future_client": "zz" } ] },
                 "clientStats": [ { "id": "u", "email": "u@x", "up": 1,
                     "down": 1, "total": 2, "future": null } ] } ]
    })";
    Warnings w;
    auto st = parse_ok(raw, &w);
    CHECK(st.inbounds.size() == 1);
    CHECK(st.inbounds[0].clients.size() == 1);
    CHECK(st.inbounds[0].clients[0].traffic.total == 2);
    CHECK(w.empty());
}

// --- structural failures throw with a category ---

TEST_CASE(invalid_json_throws_json_parse_error) {
    Warnings w;
    bool threw = false;
    try {
        (void)xui::parse_inbounds_response("{ not valid json", "s", "n", w);
    } catch (const xui::ParserError& e) {
        threw = true;
        CHECK(e.category() == xui::ErrorCategory::json_parse_error);
    }
    CHECK(threw);
}

TEST_CASE(missing_obj_throws_schema_error) {
    Warnings w;
    bool threw = false;
    try {
        (void)xui::parse_inbounds_response(R"({"success":true,"msg":""})", "s", "n", w);
    } catch (const xui::ParserError& e) {
        threw = true;
        CHECK(e.category() == xui::ErrorCategory::schema_error);
    }
    CHECK(threw);
}

TEST_CASE(obj_not_array_throws_schema_error) {
    Warnings w;
    bool threw = false;
    try {
        (void)xui::parse_inbounds_response(R"({"success":true,"obj":{}})", "s", "n", w);
    } catch (const xui::ParserError& e) {
        threw = true;
        CHECK(e.category() == xui::ErrorCategory::schema_error);
    }
    CHECK(threw);
}

TEST_CASE(root_not_object_throws_schema_error) {
    Warnings w;
    bool threw = false;
    try {
        (void)xui::parse_inbounds_response("[1,2,3]", "s", "n", w);
    } catch (const xui::ParserError& e) {
        threw = true;
        CHECK(e.category() == xui::ErrorCategory::schema_error);
    }
    CHECK(threw);
}

// --- parser is normalization-only: does not interpret the success flag ---

TEST_CASE(parser_is_independent_of_success_field) {
    const std::string raw = R"({
      "success": false, "msg": "denied",
      "obj": [ { "id": 14, "up": 5, "down": 5, "total": 10, "remark": "IGN",
                 "enable": true, "settings": {"clients": []} } ]
    })";
    auto st = parse_ok(raw);
    CHECK(st.inbounds.size() == 1);
    CHECK(st.inbounds[0].inbound_id == 14);
}

// --- edge-case recovery ---

TEST_CASE(missing_inbound_id_warns_and_uses_zero) {
    Warnings w;
    const std::string raw = R"({
      "success": true,
      "obj": [ { "up": 1, "down": 2, "total": 3, "remark": "NOID",
                 "enable": true, "settings": {"clients": []} } ]
    })";
    auto st = parse_ok(raw, &w);
    CHECK(st.inbounds[0].inbound_id == 0);
    CHECK(warnings_mention(w, "id"));
}

TEST_CASE(inbound_without_remark_has_empty_remark) {
    const std::string raw = R"({
      "success": true,
      "obj": [ { "id": 15, "up": 1, "down": 2, "total": 3, "enable": true,
                 "settings": {"clients": []} } ]
    })";
    Warnings w;
    auto st = parse_ok(raw, &w);
    CHECK(st.inbounds[0].remark.empty());
}

TEST_CASE(settings_not_object_or_string_warns) {
    Warnings w;
    const std::string raw = R"({
      "success": true,
      "obj": [ { "id": 16, "up": 1, "down": 2, "total": 3, "remark": "S",
                 "enable": true, "settings": 42,
                 "clientStats": [ { "email": "zoe@example", "up": 4, "down": 5, "total": 9 } ] } ]
    })";
    auto st = parse_ok(raw, &w);
    CHECK(warnings_mention(w, "settings"));
    CHECK(st.inbounds[0].clients.size() == 1);      // clientStats still merged
    CHECK(st.inbounds[0].clients[0].email == "zoe@example");
    CHECK(st.inbounds[0].clients[0].traffic.total == 9);
}

TEST_CASE(settings_string_not_object_warns) {
    Warnings w;
    const std::string raw = R"({
      "success": true,
      "obj": [ { "id": 17, "up": 0, "down": 0, "total": 0, "remark": "S2",
                 "enable": true, "settings": "[1,2]" } ]
    })";
    auto st = parse_ok(raw, &w);
    CHECK(st.inbounds[0].clients.empty());
    CHECK(warnings_mention(w, "settings"));
}

TEST_CASE(settings_clients_not_array_warns) {
    Warnings w;
    const std::string raw = R"({
      "success": true,
      "obj": [ { "id": 18, "up": 0, "down": 0, "total": 0, "remark": "NC",
                 "enable": true, "settings": { "clients": "nope" } } ]
    })";
    auto st = parse_ok(raw, &w);
    CHECK(st.inbounds[0].clients.empty());
    CHECK(warnings_mention(w, "clients"));
}

TEST_CASE(client_stats_not_array_warns) {
    Warnings w;
    const std::string raw = R"({
      "success": true,
      "obj": [ { "id": 19, "up": 0, "down": 0, "total": 0, "remark": "NS",
                 "enable": true, "settings": { "clients": [] }, "clientStats": 5 } ]
    })";
    auto st = parse_ok(raw, &w);
    CHECK(st.inbounds[0].clients.empty());
    CHECK(warnings_mention(w, "clientStats"));
}

TEST_CASE(client_without_email_records_warning) {
    Warnings w;
    const std::string raw = R"({
      "success": true,
      "obj": [ { "id": 20, "up": 0, "down": 0, "total": 0, "remark": "NE",
                 "enable": true,
                 "settings": { "clients": [ { "id": "u", "enable": true } ] } } ]
    })";
    auto st = parse_ok(raw, &w);
    CHECK(st.inbounds[0].clients.size() == 1);
    CHECK(st.inbounds[0].clients[0].email == "u");   // stable 'id' used as identifier
    CHECK(warnings_mention(w, "email"));
}

// Multiple configured clients without an email must each get a distinct,
// deterministic per-inbound fallback identifier: the old behavior keyed every
// missing-email client under the empty string, collapsing them into one.
TEST_CASE(multiple_missing_email_clients_preserved) {
    Warnings w;
    const std::string raw = R"({
      "success": true,
      "obj": [ { "id": 22, "up": 0, "down": 0, "total": 0, "remark": "NM",
                 "enable": true,
                 "settings": { "clients": [
                     { "enable": true },
                     { "enable": true }
                 ] } } ]
    })";
    auto st = parse_ok(raw, &w);
    CHECK(st.inbounds[0].clients.size() == 2);          // both preserved, none collapsed
    CHECK(st.inbounds[0].clients[0].email == "client#0");
    CHECK(st.inbounds[0].clients[1].email == "client#1");
    CHECK(st.inbounds[0].clients[0].enabled == true);
    CHECK(st.inbounds[0].clients[1].enabled == true);
    CHECK(warnings_mention(w, "fallback"));
}

// A configured missing-email client and a missing-email clientStats entry
// must NOT be merged: settings fallbacks ("client#N") and stats-only
// fallbacks ("stats#N") live in separate namespaces.
TEST_CASE(missing_email_settings_stats_collision_avoided) {
    Warnings w;
    const std::string raw = R"({
      "success": true,
      "obj": [ { "id": 23, "up": 0, "down": 0, "total": 0, "remark": "C",
                 "enable": true,
                 "settings": { "clients": [ { "enable": true } ] },
                 "clientStats": [ { "up": 7, "down": 8, "total": 15 } ] } ]
    })";
    auto st = parse_ok(raw, &w);
    CHECK(st.inbounds[0].clients.size() == 2);
    CHECK(st.inbounds[0].clients[0].email == "client#0");
    CHECK(st.inbounds[0].clients[0].traffic.total == 0);   // settings client, no stats
    CHECK(st.inbounds[0].clients[1].email == "stats#0");
    CHECK(st.inbounds[0].clients[1].traffic.total == 15);  // stats-only entry kept apart
    CHECK(warnings_mention(w, "fallback"));
}

// When email is missing on both sides but the stable 'id' matches, the
// clientStats must still merge into the configured client (by id).
TEST_CASE(missing_email_stats_merges_by_id) {
    Warnings w;
    const std::string raw = R"({
      "success": true,
      "obj": [ { "id": 24, "up": 0, "down": 0, "total": 0, "remark": "ID",
                 "enable": true,
                 "settings": { "clients": [ { "id": "uuid-9", "enable": true } ] },
                 "clientStats": [ { "id": "uuid-9", "up": 3, "down": 4, "total": 7 } ] } ]
    })";
    auto st = parse_ok(raw, &w);
    CHECK(st.inbounds[0].clients.size() == 1);             // merged by id
    CHECK(st.inbounds[0].clients[0].email == "uuid-9");
    CHECK(st.inbounds[0].clients[0].traffic.total == 7);
    CHECK(warnings_mention(w, "email"));                   // missing email warned
}

TEST_CASE(non_object_inbound_entry_skipped_with_warning) {
    Warnings w;
    const std::string raw = R"({
      "success": true,
      "obj": [ 42, { "id": 21, "up": 1, "down": 2, "total": 3, "remark": "GOOD",
                     "enable": true, "settings": {"clients": []} } ]
    })";
    auto st = parse_ok(raw, &w);
    CHECK(st.inbounds.size() == 1);
    CHECK(st.inbounds[0].inbound_id == 21);
    CHECK(!w.empty());
}

TEST_MAIN()
