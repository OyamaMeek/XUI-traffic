// Report formatting and rendering tests (CLAUDE.md 9.4): IEC byte units,
// HTML escaping (quote-safe), UTF-16 length, UTF-8/entity-safe splitting,
// N/A reason labels, timezone abbreviation, build_report delta aggregation
// (normal / first run / new entity / rollback / failed baseline), name
// fallbacks, enabled zero-traffic clients, and the VPS->inbound->client
// rendering with cumulative and delta at every level.

#include "test_harness.hpp"
#include "xui_reporter/delta_calculator.hpp"
#include "xui_reporter/report_formatter.hpp"

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

using xui::BaselineStatus;
using xui::DeltaStatus;
using xui::ReportData;
using xui::ReportEntity;
using xui::ReportInbound;
using xui::ReportServer;
using xui::ServerBaseline;
using xui::ServerFailure;
using xui::ServerReportInput;
using xui::ServerSnapshot;
using xui::ServerTraffic;
using xui::SnapshotRecord;
using xui::TrafficCounter;
using xui::build_report;
using xui::delta_label;
using xui::format_bytes;
using xui::html_escape;
using xui::split_utf8;
using xui::timezone_abbrev;
using xui::utf16_length;

namespace {

TrafficCounter tc(std::uint64_t up, std::uint64_t down, std::uint64_t total) {
    return {up, down, total};
}

// A small synthetic collected server with one inbound and two clients.
ServerTraffic make_traffic(const std::string& id, const std::string& name) {
    ServerTraffic t;
    t.server_id = id;
    t.server_name = name;
    xui::InboundTraffic in;
    in.inbound_id = 1;
    in.remark = "HK-VLESS";
    in.protocol = "vless";
    in.enabled = true;
    in.traffic = tc(200, 300, 500);
    xui::ClientTraffic alice;
    alice.email = "alice@example";
    alice.enabled = true;
    alice.traffic = tc(100, 200, 300);
    xui::ClientTraffic bob;
    bob.email = "bob@example";
    bob.enabled = true;
    bob.traffic = tc(50, 50, 100);
    in.clients = {alice, bob};
    t.inbounds.push_back(in);
    return t;
}

bool valid_utf8(const std::string& s) {
    const std::size_t n = s.size();
    for (std::size_t i = 0; i < n;) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            ++i;
        } else if ((c >> 5) == 0x06 && i + 2 <= n &&
                   (static_cast<unsigned char>(s[i + 1]) & 0xC0) == 0x80) {
            i += 2;
        } else if ((c >> 4) == 0x0E && i + 3 <= n &&
                   (static_cast<unsigned char>(s[i + 1]) & 0xC0) == 0x80 &&
                   (static_cast<unsigned char>(s[i + 2]) & 0xC0) == 0x80) {
            i += 3;
        } else if ((c >> 3) == 0x1E && i + 4 <= n &&
                   (static_cast<unsigned char>(s[i + 1]) & 0xC0) == 0x80 &&
                   (static_cast<unsigned char>(s[i + 2]) & 0xC0) == 0x80 &&
                   (static_cast<unsigned char>(s[i + 3]) & 0xC0) == 0x80) {
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

}  // namespace

// --- IEC byte formatting ---

TEST_CASE(format_bytes_small_values) {
    CHECK(format_bytes(0) == "0 B");
    CHECK(format_bytes(1) == "1 B");
    CHECK(format_bytes(1023) == "1023 B");
}

TEST_CASE(format_bytes_iec_units) {
    CHECK(format_bytes(1024) == "1.00 KiB");
    CHECK(format_bytes(1048576ULL) == "1.00 MiB");
    CHECK(format_bytes(1073741824ULL) == "1.00 GiB");
    // 870400 B is exactly 850 KiB (integer bytes are preserved); 850 MiB is
    // 891289600 B.
    CHECK(format_bytes(870400ULL) == "850.00 KiB");
    CHECK(format_bytes(891289600ULL) == "850.00 MiB");
    CHECK(format_bytes(13249974128ULL) == "12.34 GiB");
}

TEST_CASE(format_bytes_large_and_boundary) {
    CHECK(format_bytes(1099511627776ULL) == "1.00 TiB");
    CHECK(format_bytes(1125899906842624ULL) == "1.00 PiB");
    // UINT64_MAX must not overflow or crash.
    const std::string s = format_bytes(std::numeric_limits<std::uint64_t>::max());
    CHECK(s.find("PiB") != std::string::npos);
    CHECK(s.find(" B") == std::string::npos);
}

// --- HTML escaping ---

TEST_CASE(html_escape_escapes_all_specials) {
    CHECK(html_escape("a&b<c>d\"e'f") == "a&amp;b&lt;c&gt;d&quot;e&#39;f");
}

TEST_CASE(html_escape_quotes_and_chinese) {
    CHECK(html_escape("香港-01 <测试> \"q\"") == "香港-01 &lt;测试&gt; &quot;q&quot;");
    // Chinese text and UTF-8 bytes pass through unchanged.
    CHECK(html_escape("中文测试") == "中文测试");
}

TEST_CASE(html_escape_no_change_for_plain) {
    CHECK(html_escape("hello world 123") == "hello world 123");
}

// --- UTF-16 length ---

TEST_CASE(utf16_length_basic) {
    CHECK(utf16_length("") == 0);
    CHECK(utf16_length("a") == 1);
    CHECK(utf16_length("abc") == 3);
}

TEST_CASE(utf16_length_cjk) {
    CHECK(utf16_length("中文") == 2);
    CHECK(utf16_length("香港-01") == 5);
}

TEST_CASE(utf16_length_astral_counts_two) {
    // U+1F600 grinning face is a 4-byte UTF-8 sequence = one code point = two
    // UTF-16 units; Telegram counts emoji this way.
    CHECK(utf16_length("\xF0\x9F\x98\x80") == 2);
    CHECK(utf16_length("a\xF0\x9F\x98\x80" "中") == 4);
}

TEST_CASE(utf16_length_invalid_byte_counts_one) {
    CHECK(utf16_length("\xFF") == 1);
}

// --- UTF-8 / entity-safe splitting ---

TEST_CASE(split_utf8_ascii) {
    const std::vector<std::string> chunks = split_utf8("abcdef", 3);
    CHECK(chunks.size() == 2);
    CHECK(chunks[0] == "abc");
    CHECK(chunks[1] == "def");
}

TEST_CASE(split_utf8_never_splits_multibyte) {
    const std::string text = "中文测试";  // 4 CJK chars, 3 bytes each
    const std::vector<std::string> chunks = split_utf8(text, 3);
    CHECK(chunks.size() == 2);
    CHECK(chunks[0] == "中文测");
    CHECK(chunks[1] == "试");
    for (const std::string& c : chunks) {
        CHECK(valid_utf8(c));
    }
    CHECK(chunks[0] + chunks[1] == text);
}

TEST_CASE(split_utf8_exact_fit) {
    const std::vector<std::string> chunks = split_utf8("中文", 2);
    CHECK(chunks.size() == 1);
    CHECK(chunks[0] == "中文");
}

TEST_CASE(split_utf8_entity_too_small_throws) {
    // "a&amp;b" = a & a m p ; b. With max 4 units the natural cut at 'p' and
    // at ';' both fall inside "&amp;", so the entity cannot be kept intact
    // within the limit. Emitting a partial entity or an over-limit chunk would
    // corrupt Telegram HTML, so the splitter must fail clearly instead.
    bool threw = false;
    try {
        (void)split_utf8("a&amp;b", 4);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);
}

TEST_CASE(split_utf8_entity_fits_when_limit_allows) {
    const std::vector<std::string> chunks = split_utf8("a&amp;b", 5);
    CHECK(chunks.size() == 3);
    CHECK(chunks[0] == "a");
    CHECK(chunks[1] == "&amp;");
    CHECK(chunks[2] == "b");
}

TEST_CASE(split_utf8_astral_too_small_throws) {
    // One astral codepoint is two UTF-16 units; it must never be split.
    bool threw = false;
    try {
        (void)split_utf8("😀", 1);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);
}

TEST_CASE(split_utf8_astral_fits) {
    const std::vector<std::string> chunks = split_utf8("😀x", 3);
    CHECK(chunks.size() == 1);
    CHECK(chunks[0] == "😀x");
}

TEST_CASE(split_utf8_zero_throws) {
    bool threw = false;
    try {
        (void)split_utf8("abc", 0);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);
}

TEST_CASE(split_utf8_empty) {
    const std::vector<std::string> chunks = split_utf8("", 10);
    CHECK(chunks.size() == 1);
    CHECK(chunks[0].empty());
}

// --- N/A labels ---

TEST_CASE(delta_labels) {
    CHECK(delta_label(DeltaStatus::normal).empty());
    CHECK(delta_label(DeltaStatus::no_baseline) == "N/A（无历史基线）");
    CHECK(delta_label(DeltaStatus::new_entity) == "N/A（新增实体，无历史基线）");
    CHECK(delta_label(DeltaStatus::missing_baseline) == "N/A（昨日采集失败或缺少连续基线）");
    CHECK(delta_label(DeltaStatus::non_continuous) == "N/A（非连续基线）");
    CHECK(delta_label(DeltaStatus::rollback) == "N/A（计数器回退）");
}

TEST_CASE(timezone_abbrev_maps_shanghai) {
    CHECK(timezone_abbrev("Asia/Shanghai") == "CST");
    CHECK(timezone_abbrev("UTC") == "UTC");
    CHECK(timezone_abbrev("Europe/Berlin") == "Europe/Berlin");
}

// --- build_report: delta aggregation ---

TEST_CASE(build_report_first_run_no_baseline) {
    std::vector<ServerReportInput> collected;
    ServerReportInput in;
    in.traffic = make_traffic("vps-a", "A");
    in.baseline.status = BaselineStatus::no_previous_run;  // no snapshot
    collected.push_back(in);

    const ReportData r = build_report("2026-01-10", "Asia/Shanghai", collected, {});
    CHECK(r.success_count == 1);
    CHECK(r.failure_count == 0);
    CHECK(r.servers.size() == 1);
    const ReportServer& s = r.servers[0];
    CHECK(s.collected);
    CHECK(s.inbounds.size() == 1);
    CHECK(s.inbounds[0].delta_status == DeltaStatus::no_baseline);
    CHECK(s.inbounds[0].clients[0].delta_status == DeltaStatus::no_baseline);
    // Server cumulative is the checked sum of the inbound.
    CHECK(s.cumulative.up == 200);
    CHECK(s.cumulative.down == 300);
    CHECK(s.cumulative.total == 500);
    // No baseline -> no server delta.
    CHECK(s.delta_status == DeltaStatus::no_baseline);
    CHECK(s.delta.up == 0);
}

TEST_CASE(build_report_normal_delta_from_baseline) {
    // Previous-day snapshot: inbound and alice exist with smaller counters;
    // bob is brand new.
    ServerSnapshot prev;
    prev.server_id = "vps-a";
    xui::SnapshotRecord in_rec;
    in_rec.server_id = "vps-a";
    in_rec.entity_type = "inbound";
    in_rec.inbound_id = 1;
    in_rec.up_bytes = 150;
    in_rec.down_bytes = 250;
    in_rec.total_bytes = 400;
    xui::SnapshotRecord alice_rec;
    alice_rec.server_id = "vps-a";
    alice_rec.entity_type = "client";
    alice_rec.inbound_id = 1;
    alice_rec.client_email = "alice@example";
    alice_rec.up_bytes = 80;
    alice_rec.down_bytes = 150;
    alice_rec.total_bytes = 230;
    prev.entities = {in_rec, alice_rec};

    std::vector<ServerReportInput> collected;
    ServerReportInput in;
    in.traffic = make_traffic("vps-a", "A");
    in.baseline.status = BaselineStatus::available;
    in.baseline.snapshot = prev;
    collected.push_back(in);

    const ReportData r = build_report("2026-01-10", "Asia/Shanghai", collected, {});
    const ReportServer& s = r.servers[0];
    const ReportInbound& ri = s.inbounds[0];
    CHECK(ri.delta_status == DeltaStatus::normal);
    CHECK(ri.delta.up == 50);
    CHECK(ri.delta.down == 50);
    CHECK(ri.delta.total == 100);

    // alice: 100-80 / 200-150 / 300-230.
    CHECK(ri.clients[0].delta_status == DeltaStatus::normal);
    CHECK(ri.clients[0].delta.up == 20);
    CHECK(ri.clients[0].delta.down == 50);
    CHECK(ri.clients[0].delta.total == 70);
}

TEST_CASE(build_report_new_entity_and_zero_client) {
    // Build the same baseline and assert per-client delta statuses.
    ServerSnapshot prev;
    prev.server_id = "vps-a";
    xui::SnapshotRecord in_rec;
    in_rec.server_id = "vps-a";
    in_rec.entity_type = "inbound";
    in_rec.inbound_id = 1;
    in_rec.up_bytes = 150;
    in_rec.down_bytes = 250;
    in_rec.total_bytes = 400;
    xui::SnapshotRecord alice_rec;
    alice_rec.server_id = "vps-a";
    alice_rec.entity_type = "client";
    alice_rec.inbound_id = 1;
    alice_rec.client_email = "alice@example";
    alice_rec.up_bytes = 80;
    alice_rec.down_bytes = 150;
    alice_rec.total_bytes = 230;
    prev.entities = {in_rec, alice_rec};

    std::vector<ServerReportInput> collected;
    ServerReportInput in;
    in.traffic = make_traffic("vps-a", "A");
    in.baseline.status = BaselineStatus::available;
    in.baseline.snapshot = prev;
    collected.push_back(in);

    const ReportData r = build_report("2026-01-10", "Asia/Shanghai", collected, {});
    const ReportInbound& ri = r.servers[0].inbounds[0];
    // alice: 100-80 / 200-150 / 300-230
    CHECK(ri.clients[0].name == "alice@example");
    CHECK(ri.clients[0].delta_status == DeltaStatus::normal);
    CHECK(ri.clients[0].delta.up == 20);
    CHECK(ri.clients[0].delta.down == 50);
    CHECK(ri.clients[0].delta.total == 70);
    // bob: exists now but not in the previous baseline.
    CHECK(ri.clients[1].name == "bob@example");
    CHECK(ri.clients[1].delta_status == DeltaStatus::new_entity);
    CHECK(ri.clients[1].delta.up == 0);
    // server-level delta: one inbound normal -> normal aggregate.
    CHECK(r.servers[0].delta_status == DeltaStatus::normal);
    CHECK(r.servers[0].delta.up == 50);
    CHECK(r.servers[0].delta.down == 50);
    CHECK(r.servers[0].delta.total == 100);
}

TEST_CASE(build_report_rollback_is_na_not_underflow) {
    ServerSnapshot prev;
    prev.server_id = "vps-a";
    xui::SnapshotRecord in_rec;
    in_rec.server_id = "vps-a";
    in_rec.entity_type = "inbound";
    in_rec.inbound_id = 1;
    in_rec.up_bytes = 1000;  // > current 200
    in_rec.down_bytes = 250;
    in_rec.total_bytes = 400;
    prev.entities = {in_rec};

    std::vector<ServerReportInput> collected;
    ServerReportInput in;
    in.traffic = make_traffic("vps-a", "A");
    in.baseline.status = BaselineStatus::available;
    in.baseline.snapshot = prev;
    collected.push_back(in);

    const ReportData r = build_report("2026-01-10", "Asia/Shanghai", collected, {});
    const ReportServer& s = r.servers[0];
    CHECK(s.inbounds[0].delta_status == DeltaStatus::rollback);
    CHECK(s.inbounds[0].delta.up == 0);  // must never wrap to a huge number
    // Server delta follows the worst (non-normal) inbound status.
    CHECK(s.delta_status == DeltaStatus::rollback);
    CHECK(s.delta.up == 0);
}

TEST_CASE(build_report_previous_server_failed) {
    std::vector<ServerReportInput> collected;
    ServerReportInput in;
    in.traffic = make_traffic("vps-a", "A");
    in.baseline.status = BaselineStatus::previous_server_failed;
    collected.push_back(in);

    const ReportData r = build_report("2026-01-10", "Asia/Shanghai", collected, {});
    CHECK(r.servers[0].inbounds[0].delta_status == DeltaStatus::missing_baseline);
    CHECK(delta_label(r.servers[0].inbounds[0].delta_status) ==
          "N/A（昨日采集失败或缺少连续基线）");
}

TEST_CASE(build_report_non_continuous_baseline) {
    std::vector<ServerReportInput> collected;
    ServerReportInput in;
    in.traffic = make_traffic("vps-a", "A");
    in.baseline.status = BaselineStatus::non_continuous;
    collected.push_back(in);

    const ReportData r = build_report("2026-01-10", "Asia/Shanghai", collected, {});
    CHECK(r.servers[0].inbounds[0].delta_status == DeltaStatus::non_continuous);
}

TEST_CASE(build_report_cumulative_aggregate_overflow_clamps) {
    // Two inbounds whose cumulative totals overflow the 64-bit space: the
    // server aggregate must clamp to UINT64_MAX, never wrap to a small number.
    ServerTraffic t;
    t.server_id = "vps-a";
    t.server_name = "A";
    xui::InboundTraffic in1;
    in1.inbound_id = 1;
    in1.remark = "in-1";
    in1.enabled = true;
    in1.traffic = tc(std::numeric_limits<std::uint64_t>::max(),
                     std::numeric_limits<std::uint64_t>::max(),
                     std::numeric_limits<std::uint64_t>::max());
    xui::InboundTraffic in2;
    in2.inbound_id = 2;
    in2.remark = "in-2";
    in2.enabled = true;
    in2.traffic = tc(1, 1, 1);
    t.inbounds = {in1, in2};

    std::vector<ServerReportInput> collected;
    ServerReportInput in;
    in.traffic = t;
    collected.push_back(in);

    const ReportData r = build_report("2026-01-10", "Asia/Shanghai", collected, {});
    const ReportServer& s = r.servers[0];
    CHECK(s.cumulative.up == std::numeric_limits<std::uint64_t>::max());
    CHECK(s.cumulative.down == std::numeric_limits<std::uint64_t>::max());
    CHECK(s.cumulative.total == std::numeric_limits<std::uint64_t>::max());
}

TEST_CASE(build_report_delta_aggregate_overflow_clamps) {
    // Two normal deltas whose sum overflows: the server delta aggregate must
    // clamp to UINT64_MAX, never wrap.
    ServerTraffic t;
    t.server_id = "vps-a";
    t.server_name = "A";
    xui::InboundTraffic in1;
    in1.inbound_id = 1;
    in1.remark = "in-1";
    in1.enabled = true;
    in1.traffic = tc(std::numeric_limits<std::uint64_t>::max(), 1,
                     std::numeric_limits<std::uint64_t>::max());
    xui::InboundTraffic in2;
    in2.inbound_id = 2;
    in2.remark = "in-2";
    in2.enabled = true;
    in2.traffic = tc(std::numeric_limits<std::uint64_t>::max() - 1, 1,
                     std::numeric_limits<std::uint64_t>::max() - 1);
    t.inbounds = {in1, in2};

    ServerSnapshot prev;
    prev.server_id = "vps-a";
    xui::SnapshotRecord r1;
    r1.server_id = "vps-a";
    r1.entity_type = "inbound";
    r1.inbound_id = 1;
    r1.up_bytes = 0;
    r1.down_bytes = 0;
    r1.total_bytes = 0;
    xui::SnapshotRecord r2;
    r2.server_id = "vps-a";
    r2.entity_type = "inbound";
    r2.inbound_id = 2;
    r2.up_bytes = 0;
    r2.down_bytes = 0;
    r2.total_bytes = 0;
    prev.entities = {r1, r2};

    std::vector<ServerReportInput> collected;
    ServerReportInput in;
    in.traffic = t;
    in.baseline.status = BaselineStatus::available;
    in.baseline.snapshot = prev;
    collected.push_back(in);

    const ReportData r = build_report("2026-01-10", "Asia/Shanghai", collected, {});
    const ReportServer& s = r.servers[0];
    CHECK(s.delta_status == DeltaStatus::normal);
    // up: UINT64_MAX + (UINT64_MAX - 1) -> clamp to UINT64_MAX.
    CHECK(s.delta.up == std::numeric_limits<std::uint64_t>::max());
    CHECK(s.delta.down == 2);
    CHECK(s.delta.total == std::numeric_limits<std::uint64_t>::max());
}

TEST_CASE(build_report_inbound_remark_fallback) {
    ServerTraffic t = make_traffic("vps-a", "A");
    t.inbounds[0].remark.clear();
    std::vector<ServerReportInput> collected;
    ServerReportInput in;
    in.traffic = t;
    collected.push_back(in);

    const ReportData r = build_report("2026-01-10", "Asia/Shanghai", collected, {});
    CHECK(r.servers[0].inbounds[0].name == "Inbound #1");
}

TEST_CASE(build_report_client_email_fallback) {
    ServerTraffic t = make_traffic("vps-a", "A");
    t.inbounds[0].clients[0].email.clear();
    std::vector<ServerReportInput> collected;
    ServerReportInput in;
    in.traffic = t;
    collected.push_back(in);

    const ReportData r = build_report("2026-01-10", "Asia/Shanghai", collected, {});
    const ReportEntity& c = r.servers[0].inbounds[0].clients[0];
    CHECK(!c.name.empty());
    CHECK(c.name != "alice@example");
    CHECK(c.name_fallback);
}

TEST_CASE(build_report_failures_are_collected_but_marked) {
    ServerFailure f;
    f.server_id = "vps-us-02";
    f.server_name = "US-02";
    f.category = xui::ErrorCategory::login_failed;
    f.message = "登录失败（HTTP 401）";
    f.http_status = 401;

    const ReportData r = build_report("2026-01-10", "Asia/Shanghai", {}, {f});
    CHECK(r.success_count == 0);
    CHECK(r.failure_count == 1);
    CHECK(r.servers.size() == 1);
    CHECK(!r.servers[0].collected);
    CHECK(r.servers[0].failure_message == "登录失败（HTTP 401）");
}

// --- rendering content ---

TEST_CASE(render_header_contains_date_period_summary) {
    std::vector<ServerReportInput> collected;
    ServerReportInput in;
    in.traffic = make_traffic("vps-a", "A");
    collected.push_back(in);
    const ReportData r = build_report("2026-01-10", "Asia/Shanghai", collected, {});

    const std::string h = xui::render_report_header(r);
    CHECK(h.find("3X-UI 流量日报") != std::string::npos);
    CHECK(h.find("统计时间：2026-01-10 08:00 CST") != std::string::npos);
    CHECK(h.find("周期：2026-01-09 08:00 ～ 2026-01-10 08:00") != std::string::npos);
    CHECK(h.find("✅ 成功：1") != std::string::npos);
    CHECK(h.find("❌ 失败：0") != std::string::npos);
}

TEST_CASE(render_server_block_three_levels) {
    std::vector<ServerReportInput> collected;
    ServerReportInput in;
    in.traffic = make_traffic("vps-a", "香港-01");
    collected.push_back(in);
    const ReportData r = build_report("2026-01-10", "Asia/Shanghai", collected, {});

    const std::string b = xui::render_server_block(r.servers[0]);
    CHECK(b.find("🖥 香港-01") != std::string::npos);
    CHECK(b.find("状态：采集成功") != std::string::npos);
    CHECK(b.find("累计：↑ 200 B  ↓ 300 B  ∑ 500 B") != std::string::npos);
    CHECK(b.find("日增：N/A（无历史基线）") != std::string::npos);
    CHECK(b.find("入站：HK-VLESS") != std::string::npos);
    CHECK(b.find("状态：启用") != std::string::npos);
    CHECK(b.find("alice@example") != std::string::npos);
    CHECK(b.find("bob@example") != std::string::npos);
    CHECK(valid_utf8(b));
}

TEST_CASE(render_enabled_zero_traffic_client_is_shown) {
    // Give alice a normal zero delta so her line reads "0 B" for every field.
    ServerSnapshot prev;
    prev.server_id = "vps-a";
    xui::SnapshotRecord in_rec;
    in_rec.server_id = "vps-a";
    in_rec.entity_type = "inbound";
    in_rec.inbound_id = 1;
    in_rec.up_bytes = 200;
    in_rec.down_bytes = 300;
    in_rec.total_bytes = 500;
    xui::SnapshotRecord alice_rec;
    alice_rec.server_id = "vps-a";
    alice_rec.entity_type = "client";
    alice_rec.inbound_id = 1;
    alice_rec.client_email = "alice@example";
    alice_rec.up_bytes = 100;
    alice_rec.down_bytes = 200;
    alice_rec.total_bytes = 300;
    prev.entities = {in_rec, alice_rec};

    std::vector<ServerReportInput> collected;
    ServerReportInput in;
    in.traffic = make_traffic("vps-a", "香港-01");
    in.baseline.status = BaselineStatus::available;
    in.baseline.snapshot = prev;
    collected.push_back(in);
    const ReportData r = build_report("2026-01-10", "Asia/Shanghai", collected, {});

    const std::string b = xui::render_server_block(r.servers[0]);
    CHECK(b.find("日增：↑ 0 B / ↓ 0 B / ∑ 0 B") != std::string::npos);
    CHECK(b.find("alice@example") != std::string::npos);  // still listed
    CHECK(b.find("日增：N/A（新增实体，无历史基线）") != std::string::npos);  // bob
}

TEST_CASE(render_failure_summary_lists_failed_server) {
    ServerFailure f;
    f.server_id = "vps-us-02";
    f.server_name = "US-02";
    f.category = xui::ErrorCategory::login_failed;
    f.message = "登录失败（HTTP 401）";
    const ReportData r = build_report("2026-01-10", "Asia/Shanghai", {}, {f});
    const std::string s = xui::render_failure_summary(r);
    CHECK(s.find("失败节点：") != std::string::npos);
    CHECK(s.find("US-02") != std::string::npos);
    CHECK(s.find("登录失败（HTTP 401）") != std::string::npos);
    CHECK(s.find("密码") == std::string::npos);
}

TEST_CASE(render_failure_summary_empty_when_no_failures) {
    const ReportData r = build_report("2026-01-10", "Asia/Shanghai", {}, {});
    CHECK(xui::render_failure_summary(r).empty());
}

TEST_CASE(render_escapes_untrusted_remark_and_email) {
    // A remark containing HTML from 3X-UI must be escaped in the output.
    ServerTraffic t = make_traffic("vps-a", "A<b>X");
    t.inbounds[0].remark = "<script>alert(1)</script>";
    t.inbounds[0].clients[0].email = "a&b\"c'@example";
    std::vector<ServerReportInput> collected;
    ServerReportInput in;
    in.traffic = t;
    collected.push_back(in);
    const ReportData r = build_report("2026-01-10", "Asia/Shanghai", collected, {});

    const std::string b = xui::render_server_block(r.servers[0]);
    CHECK(b.find("<script>") == std::string::npos);
    CHECK(b.find("&lt;script&gt;") != std::string::npos);
    CHECK(b.find("a&amp;b&quot;c&#39;@example") != std::string::npos);
}

TEST_MAIN()
