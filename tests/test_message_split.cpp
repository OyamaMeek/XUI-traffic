// Report part-splitting tests (CLAUDE.md 9.4): single-part output, VPS-first
// splitting, inbound-level splitting of an oversized VPS, client-level /
// UTF-8 boundary splitting of an indivisible block, deterministic part
// numbering with per-part date/VPS context, and the invariant that every part
// stays within the configured limit, remains valid UTF-8, and never splits an
// HTML entity.

#include "test_harness.hpp"
#include "xui_reporter/report_formatter.hpp"

#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

using xui::DeltaStatus;
using xui::ReportData;
using xui::ReportEntity;
using xui::ReportInbound;
using xui::ReportPart;
using xui::ReportServer;
using xui::build_report_parts;
using xui::checked_add;
using xui::render_report_header;
using xui::render_server_block;
using xui::utf16_length;

namespace {

ReportEntity make_client(const std::string& email, std::uint64_t up,
                         std::uint64_t down, std::uint64_t total) {
    ReportEntity c;
    c.name = email;
    c.enabled = true;
    c.cumulative = {up, down, total};
    c.delta_status = DeltaStatus::normal;
    return c;
}

ReportInbound make_inbound(std::int64_t id, const std::string& remark,
                           const std::vector<ReportEntity>& clients) {
    ReportInbound in;
    in.inbound_id = id;
    in.name = remark;
    in.enabled = true;
    in.cumulative = {0, 0, 0};
    in.delta_status = DeltaStatus::normal;
    in.clients = clients;
    // Checked aggregation: never wrap even if test data would overflow.
    for (const ReportEntity& c : clients) {
        in.cumulative.up = checked_add(in.cumulative.up, c.cumulative.up).value;
        in.cumulative.down = checked_add(in.cumulative.down, c.cumulative.down).value;
        in.cumulative.total = checked_add(in.cumulative.total, c.cumulative.total).value;
    }
    return in;
}

ReportServer make_server(const std::string& id, const std::string& name,
                         const std::vector<ReportInbound>& inbounds) {
    ReportServer s;
    s.server_id = id;
    s.server_name = name;
    s.collected = true;
    s.cumulative = {0, 0, 0};
    s.delta_status = DeltaStatus::normal;
    s.inbounds = inbounds;
    for (const ReportInbound& in : inbounds) {
        s.cumulative.up = checked_add(s.cumulative.up, in.cumulative.up).value;
        s.cumulative.down = checked_add(s.cumulative.down, in.cumulative.down).value;
        s.cumulative.total = checked_add(s.cumulative.total, in.cumulative.total).value;
    }
    return s;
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

// Every '&' must be part of a complete entity (&xxx;) within the same part, so
// a part can never break Telegram's HTML parsing.
bool entity_safe(const std::string& s) {
    for (std::size_t i = 0; i < s.size();) {
        if (s[i] != '&') {
            ++i;
            continue;
        }
        std::size_t j = i + 1;
        bool closed = false;
        while (j < s.size() && s[j] != '&') {
            if (s[j] == ';') {
                closed = true;
                break;
            }
            ++j;
        }
        if (!closed) {
            return false;
        }
        i = j + 1;
    }
    return true;
}

// Strict Telegram-valid HTML for a plain-text report: no raw '<' or '>' (so no
// unescaped tags), and every '&' starts one of the five entities produced by
// html_escape and runs to its ';' with no intervening '&'. A report part that
// passes this check cannot be broken by Telegram's HTML parser.
bool balanced_html(const std::string& s) {
    static const char* kEntities[] = {"&amp;", "&lt;", "&gt;", "&quot;", "&#39;"};
    for (std::size_t i = 0; i < s.size();) {
        const char c = s[i];
        if (c == '<' || c == '>') {
            return false;  // raw tag in report text
        }
        if (c != '&') {
            ++i;
            continue;
        }
        bool matched = false;
        for (const char* e : kEntities) {
            const std::size_t len = std::strlen(e);
            if (s.compare(i, len, e) == 0) {
                i += len;
                matched = true;
                break;
            }
        }
        if (!matched) {
            return false;
        }
    }
    return true;
}

std::size_t count_occurrences(const std::string& haystack, const std::string& needle) {
    std::size_t n = 0;
    std::size_t pos = 0;
    while ((pos = haystack.find(needle, pos)) != std::string::npos) {
        ++n;
        pos += needle.size();
    }
    return n;
}

}  // namespace

TEST_CASE(split_single_small_report_is_one_part) {
    ReportData r;
    r.report_date = "2026-01-10";
    r.timezone = "Asia/Shanghai";
    r.servers.push_back(make_server("vps-a", "香港-01",
                                    {make_inbound(1, "HK-VLESS", {make_client("alice@example", 100, 200, 300)})}));
    r.success_count = 1;
    r.failure_count = 0;

    const std::vector<ReportPart> parts = build_report_parts(r, 3800);
    CHECK(parts.size() == 1);
    CHECK(parts[0].part_index == 1);
    CHECK(parts[0].part_count == 1);
    const std::string& t = parts[0].text;
    CHECK(t.find("3X-UI 流量日报") != std::string::npos);
    CHECK(t.find("统计时间：2026-01-10 08:00 CST") != std::string::npos);
    CHECK(t.find("周期：2026-01-09 08:00 ～ 2026-01-10 08:00") != std::string::npos);
    CHECK(t.find("✅ 成功：1") != std::string::npos);
    CHECK(t.find("🖥 香港-01") != std::string::npos);
    CHECK(t.find("入站：HK-VLESS") != std::string::npos);
    CHECK(t.find("alice@example") != std::string::npos);
    CHECK(t.find("分片 1/1") != std::string::npos);
    CHECK(utf16_length(t) <= 3800);
    CHECK(valid_utf8(t));
    CHECK(entity_safe(t));
}

TEST_CASE(split_by_vps_when_two_servers_do_not_fit) {
    ReportData r;
    r.report_date = "2026-01-10";
    r.timezone = "Asia/Shanghai";
    const ReportServer a = make_server("vps-a", "香港-01",
                                       {make_inbound(1, "HK-VLESS", {make_client("alice@example", 100, 200, 300)})});
    const ReportServer b = make_server("vps-b", "香港-02",
                                       {make_inbound(1, "HK-REALITY", {make_client("carol@example", 10, 20, 30)})});
    r.servers.push_back(a);
    r.servers.push_back(b);
    r.success_count = 2;

    // max_chars large enough for the per-part context line + header + the
    // first server block, but not for also adding the second server block.
    // (Every part carries a context line, so it is part of the budget here.)
    const std::string ctx_tpl = "📊 2026-01-10 08:00 · 香港-01 · 分片 99999/99999";
    const std::size_t max_chars = utf16_length(ctx_tpl) + 2 +
                                  utf16_length(render_report_header(r)) + 2 +
                                  utf16_length(render_server_block(a));
    const std::vector<ReportPart> parts = build_report_parts(r, max_chars);

    CHECK(parts.size() == 2);
    CHECK(parts[0].part_count == 2);
    CHECK(parts[0].part_index == 1);
    CHECK(parts[1].part_index == 2);
    // Deterministic numbering appears in each part's context line.
    CHECK(parts[0].text.find("分片 1/2") != std::string::npos);
    CHECK(parts[1].text.find("分片 2/2") != std::string::npos);
    // Part 1 carries the header and VPS A only; part 2 carries VPS B only.
    CHECK(parts[0].text.find("3X-UI 流量日报") != std::string::npos);
    CHECK(parts[0].text.find("香港-01") != std::string::npos);
    CHECK(parts[0].text.find("香港-02") == std::string::npos);
    CHECK(parts[1].text.find("香港-02") != std::string::npos);
    CHECK(parts[1].text.find("香港-01") == std::string::npos);
    // Every part carries date context and stays within the limit.
    for (const ReportPart& p : parts) {
        CHECK(p.text.find("2026-01-10") != std::string::npos);
        CHECK(utf16_length(p.text) <= max_chars);
        CHECK(valid_utf8(p.text));
        CHECK(entity_safe(p.text));
    }
}

TEST_CASE(split_oversized_vps_by_inbound) {
    ReportData r;
    r.report_date = "2026-01-10";
    r.timezone = "Asia/Shanghai";
    r.servers.push_back(make_server(
        "vps-big", "大节点",
        {make_inbound(1, "Inbound-A", {make_client("alice@example", 100, 200, 300),
                                       make_client("bob@example", 50, 50, 100)}),
         make_inbound(2, "Inbound-B", {make_client("carol@example", 10, 20, 30),
                                       make_client("dave@example", 5, 5, 10)})}));
    r.success_count = 1;

    // Limit the report to exactly the size of the full server block, so the
    // block cannot be sent as one unit and must be expanded per-inbound.
    const std::size_t full_units = utf16_length(render_server_block(r.servers[0]));
    const std::vector<ReportPart> parts = build_report_parts(r, full_units);

    CHECK(parts.size() >= 2);
    for (const ReportPart& p : parts) {
        CHECK(utf16_length(p.text) <= full_units);
        CHECK(valid_utf8(p.text));
        CHECK(entity_safe(p.text));
        CHECK(p.text.find("2026-01-10") != std::string::npos);
        CHECK(p.text.find("分片 ") != std::string::npos);
    }
    // Both inbounds survive the split.
    std::string joined;
    for (const ReportPart& p : parts) {
        joined += p.text;
    }
    CHECK(joined.find("Inbound-A") != std::string::npos);
    CHECK(joined.find("Inbound-B") != std::string::npos);
    // The two inbounds are never packed into the same part.
    for (const ReportPart& p : parts) {
        CHECK(!(p.text.find("Inbound-A") != std::string::npos &&
                p.text.find("Inbound-B") != std::string::npos));
    }
}

TEST_CASE(split_indivisible_block_at_utf8_boundary) {
    ReportData r;
    r.report_date = "2026-01-10";
    r.timezone = "Asia/Shanghai";
    // A single client whose name alone is far larger than any message part.
    ReportEntity huge = make_client("", 0, 0, 0);
    const char* zh = "\xE4\xB8\xAD";  // U+4E2D in UTF-8 (3 bytes / 1 UTF-16 unit)
    std::string zh_name;
    zh_name.reserve(3000 * 3);
    for (int i = 0; i < 3000; ++i) {
        zh_name.append(zh, 3);  // 3000 CJK chars
    }
    huge.name = zh_name;
    r.servers.push_back(make_server("vps-huge", "巨型",
                                    {make_inbound(1, "Inbound-X", {huge})}));
    r.success_count = 1;

    const std::size_t max_chars = 200;
    const std::vector<ReportPart> parts = build_report_parts(r, max_chars);

    CHECK(parts.size() >= 2);
    std::size_t total_zh = 0;
    for (const ReportPart& p : parts) {
        CHECK(utf16_length(p.text) <= max_chars);
        CHECK(valid_utf8(p.text));
        CHECK(entity_safe(p.text));
        total_zh += count_occurrences(p.text, "中");
    }
    // No content lost across the split.
    CHECK(total_zh == 3000);
    // Deterministic numbering across the expanded part set.
    for (const ReportPart& p : parts) {
        CHECK(p.part_count == parts.size());
        CHECK(p.part_index >= 1 && p.part_index <= parts.size());
        CHECK(p.text.find("分片 " + std::to_string(p.part_index) + "/" +
                          std::to_string(p.part_count)) != std::string::npos);
    }
}

TEST_CASE(split_includes_failure_summary) {
    ReportData r;
    r.report_date = "2026-01-10";
    r.timezone = "Asia/Shanghai";
    r.servers.push_back(make_server("vps-a", "香港-01",
                                    {make_inbound(1, "HK-VLESS", {make_client("alice@example", 100, 200, 300)})}));
    ReportServer failed;
    failed.server_id = "vps-us-02";
    failed.server_name = "US-02";
    failed.collected = false;
    failed.failure_category = xui::ErrorCategory::login_failed;
    failed.failure_message = "登录失败（HTTP 401）";
    r.servers.push_back(failed);
    r.success_count = 1;
    r.failure_count = 1;

    const std::vector<ReportPart> parts = build_report_parts(r, 3800);
    std::string joined;
    for (const ReportPart& p : parts) {
        joined += p.text;
    }
    CHECK(joined.find("✅ 成功：1") != std::string::npos);
    CHECK(joined.find("❌ 失败：1") != std::string::npos);
    CHECK(joined.find("失败节点：") != std::string::npos);
    CHECK(joined.find("US-02") != std::string::npos);
    CHECK(joined.find("登录失败（HTTP 401）") != std::string::npos);
}

TEST_CASE(split_pathological_failure_name_stays_within_limit) {
    ReportData r;
    r.report_date = "2026-01-10";
    r.timezone = "Asia/Shanghai";
    // A normal collected server plus a failed server whose escaped name alone
    // (4000 UTF-16 units) exceeds the whole message budget. The failure must be
    // represented by a bounded stable identity (never a raw 4000-unit name),
    // must not emit an over-limit part, and must not lose the collected
    // server's block.
    r.servers.push_back(make_server("vps-a", "香港-01",
                                    {make_inbound(1, "HK-VLESS", {make_client("alice@example", 100, 200, 300)})}));
    std::string name;
    name.reserve(2000 * 4);
    for (int i = 0; i < 2000; ++i) {
        name += "\xF0\x9F\x98\x80";  // 😀 x2000 = 4000 UTF-16 units
    }
    ReportServer failed;
    failed.server_id = "vps-huge";
    failed.server_name = name;
    failed.collected = false;
    failed.failure_category = xui::ErrorCategory::login_failed;
    failed.failure_message = "登录失败";
    r.servers.push_back(failed);
    r.success_count = 1;
    r.failure_count = 1;

    const std::size_t max_chars = 3800;
    std::vector<ReportPart> parts;
    bool threw = false;
    try {
        parts = build_report_parts(r, max_chars);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(!threw);
    if (threw) return;
    std::string joined;
    for (const ReportPart& p : parts) {
        CHECK(utf16_length(p.text) <= max_chars);
        CHECK(valid_utf8(p.text));
        CHECK(balanced_html(p.text));
        CHECK(p.text.find("2026-01-10") != std::string::npos);
        CHECK(p.text.find("分片 " + std::to_string(p.part_index) + "/" +
                          std::to_string(p.part_count)) != std::string::npos);
        joined += p.text;
    }
    // Collected server preserved, counts and heading present, failure identity
    // bounded and stable.
    CHECK(joined.find("香港-01") != std::string::npos);
    CHECK(joined.find("✅ 成功：1") != std::string::npos);
    CHECK(joined.find("❌ 失败：1") != std::string::npos);
    CHECK(joined.find("失败节点：") != std::string::npos);
    CHECK(joined.find("…vps-huge") != std::string::npos);
    CHECK(joined.find("登录失败") != std::string::npos);
}

TEST_CASE(split_many_failures_small_max_stay_within_limit) {
    ReportData r;
    r.report_date = "2026-01-10";
    r.timezone = "Asia/Shanghai";
    // Many failed servers at the smallest validated message budget: the failure
    // summary must split into per-failure semantic blocks, every part within
    // the limit, with stable identity and correct part numbering, and the
    // "失败节点" heading and counts must not be duplicated.
    const char* msgs[6] = {"登录失败", "连接超时", "TLS 校验失败",
                           "HTTP 404", "Cookie 过期", "解析失败"};
    for (int i = 1; i <= 6; ++i) {
        ReportServer failed;
        failed.server_id = "vps-f" + std::to_string(i);
        failed.server_name = "";  // identity falls back to the stable server id
        failed.collected = false;
        failed.failure_category = xui::ErrorCategory::login_failed;
        failed.failure_message = msgs[i - 1];
        r.servers.push_back(failed);
    }
    r.success_count = 0;
    r.failure_count = 6;

    const std::size_t max_chars = 100;
    std::vector<ReportPart> parts;
    bool threw = false;
    try {
        parts = build_report_parts(r, max_chars);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(!threw);
    if (threw) return;
    CHECK(parts.size() >= 3);
    std::string joined;
    for (const ReportPart& p : parts) {
        CHECK(utf16_length(p.text) <= max_chars);
        CHECK(valid_utf8(p.text));
        CHECK(balanced_html(p.text));
        CHECK(p.text.find("2026-01-10") != std::string::npos);
        CHECK(p.text.find("分片 " + std::to_string(p.part_index) + "/" +
                          std::to_string(p.part_count)) != std::string::npos);
        joined += p.text;
    }
    CHECK(joined.find("✅ 成功：0") != std::string::npos);
    CHECK(joined.find("❌ 失败：6") != std::string::npos);
    CHECK(count_occurrences(joined, "失败节点：") == 1);
    for (int i = 1; i <= 6; ++i) {
        CHECK(joined.find("vps-f" + std::to_string(i)) != std::string::npos);
        CHECK(joined.find(msgs[i - 1]) != std::string::npos);
    }
}

TEST_CASE(split_all_failed_report_still_sends) {
    ReportData r;
    r.report_date = "2026-01-10";
    r.timezone = "Asia/Shanghai";
    // No collected servers at all: the report must still go out with the header
    // counts and every failed server's identity, all within the limit.
    const char* names[3] = {"香港-01", "香港-02", "香港-03"};
    const char* ids[3] = {"vps-a", "vps-b", "vps-c"};
    const char* msgs[3] = {"登录失败", "连接超时", "TLS 校验失败"};
    for (int i = 0; i < 3; ++i) {
        ReportServer failed;
        failed.server_id = ids[i];
        failed.server_name = names[i];
        failed.collected = false;
        failed.failure_category = xui::ErrorCategory::login_failed;
        failed.failure_message = msgs[i];
        r.servers.push_back(failed);
    }
    r.success_count = 0;
    r.failure_count = 3;

    const std::vector<ReportPart> parts = build_report_parts(r, 3800);
    CHECK(!parts.empty());
    std::string joined;
    for (const ReportPart& p : parts) {
        CHECK(utf16_length(p.text) <= 3800);
        CHECK(valid_utf8(p.text));
        CHECK(balanced_html(p.text));
        joined += p.text;
    }
    CHECK(joined.find("✅ 成功：0") != std::string::npos);
    CHECK(joined.find("❌ 失败：3") != std::string::npos);
    CHECK(joined.find("失败节点：") != std::string::npos);
    CHECK(joined.find("香港-01") != std::string::npos);
    CHECK(joined.find("香港-02") != std::string::npos);
    CHECK(joined.find("香港-03") != std::string::npos);
}

TEST_CASE(split_parts_never_exceed_limit_with_astral_chars) {
    ReportData r;
    r.report_date = "2026-01-10";
    r.timezone = "Asia/Shanghai";
    // Astral emoji count as 2 UTF-16 units each; the limit must be respected.
    ReportEntity c = make_client("carol@example", 1, 2, 3);
    r.servers.push_back(make_server("vps-e", "表情" + std::string("\xF0\x9F\x98\x80"),
                                    {make_inbound(1, "E-\xF0\x9F\x8E\x89", {c})}));
    r.success_count = 1;

    const std::size_t max_chars = 120;
    const std::vector<ReportPart> parts = build_report_parts(r, max_chars);
    CHECK(parts.size() >= 1);
    for (const ReportPart& p : parts) {
        CHECK(utf16_length(p.text) <= max_chars);
        CHECK(valid_utf8(p.text));
    }
}

TEST_CASE(split_malicious_context_names_are_escaped) {
    ReportData r;
    r.report_date = "2026-01-10";
    r.timezone = "Asia/Shanghai";
    // VPS name carrying raw tags, an ampersand, quotes, and a pre-encoded
    // entity. Every occurrence (context line, block header) must be escaped.
    const std::string name = "香港-01<b>X</b>&\"'&amp;";
    r.servers.push_back(make_server("vps-x", name,
                                    {make_inbound(1, "HK-VLESS", {make_client("alice@example", 100, 200, 300)})}));
    r.success_count = 1;

    const std::vector<ReportPart> parts = build_report_parts(r, 3800);
    CHECK(parts.size() == 1);
    const std::string& t = parts[0].text;
    // The name is escaped everywhere: '&' becomes &amp;, '<' &lt;, '>' &gt;,
    // '"' &quot;, '\'' &#39;, and the embedded "&amp;" is escaped to "&amp;amp;".
    CHECK(t.find("香港-01&lt;b&gt;X&lt;/b&gt;&amp;&quot;&#39;&amp;amp;") != std::string::npos);
    CHECK(t.find("<b>") == std::string::npos);
    CHECK(t.find("<script>") == std::string::npos);
    CHECK(t.find("&amp;") != std::string::npos);  // the escaped form is present
    CHECK(balanced_html(t));
    CHECK(utf16_length(t) <= 3800);
    CHECK(valid_utf8(t));
}

TEST_CASE(split_oversized_malicious_name_forces_split_and_stays_safe) {
    ReportData r;
    r.report_date = "2026-01-10";
    r.timezone = "Asia/Shanghai";
    // 3000 CJK chars plus a <script> tag in the server name, and a client name
    // large enough that the total content cannot fit one part: the report must
    // split while every part stays within the limit and remains
    // Telegram-valid HTML.
    const std::string zh = "\xE4\xB8\xAD";
    std::string name;
    name.reserve(3000 * 3 + 8);
    for (int i = 0; i < 3000; ++i) {
        name.append(zh);
    }
    name += "<script>";
    std::string client_name = "alice";
    for (int i = 0; i < 1500; ++i) {
        client_name += zh;  // long enough to force a multi-part report
    }
    ReportEntity c = make_client(client_name, 100, 200, 300);
    r.servers.push_back(make_server("vps-huge", name,
                                    {make_inbound(1, "Inbound-X", {c})}));
    r.success_count = 1;

    const std::size_t max_chars = 3800;
    const std::vector<ReportPart> parts = build_report_parts(r, max_chars);
    CHECK(parts.size() >= 2);
    std::string joined;
    for (const ReportPart& p : parts) {
        CHECK(utf16_length(p.text) <= max_chars);
        CHECK(valid_utf8(p.text));
        CHECK(balanced_html(p.text));
        joined += p.text;
    }
    CHECK(joined.find("alice") != std::string::npos);
    CHECK(joined.find("<script>") == std::string::npos);        // never raw
    CHECK(joined.find("&lt;script&gt;") != std::string::npos);  // escaped form survives
}

TEST_CASE(split_astral_heavy_name_budgeted_by_utf16) {
    ReportData r;
    r.report_date = "2026-01-10";
    r.timezone = "Asia/Shanghai";
    // 1000 astral emoji = 2000 UTF-16 units in the escaped name, repeated in
    // every granular block's context, with two inbounds so the total content
    // cannot fit one part. The budget must be reserved by UTF-16 length, never
    // by raw byte count, so every part stays within the limit.
    std::string name;
    name.reserve(1000 * 4);
    for (int i = 0; i < 1000; ++i) {
        name += "\xF0\x9F\x98\x80";  // 😀 (4 bytes, 2 UTF-16 units)
    }
    ReportEntity carol = make_client("carol@example", 1, 2, 3);
    ReportEntity dave = make_client("dave@example", 4, 5, 6);
    r.servers.push_back(make_server(
        "vps-e", name,
        {make_inbound(1, "Inbound-A", {carol}), make_inbound(2, "Inbound-B", {dave})}));
    r.success_count = 1;

    const std::size_t max_chars = 3800;
    const std::vector<ReportPart> parts = build_report_parts(r, max_chars);
    CHECK(parts.size() >= 2);
    std::string joined;
    for (const ReportPart& p : parts) {
        CHECK(utf16_length(p.text) <= max_chars);
        CHECK(valid_utf8(p.text));
        CHECK(balanced_html(p.text));
        joined += p.text;
    }
    CHECK(joined.find("carol@example") != std::string::npos);
    CHECK(joined.find("dave@example") != std::string::npos);
    CHECK(joined.find("😀") != std::string::npos);
}

TEST_CASE(split_empty_inbound_server_does_not_vanish) {
    ReportData r;
    r.report_date = "2026-01-10";
    r.timezone = "Asia/Shanghai";
    // A successful VPS with zero inbounds whose status/summary block alone
    // exceeds the part body budget: it must still appear (entity-safe split),
    // never vanish because granular splitting found no inbound to split by.
    const std::string zh = "\xE4\xB8\xAD";  // U+4E2D, 1 UTF-16 unit
    std::string name;
    name.reserve(800 * 3);
    for (int i = 0; i < 800; ++i) {
        name.append(zh);
    }
    r.servers.push_back(make_server("vps-empty", name, {}));
    r.success_count = 1;

    const std::size_t max_chars = 1000;
    std::vector<ReportPart> parts;
    bool threw = false;
    try {
        parts = build_report_parts(r, max_chars);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(!threw);
    if (threw) return;
    CHECK(!parts.empty());
    std::string joined;
    for (const ReportPart& p : parts) {
        CHECK(utf16_length(p.text) <= max_chars);
        CHECK(valid_utf8(p.text));
        CHECK(balanced_html(p.text));
        CHECK(p.text.find("2026-01-10") != std::string::npos);
        CHECK(p.text.find("分片 " + std::to_string(p.part_index) + "/" +
                          std::to_string(p.part_count)) != std::string::npos);
        joined += p.text;
    }
    // The VPS status/summary is present even though the server has no inbounds.
    CHECK(joined.find("状态：采集成功") != std::string::npos);
    CHECK(joined.find("累计：") != std::string::npos);
    CHECK(joined.find("中") != std::string::npos);
}

TEST_CASE(split_pathological_name_does_not_cancel_other_servers) {
    ReportData r;
    r.report_date = "2026-01-10";
    r.timezone = "Asia/Shanghai";
    // One normal server and one whose escaped name alone (4000 UTF-16 units)
    // exceeds the whole message budget. The pathological server must not abort
    // the report or be silently dropped: its per-part context is a
    // deterministic, HTML-safe abbreviation (recognizable prefix + ellipsis +
    // stable server id), while the normal server still renders untouched.
    r.servers.push_back(make_server("vps-a", "香港-01",
                                    {make_inbound(1, "HK-VLESS", {make_client("alice@example", 100, 200, 300)})}));
    std::string name;
    name.reserve(2000 * 4);
    for (int i = 0; i < 2000; ++i) {
        name += "\xF0\x9F\x98\x80";  // 😀 x2000 = 4000 UTF-16 units
    }
    r.servers.push_back(make_server("vps-huge", name,
                                    {make_inbound(1, "Inbound-X", {make_client("bob@example", 1, 2, 3)})}));
    r.success_count = 2;

    const std::size_t max_chars = 3800;
    std::vector<ReportPart> parts;
    bool threw = false;
    try {
        parts = build_report_parts(r, max_chars);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(!threw);
    if (threw) return;
    CHECK(parts.size() >= 3);
    std::string joined;
    for (const ReportPart& p : parts) {
        CHECK(utf16_length(p.text) <= max_chars);
        CHECK(valid_utf8(p.text));
        CHECK(balanced_html(p.text));
        CHECK(p.text.find("2026-01-10") != std::string::npos);
        CHECK(p.text.find("分片 " + std::to_string(p.part_index) + "/" +
                          std::to_string(p.part_count)) != std::string::npos);
        joined += p.text;
    }
    // The normal server survives; the pathological one is not dropped.
    CHECK(joined.find("香港-01") != std::string::npos);
    CHECK(joined.find("bob@example") != std::string::npos);
    CHECK(joined.find("😀") != std::string::npos);
    CHECK(joined.find("状态：采集成功") != std::string::npos);
    // The pathological server's per-part context is the bounded abbreviation
    // (prefix + ellipsis + stable id), never the full 4000-unit name.
    for (const ReportPart& p : parts) {
        const std::size_t sep = p.text.find("\n\n");
        const std::string ctx = p.text.substr(0, sep);
        if (ctx.find("vps-huge") != std::string::npos) {
            CHECK(ctx.find("…vps-huge") != std::string::npos);
            CHECK(count_occurrences(ctx, "😀") <= 40);
        }
    }

    // Deterministic: identical input produces identical parts every time.
    const std::vector<ReportPart> again = build_report_parts(r, max_chars);
    CHECK(again.size() == parts.size());
    for (std::size_t i = 0; i < parts.size(); ++i) {
        CHECK(parts[i].text == again[i].text);
        CHECK(parts[i].part_index == again[i].part_index);
        CHECK(parts[i].part_count == again[i].part_count);
    }
}

TEST_CASE(split_pathological_name_below_validated_minimum_degrades) {
    ReportData r;
    r.report_date = "2026-01-10";
    r.timezone = "Asia/Shanghai";
    // message_max_chars below the validated minimum (100) but above the compact
    // header threshold: a pathological name cannot fit even abbreviated, so the
    // server must degrade to a concise identity/status block under the header
    // context instead of aborting the whole report or emitting an over-limit
    // part.
    std::string name;
    name.reserve(2000 * 4);
    for (int i = 0; i < 2000; ++i) {
        name += "\xF0\x9F\x98\x80";
    }
    r.servers.push_back(make_server("vps-huge", name,
                                    {make_inbound(1, "Inbound-X", {make_client("alice@example", 1, 2, 3)})}));
    r.success_count = 1;

    const std::size_t max_chars = 70;
    std::vector<ReportPart> parts;
    bool threw = false;
    try {
        parts = build_report_parts(r, max_chars);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(!threw);
    if (threw) return;
    CHECK(!parts.empty());
    std::string joined;
    for (const ReportPart& p : parts) {
        CHECK(utf16_length(p.text) <= max_chars);
        CHECK(valid_utf8(p.text));
        CHECK(balanced_html(p.text));
        CHECK(p.text.find("分片 " + std::to_string(p.part_index) + "/" +
                          std::to_string(p.part_count)) != std::string::npos);
        joined += p.text;
    }
    // The server is not dropped, the abbreviated identity appears, and no full
    // 4000-unit name leaks into the message.
    CHECK(joined.find("…") != std::string::npos);
    CHECK(joined.find("😀") != std::string::npos);
    CHECK(count_occurrences(joined, "😀") <= 40);
    CHECK(joined.find("状态：采集成功") != std::string::npos);
}

TEST_CASE(split_compact_context_when_max_below_full_header) {
    ReportData r;
    r.report_date = "2026-01-10";
    r.timezone = "Asia/Shanghai";
    r.servers.push_back(make_server("vps-a", "香港-01",
                                    {make_inbound(1, "HK-VLESS", {make_client("alice@example", 100, 200, 300)})}));
    r.success_count = 1;

    // 90 units cannot hold the verbose header (title + time + period +
    // summary) plus a context line, so a deterministic compact header and
    // context (date + name + part i/n, no time/period lines) must be used.
    const std::size_t max_chars = 90;
    const std::vector<ReportPart> parts = build_report_parts(r, max_chars);
    CHECK(parts.size() >= 1);
    for (const ReportPart& p : parts) {
        CHECK(utf16_length(p.text) <= max_chars);
        CHECK(valid_utf8(p.text));
        CHECK(balanced_html(p.text));
        // Compact context carries date + name + part numbering.
        CHECK(p.text.find("📊 2026-01-10") != std::string::npos);
        CHECK(p.text.find("分片 " + std::to_string(p.part_index) + "/" +
                          std::to_string(p.part_count)) != std::string::npos);
        // The verbose header's time/period lines are absent in compact mode.
        CHECK(p.text.find("统计时间：") == std::string::npos);
        CHECK(p.text.find("周期：") == std::string::npos);
    }
    // The compact header still carries the summary counts.
    CHECK(parts[0].text.find("3X-UI 流量日报") != std::string::npos);
    CHECK(parts[0].text.find("✅ 成功：1") != std::string::npos);
    CHECK(parts[0].text.find("❌ 失败：0") != std::string::npos);
}

TEST_CASE(split_too_small_max_throws) {
    ReportData r;
    r.report_date = "2026-01-10";
    r.timezone = "Asia/Shanghai";
    r.servers.push_back(make_server("vps-a", "香港-01",
                                    {make_inbound(1, "HK-VLESS", {make_client("alice@example", 100, 200, 300)})}));
    r.success_count = 1;

    // 69 units cannot hold the compact header plus a context line.
    bool threw_60 = false;
    try {
        (void)build_report_parts(r, 60);
    } catch (const std::invalid_argument&) {
        threw_60 = true;
    }
    CHECK(threw_60);

    bool threw_zero = false;
    try {
        (void)build_report_parts(r, 0);
    } catch (const std::invalid_argument&) {
        threw_zero = true;
    }
    CHECK(threw_zero);
}

TEST_CASE(split_exact_boundary_between_one_and_two_parts) {
    ReportData r;
    r.report_date = "2026-01-10";
    r.timezone = "Asia/Shanghai";
    const ReportServer a = make_server("vps-a", "香港-01",
                                       {make_inbound(1, "HK-VLESS", {make_client("alice@example", 100, 200, 300)})});
    r.servers.push_back(a);
    r.success_count = 1;

    // The header part's body budget is max_chars - ctx_upper("汇总") - 2 with
    // ctx_upper = 41 + utf16("汇总") = 43 in full mode. The server block fits
    // the header part exactly when max_chars - 45 >= header + 2 + block.
    const std::size_t header_len = utf16_length(render_report_header(r));
    const std::size_t block_len = utf16_length(render_server_block(a));
    const std::size_t fits_at = header_len + 2 + block_len + 45;

    const std::vector<ReportPart> one = build_report_parts(r, fits_at);
    CHECK(one.size() == 1);
    CHECK(utf16_length(one[0].text) <= fits_at);
    CHECK(one[0].text.find("分片 1/1") != std::string::npos);
    CHECK(balanced_html(one[0].text));

    // One unit smaller, the block no longer fits the header part's budget and
    // the server must move to its own part.
    const std::vector<ReportPart> two = build_report_parts(r, fits_at - 1);
    CHECK(two.size() == 2);
    CHECK(two[0].text.find("3X-UI 流量日报") != std::string::npos);
    CHECK(two[1].text.find("香港-01") != std::string::npos);
    for (const ReportPart& p : two) {
        CHECK(utf16_length(p.text) <= fits_at - 1);
        CHECK(p.part_count == 2);
        CHECK(balanced_html(p.text));
    }

    // Deterministic: identical input produces identical output every time.
    const std::vector<ReportPart> again = build_report_parts(r, fits_at);
    CHECK(again.size() == one.size());
    for (std::size_t i = 0; i < one.size(); ++i) {
        CHECK(one[i].text == again[i].text);
        CHECK(one[i].part_index == again[i].part_index);
        CHECK(one[i].part_count == again[i].part_count);
    }
}

TEST_MAIN()
