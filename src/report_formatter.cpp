// Report rendering and deterministic splitting (CLAUDE.md 3.6, 3.7, 2.5):
// IEC byte formatting, quote-safe HTML escaping, surrogate-aware length
// measurement, UTF-8/entity-safe splitting, checked-add aggregation, and the
// VPS -> inbound -> client display model with cumulative and daily values at
// every level.

#include "xui_reporter/report_formatter.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace xui {

namespace {

constexpr std::uint64_t kKiB = 1024ULL;

// (rem * 100) / 1024 rounded to the nearest integer in [0, 100].
std::uint64_t frac2_of(std::uint64_t rem) {
    return (rem * 100ULL + 512ULL) / kKiB;
}

// "intpart.frac2" with frac2 zero-padded to two digits; no floats, no locales.
std::string fixed2(std::uint64_t int_part, std::uint64_t frac2) {
    std::string s = std::to_string(int_part);
    s += '.';
    s += static_cast<char>('0' + frac2 / 10);
    s += static_cast<char>('0' + frac2 % 10);
    return s;
}

std::string state_label(bool enabled) {
    return enabled ? "启用" : "停用";
}

std::string server_cum_line(const ReportCounter& c) {
    return "累计：↑ " + format_bytes(c.up) + "  ↓ " + format_bytes(c.down) +
           "  ∑ " + format_bytes(c.total);
}

std::string server_delta_line(const ReportCounter& d, DeltaStatus st) {
    if (st != DeltaStatus::normal) {
        return "日增：" + delta_label(st);
    }
    return "日增：↑ " + format_bytes(d.up) + "    ↓ " + format_bytes(d.down) +
           "    ∑ " + format_bytes(d.total);
}

std::string entity_cum_line(const ReportCounter& c) {
    return "累计：↑ " + format_bytes(c.up) + " / ↓ " + format_bytes(c.down) +
           " / ∑ " + format_bytes(c.total);
}

std::string entity_delta_line(const ReportCounter& d, DeltaStatus st) {
    if (st != DeltaStatus::normal) {
        return "日增：" + delta_label(st);
    }
    return "日增：↑ " + format_bytes(d.up) + " / ↓ " + format_bytes(d.down) +
           " / ∑ " + format_bytes(d.total);
}

// Tree prefix: `first` prefixes the node's own first line (branch glyph
// included); `cont` prefixes every continuation line.
struct Prefix {
    std::string first;
    std::string cont;
};

std::string render_client_block(const ReportEntity& cl, const Prefix& p) {
    std::string out;
    out += p.first + html_escape(cl.name) + "\n";
    out += p.cont + "状态：" + state_label(cl.enabled) + "\n";
    out += p.cont + entity_cum_line(cl.cumulative) + "\n";
    out += p.cont + entity_delta_line(cl.delta, cl.delta_status);
    return out;
}

std::string render_inbound_block(const ReportInbound& in, const Prefix& p) {
    std::string out;
    out += p.first + "入站：" + html_escape(in.name) + "\n";
    out += p.cont + "状态：" + state_label(in.enabled) + "\n";
    out += p.cont + entity_cum_line(in.cumulative) + "\n";
    out += p.cont + entity_delta_line(in.delta, in.delta_status);
    const std::size_t n = in.clients.size();
    for (std::size_t j = 0; j < n; ++j) {
        const bool last = (j + 1 == n);
        out += "\n";
        out += render_client_block(in.clients[j],
                                   Prefix{p.cont + (last ? "└─ " : "├─ "),
                                          p.cont + (last ? "    " : "│   ")});
    }
    return out;
}

// Flat, position-independent inbound block used when a VPS must be split by
// inbound across several parts.
std::string render_inbound_standalone(const ReportInbound& in) {
    std::string out;
    out += "▶ 入站：" + html_escape(in.name) + "\n";
    out += "  状态：" + state_label(in.enabled) + "\n";
    out += "  " + entity_cum_line(in.cumulative) + "\n";
    out += "  " + entity_delta_line(in.delta, in.delta_status);
    for (const ReportEntity& cl : in.clients) {
        out += "\n" + render_client_block(cl, Prefix{"  • ", "    "});
    }
    return out;
}

// Compact inbound header used when an inbound must be split by client.
std::string render_inbound_header(const ReportInbound& in) {
    std::string out;
    out += "▶ 入站：" + html_escape(in.name) + "\n";
    out += "  状态：" + state_label(in.enabled) + "\n";
    out += "  " + entity_cum_line(in.cumulative) + "\n";
    out += "  " + entity_delta_line(in.delta, in.delta_status);
    return out;
}

// One self-contained splittable unit plus the name used for its per-part
// context line.
struct Block {
    std::string text;
    std::string context_name;
};

// Context-name abbreviation cap for per-part context lines (prefix + ellipsis
// + stable suffix). Chosen so that, at the validated message_max_chars
// minimum (kMinMessageChars, see config.hpp), the abbreviation leaves room for
// content beside the context line.
constexpr std::size_t kMaxNameUnits = 48;

// Body-identity cap for a failure entry (the line shown for one failed
// server): wider than the context cap so a recognizable identity still reads
// on the line, yet bounded so the line never blows past a part budget.
constexpr std::size_t kMaxBodyNameUnits = 64;

// Minimum content budget a part must have after reserving its context line
// (the widest HTML entity html_escape can produce is 6 UTF-16 units, so an
// atomic unit can always fit from here on). Below this the server degrades to
// a concise identity/status block instead of risking an uncuttable split.
constexpr std::size_t kMinContentUnits = 8;

// Stable non-cryptographic 8-hex hash of `text`, used only as a context-name
// suffix when no stable server id is available.
std::string name_hash(std::string_view text) {
    std::uint64_t h = 1469598103934665603ULL;
    for (const unsigned char c : text) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    char buf[9];
    std::snprintf(buf, sizeof(buf), "%08x", static_cast<unsigned int>(h & 0xFFFFFFFFu));
    return std::string(buf);
}

// First `max_units` UTF-16 units of `text`, stopping only at UTF-8 codepoint
// boundaries and never inside an HTML entity (a complete entity is atomic).
// `text` must already be HTML-escaped so the result stays Telegram-valid HTML.
std::string take_prefix(std::string_view text, std::size_t max_units) {
    std::string out;
    std::size_t units = 0;
    std::size_t i = 0;
    const std::size_t n = text.size();
    while (i < n && units < max_units) {
        std::size_t len;
        std::size_t cp_units;
        if (text[i] == '&') {
            const std::size_t semi = text.find(';', i + 1);
            if (semi != std::string_view::npos) {
                len = semi + 1 - i;
                cp_units = utf16_length(text.substr(i, len));
            } else {
                len = 1;
                cp_units = 1;
            }
        } else {
            const unsigned char c = static_cast<unsigned char>(text[i]);
            if (c < 0x80) {
                len = 1;
                cp_units = 1;
            } else if ((c >> 5) == 0x06 && i + 2 <= n &&
                       (static_cast<unsigned char>(text[i + 1]) & 0xC0) == 0x80) {
                len = 2;
                cp_units = 1;
            } else if ((c >> 4) == 0x0E && i + 3 <= n &&
                       (static_cast<unsigned char>(text[i + 1]) & 0xC0) == 0x80 &&
                       (static_cast<unsigned char>(text[i + 2]) & 0xC0) == 0x80) {
                len = 3;
                cp_units = 1;
            } else if ((c >> 3) == 0x1E && i + 4 <= n &&
                       (static_cast<unsigned char>(text[i + 1]) & 0xC0) == 0x80 &&
                       (static_cast<unsigned char>(text[i + 2]) & 0xC0) == 0x80 &&
                       (static_cast<unsigned char>(text[i + 3]) & 0xC0) == 0x80) {
                len = 4;
                cp_units = 2;
            } else {
                len = 1;  // invalid byte: cut before/after it only
                cp_units = 1;
            }
        }
        if (units + cp_units > max_units) {
            break;
        }
        out.append(text.substr(i, len));
        units += cp_units;
        i += len;
    }
    return out;
}

// Deterministic, HTML-safe bounded abbreviation of an already-escaped context
// name for per-part context lines: a recognizable prefix of the escaped name,
// an ellipsis, and a stable suffix (the escaped server id when available,
// otherwise an 8-hex hash of the name). Never exceeds `max_units` UTF-16
// units, never cuts a UTF-8 codepoint or an HTML entity, and is a pure
// function of its inputs, so split results are reproducible across runs.
std::string bounded_name(std::string_view escaped_name, std::string_view escaped_id,
                         std::size_t max_units) {
    if (max_units == 0) {
        return "…";
    }
    if (utf16_length(escaped_name) <= max_units) {
        return std::string(escaped_name);
    }
    const std::string hash = name_hash(escaped_name);  // 8 units
    const std::size_t id_units = utf16_length(escaped_id);
    std::string suffix = (id_units == 0) ? hash : std::string(escaped_id);
    std::size_t suffix_units = (id_units == 0) ? 8 : id_units;
    // The ellipsis costs 1 unit; shrink the suffix if it would overflow.
    const std::size_t avail = max_units - 1;
    if (suffix_units > avail) {
        suffix = take_prefix(suffix, avail);
        suffix_units = avail;
    }
    const std::size_t prefix_units = max_units - 1 - suffix_units;
    return take_prefix(escaped_name, prefix_units) + "…" + suffix;
}

// Expand a server into granular blocks, each of which fits a fresh part after
// the context line (block length <= body_cap, where body_cap already reserves
// the escaped UTF-16 context length). `context_name` is the escaped name used
// for every block's per-part context line. Whole-server first; oversized
// servers fall back to per-inbound, then per-client, then a UTF-8/entity-safe
// cut of a single still-indivisible block. A successful server with no
// inbounds still yields its status/summary block, cut at atomic-unit
// boundaries if needed, so it can never vanish from the report. Every returned
// block is <= body_cap; a block that cannot even be cut at an atomic-unit
// boundary makes split_utf8 throw, and that failure propagates to the caller
// rather than emitting an over-limit part.
std::vector<Block> granular_blocks(const ReportServer& server,
                                   const std::string& context_name,
                                   std::size_t body_cap) {
    std::vector<Block> blocks;

    const std::string full = render_server_block(server);
    if (utf16_length(full) <= body_cap) {
        blocks.push_back({full, context_name});
        return blocks;
    }

    const std::string ctx = render_server_context(server);
    if (server.inbounds.empty()) {
        // No inbounds to split by: cut the VPS status/summary block itself so a
        // successful zero-inbound server still appears in the report.
        for (const std::string& chunk : split_utf8(ctx, body_cap)) {
            blocks.push_back({chunk, context_name});
        }
        return blocks;
    }
    for (const ReportInbound& in : server.inbounds) {
        const std::string ib = ctx + "\n\n" + render_inbound_standalone(in);
        if (utf16_length(ib) <= body_cap) {
            blocks.push_back({ib, context_name});
            continue;
        }
        const std::string ih = ctx + "\n\n" + render_inbound_header(in);
        if (in.clients.empty()) {
            // No clients to split by; cut the inbound header block itself.
            for (const std::string& chunk : split_utf8(ih, body_cap)) {
                blocks.push_back({chunk, context_name});
            }
            continue;
        }
        for (const ReportEntity& cl : in.clients) {
            const std::string cb = ih + "\n\n" + render_client_block(cl, Prefix{"  • ", "    "});
            if (utf16_length(cb) <= body_cap) {
                blocks.push_back({cb, context_name});
                continue;
            }
            for (const std::string& chunk : split_utf8(cb, body_cap)) {
                blocks.push_back({chunk, context_name});
            }
        }
    }
    return blocks;
}

int severity(DeltaStatus s) {
    switch (s) {
        case DeltaStatus::normal:
            return 0;
        case DeltaStatus::no_baseline:
            return 1;
        case DeltaStatus::non_continuous:
            return 2;
        case DeltaStatus::new_entity:
            return 3;
        case DeltaStatus::missing_baseline:
            return 4;
        case DeltaStatus::rollback:
            return 5;
    }
    return 0;
}

DeltaStatus baseline_to_delta(BaselineStatus b) {
    switch (b) {
        case BaselineStatus::available:
            return DeltaStatus::normal;
        case BaselineStatus::no_previous_run:
            return DeltaStatus::no_baseline;
        case BaselineStatus::previous_server_failed:
            return DeltaStatus::missing_baseline;
        case BaselineStatus::non_continuous:
            return DeltaStatus::non_continuous;
    }
    return DeltaStatus::no_baseline;
}

const SnapshotRecord* find_inbound(const ServerSnapshot& base, std::int64_t id) {
    for (const SnapshotRecord& r : base.entities) {
        if (r.entity_type == "inbound" && r.inbound_id == id) {
            return &r;
        }
    }
    return nullptr;
}

const SnapshotRecord* find_client(const ServerSnapshot& base, std::int64_t in_id,
                                  const std::string& email) {
    for (const SnapshotRecord& r : base.entities) {
        if (r.entity_type == "client" && r.inbound_id == in_id && r.client_email == email) {
            return &r;
        }
    }
    return nullptr;
}

TrafficCounter counter_of(const SnapshotRecord& r) {
    return {r.up_bytes, r.down_bytes, r.total_bytes};
}

}  // namespace

std::string format_bytes(std::uint64_t bytes) {
    static const std::array<const char*, 6> kUnits = {"B", "KiB", "MiB", "GiB", "TiB", "PiB"};
    std::uint64_t value = bytes;
    std::uint64_t rem = 0;
    std::size_t unit = 0;
    while (unit + 1 < kUnits.size() && value >= kKiB) {
        rem = value % kKiB;
        value /= kKiB;
        ++unit;
    }
    if (unit == 0) {
        return std::to_string(value) + " B";
    }
    std::uint64_t frac2 = frac2_of(rem);
    if (frac2 >= 100) {
        frac2 -= 100;
        ++value;
    }
    return fixed2(value, frac2) + " " + kUnits[unit];
}

std::string html_escape(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 16);
    for (const unsigned char c : text) {
        switch (c) {
            case '&':
                out += "&amp;";
                break;
            case '<':
                out += "&lt;";
                break;
            case '>':
                out += "&gt;";
                break;
            case '"':
                out += "&quot;";
                break;
            case '\'':
                out += "&#39;";
                break;
            default:
                out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

std::size_t utf16_length(std::string_view text) {
    std::size_t units = 0;
    const std::size_t n = text.size();
    for (std::size_t i = 0; i < n;) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c < 0x80) {
            units += 1;
            i += 1;
        } else if ((c >> 5) == 0x06 && i + 2 <= n &&
                   (static_cast<unsigned char>(text[i + 1]) & 0xC0) == 0x80) {
            units += 1;
            i += 2;
        } else if ((c >> 4) == 0x0E && i + 3 <= n &&
                   (static_cast<unsigned char>(text[i + 1]) & 0xC0) == 0x80 &&
                   (static_cast<unsigned char>(text[i + 2]) & 0xC0) == 0x80) {
            units += 1;
            i += 3;
        } else if ((c >> 3) == 0x1E && i + 4 <= n &&
                   (static_cast<unsigned char>(text[i + 1]) & 0xC0) == 0x80 &&
                   (static_cast<unsigned char>(text[i + 2]) & 0xC0) == 0x80 &&
                   (static_cast<unsigned char>(text[i + 3]) & 0xC0) == 0x80) {
            units += 2;  // one astral code point == two UTF-16 units
            i += 4;
        } else {
            units += 1;  // invalid byte or truncated sequence
            i += 1;
        }
    }
    return units;
}

namespace {

// If `cut` falls inside an HTML entity (between an '&' and its ';'), move it
// back to just before the '&' so a chunk never ends with a dangling '&' or a
// partial entity. `cut` is always a UTF-8 codepoint boundary on entry.
std::size_t adjust_for_entity(std::string_view text, std::size_t cut) {
    if (cut == 0) {
        return cut;
    }
    const std::size_t amp = text.rfind('&', cut - 1);
    if (amp == std::string_view::npos || amp >= cut) {
        return cut;
    }
    const std::size_t semi = text.find(';', amp + 1);
    if (semi != std::string_view::npos && semi < cut) {
        return cut;  // the entity terminated before the cut
    }
    return amp;  // the cut is inside the entity
}

}  // namespace

std::vector<std::string> split_utf8(std::string_view text, std::size_t max_units) {
    if (text.empty()) {
        return std::vector<std::string>{std::string()};
    }
    if (max_units == 0) {
        throw std::invalid_argument("split_utf8: max_units must be >= 1");
    }
    std::vector<std::string> out;
    const std::size_t n = text.size();
    std::size_t start = 0;
    while (start < n) {
        std::size_t cut = start;
        std::size_t units = 0;
        while (cut < n) {
            const unsigned char c = static_cast<unsigned char>(text[cut]);
            std::size_t len;
            std::size_t cp_units;
            if (c < 0x80) {
                len = 1;
                cp_units = 1;
            } else if ((c >> 5) == 0x06 && cut + 2 <= n &&
                       (static_cast<unsigned char>(text[cut + 1]) & 0xC0) == 0x80) {
                len = 2;
                cp_units = 1;
            } else if ((c >> 4) == 0x0E && cut + 3 <= n &&
                       (static_cast<unsigned char>(text[cut + 1]) & 0xC0) == 0x80 &&
                       (static_cast<unsigned char>(text[cut + 2]) & 0xC0) == 0x80) {
                len = 3;
                cp_units = 1;
            } else if ((c >> 3) == 0x1E && cut + 4 <= n &&
                       (static_cast<unsigned char>(text[cut + 1]) & 0xC0) == 0x80 &&
                       (static_cast<unsigned char>(text[cut + 2]) & 0xC0) == 0x80 &&
                       (static_cast<unsigned char>(text[cut + 3]) & 0xC0) == 0x80) {
                len = 4;
                cp_units = 2;
            } else {
                len = 1;  // invalid byte: cut before/after it only
                cp_units = 1;
            }
            if (units + cp_units > max_units) {
                break;
            }
            units += cp_units;
            cut += len;
        }
        cut = adjust_for_entity(text, cut);
        if (cut <= start) {
            // The next atomic unit (one UTF-8 codepoint or one complete HTML
            // entity) does not fit in max_units. Emitting it over the limit or
            // splitting inside it would corrupt the chunk, so fail clearly.
            throw std::invalid_argument(
                "split_utf8: max_units is too small for the next UTF-8 codepoint or HTML entity");
        }
        out.push_back(std::string(text.substr(start, cut - start)));
        start = cut;
    }
    return out;
}

std::string delta_label(DeltaStatus status) {
    switch (status) {
        case DeltaStatus::normal:
            return "";
        case DeltaStatus::no_baseline:
            return "N/A（无历史基线）";
        case DeltaStatus::new_entity:
            return "N/A（新增实体，无历史基线）";
        case DeltaStatus::missing_baseline:
            return "N/A（昨日采集失败或缺少连续基线）";
        case DeltaStatus::non_continuous:
            return "N/A（非连续基线）";
        case DeltaStatus::rollback:
            return "N/A（计数器回退）";
    }
    return "";
}

std::string timezone_abbrev(std::string_view timezone) {
    if (timezone == "Asia/Shanghai") {
        return "CST";
    }
    if (timezone == "UTC") {
        return "UTC";
    }
    return std::string(timezone);
}

ReportData build_report(const std::string& report_date, const std::string& timezone,
                        const std::vector<ServerReportInput>& collected,
                        const std::vector<ServerFailure>& failures) {
    ReportData r;
    r.report_date = report_date;
    r.timezone = timezone;
    r.servers.reserve(collected.size() + failures.size());

    for (const ServerReportInput& in : collected) {
        ReportServer s;
        s.server_id = in.traffic.server_id;
        s.server_name = in.traffic.server_name;
        s.collected = true;
        s.inbounds.reserve(in.traffic.inbounds.size());

        ReportCounter agg;
        ReportCounter delta_agg;
        bool all_normal = true;
        DeltaStatus worst_st = DeltaStatus::normal;

        for (const InboundTraffic& inv : in.traffic.inbounds) {
            ReportInbound ri;
            ri.inbound_id = inv.inbound_id;
            ri.name = inv.remark;
            if (ri.name.empty()) {
                ri.name = "Inbound #" + std::to_string(inv.inbound_id);
            }
            ri.enabled = inv.enabled;
            ri.cumulative = {inv.traffic.up, inv.traffic.down, inv.traffic.total};

            agg.up = checked_add(agg.up, inv.traffic.up).value;
            agg.down = checked_add(agg.down, inv.traffic.down).value;
            agg.total = checked_add(agg.total, inv.traffic.total).value;

            std::optional<TrafficCounter> prev;
            if (in.baseline.status == BaselineStatus::available && in.baseline.snapshot) {
                if (const SnapshotRecord* rec = find_inbound(*in.baseline.snapshot, inv.inbound_id)) {
                    prev = counter_of(*rec);
                }
            }
            const DeltaResult d = calculate_delta(inv.traffic, prev, in.baseline.status);
            ri.delta_status = d.status;
            ri.delta = {d.up_delta, d.down_delta, d.total_delta};

            std::size_t ci = 0;
            for (const ClientTraffic& cl : inv.clients) {
                ++ci;
                ReportEntity re;
                re.enabled = cl.enabled;
                re.cumulative = {cl.traffic.up, cl.traffic.down, cl.traffic.total};
                if (cl.email.empty()) {
                    re.name = "Client #" + std::to_string(ci);
                    re.name_fallback = true;
                } else {
                    re.name = cl.email;
                }

                std::optional<TrafficCounter> prevc;
                if (in.baseline.status == BaselineStatus::available && in.baseline.snapshot) {
                    if (const SnapshotRecord* rec = find_client(*in.baseline.snapshot,
                                                                inv.inbound_id, cl.email)) {
                        prevc = counter_of(*rec);
                    }
                }
                const DeltaResult dc =
                    calculate_delta({cl.traffic.up, cl.traffic.down, cl.traffic.total}, prevc,
                                    in.baseline.status);
                re.delta_status = dc.status;
                re.delta = {dc.up_delta, dc.down_delta, dc.total_delta};
                ri.clients.push_back(std::move(re));
            }

            if (d.status == DeltaStatus::normal) {
                delta_agg.up = checked_add(delta_agg.up, d.up_delta).value;
                delta_agg.down = checked_add(delta_agg.down, d.down_delta).value;
                delta_agg.total = checked_add(delta_agg.total, d.total_delta).value;
            } else {
                all_normal = false;
                if (severity(d.status) > severity(worst_st)) {
                    worst_st = d.status;
                }
            }
            s.inbounds.push_back(std::move(ri));
        }

        s.cumulative = agg;
        if (s.inbounds.empty()) {
            s.delta_status = baseline_to_delta(in.baseline.status);
            s.delta = {};
        } else if (all_normal) {
            s.delta_status = DeltaStatus::normal;
            s.delta = delta_agg;
        } else {
            s.delta_status = worst_st;
            s.delta = {};
        }
        r.servers.push_back(std::move(s));
    }

    for (const ServerFailure& f : failures) {
        ReportServer s;
        s.server_id = f.server_id;
        s.server_name = f.server_name.empty() ? f.server_id : f.server_name;
        s.collected = false;
        s.failure_category = f.category;
        s.failure_message = f.message;
        s.http_status = f.http_status;
        r.servers.push_back(std::move(s));
    }

    r.success_count = static_cast<int>(collected.size());
    r.failure_count = static_cast<int>(failures.size());
    return r;
}

std::string render_report_header(const ReportData& report) {
    std::string prev = report.report_date;
    try {
        prev = previous_report_date(report.report_date);
    } catch (const std::invalid_argument&) {
        // Malformed date input: keep the report date as a readable fallback.
    }
    std::string out;
    out += "📊 3X-UI 流量日报\n";
    out += "统计时间：" + html_escape(report.report_date) + " 08:00 " +
           html_escape(timezone_abbrev(report.timezone)) + "\n";
    out += "周期：" + html_escape(prev) + " 08:00 ～ " + html_escape(report.report_date) +
           " 08:00\n\n";
    out += "✅ 成功：" + std::to_string(report.success_count) + "\n";
    out += "❌ 失败：" + std::to_string(report.failure_count);
    return out;
}

// Title + success/failure summary only. Used when the full verbose header
// (which carries the time and period lines) does not fit `message_max_chars`
// together with a per-part context line; the date context moves to each part's
// context line instead.
std::string render_report_header_compact(const ReportData& report) {
    std::string out;
    out += "📊 3X-UI 流量日报\n";
    out += "✅ 成功：" + std::to_string(report.success_count) + "\n";
    out += "❌ 失败：" + std::to_string(report.failure_count);
    return out;
}

std::string render_server_block(const ReportServer& s) {
    std::string out;
    out += "🖥 " + html_escape(s.server_name) + "\n";
    out += "状态：采集成功\n";
    out += server_cum_line(s.cumulative) + "\n";
    out += server_delta_line(s.delta, s.delta_status);
    const std::size_t n = s.inbounds.size();
    for (std::size_t i = 0; i < n; ++i) {
        const bool last = (i + 1 == n);
        out += "\n";
        out += render_inbound_block(s.inbounds[i],
                                    Prefix{last ? "└─ " : "├─ ", last ? "    " : "│   "});
    }
    return out;
}

std::string render_server_context(const ReportServer& s) {
    std::string out;
    out += "🖥 " + html_escape(s.server_name) + "\n";
    out += "状态：采集成功\n";
    out += server_cum_line(s.cumulative) + "\n";
    out += server_delta_line(s.delta, s.delta_status);
    return out;
}

std::string render_failure_summary(const ReportData& report) {
    std::vector<const ReportServer*> fails;
    for (const ReportServer& s : report.servers) {
        if (!s.collected) {
            fails.push_back(&s);
        }
    }
    if (fails.empty()) {
        return "";
    }
    std::string out = "失败节点：";
    bool first = true;
    for (const ReportServer* f : fails) {
        const std::string msg = f->failure_message.empty()
                                    ? error_category_name(f->failure_category)
                                    : f->failure_message;
        const std::string name = f->server_name.empty() ? f->server_id : f->server_name;
        if (!first) {
            out += "\n";
        }
        out += "- " + html_escape(name) + "：" + html_escape(msg);
        first = false;
    }
    return out;
}

std::vector<ReportPart> build_report_parts(const ReportData& report, std::size_t max_chars) {
    // Part-count bound: part numbers are rendered with at most kDigits digits
    // each, which reserves a fixed amount of context space below.
    constexpr std::size_t kDigits = 6;

    // Upper bound (in UTF-16 units) of a context line for the given escaped
    // name, assuming the worst case of kDigits-digit part numbers:
    //   full:    "📊 <date> 08:00 · <name> · 分片 <i>/<n>"
    //   compact: "📊 <date> <name> 分片 <i>/<n>"
    // The real (much smaller) part numbers always fit within this bound.
    const auto context_upper = [](const std::string& escaped_name, bool compact) {
        const std::size_t prefix = compact ? (3 + 10 + 1 + 4)  // "📊 " + date + " " + " 分片 "
                                           : (3 + 10 + 9 + 6);  // "📊 " + date + " 08:00 · " + " · 分片 "
        return prefix + utf16_length(escaped_name) + kDigits + 1 + kDigits;
    };

    const std::string header_name = "汇总";
    const std::string header_name_escaped = html_escape(header_name);

    // Deterministically choose the context/header mode so the header part
    // always fits. Prefer the full verbose header; fall back to the compact
    // header (title + summary, date moves into the context line); if neither
    // fits, fail clearly instead of emitting an over-limit part.
    const std::size_t full_header_len = utf16_length(render_report_header(report));
    const std::size_t compact_header_len = utf16_length(render_report_header_compact(report));
    bool compact = false;
    if (full_header_len + 2 + context_upper(header_name_escaped, false) <= max_chars) {
        compact = false;
    } else if (compact_header_len + 2 + context_upper(header_name_escaped, true) <= max_chars) {
        compact = true;
    } else {
        throw std::invalid_argument(
            "build_report_parts: message_max_chars is too small to hold the report header "
            "and a per-part context line");
    }

    // Body budget for a part whose context names `escaped_name`: every part is
    // composed as context + "\n\n" + body, and the context is at most
    // context_upper, so a body of this size can never push a part over the
    // limit regardless of the final part count.
    const auto cap_of = [&](const std::string& escaped_name) -> std::size_t {
        const std::size_t upper = context_upper(escaped_name, compact);
        if (max_chars < upper + 3) {
            throw std::invalid_argument(
                "build_report_parts: message_max_chars is too small to hold the report "
                "context and any content");
        }
        return max_chars - upper - 2;
    };

    // Granular blocks for every collected server, each block pre-sized to fit
    // a fresh part named after its own server. A server whose escaped name
    // leaves too little room for content beside it gets a deterministic,
    // HTML-safe bounded abbreviation (recognizable prefix + ellipsis + stable
    // server id) for its per-part context name only; the body is still split
    // semantically. If even that cannot fit (only below the validated
    // minimum), the server degrades to a concise identity/status block under
    // the always-fitting header context instead of being dropped or aborting
    // the whole report; other servers still render normally.
    std::vector<Block> blocks;
    for (const ReportServer& s : report.servers) {
        if (!s.collected) {
            continue;
        }
        const std::string raw_name =
            s.server_name.empty() ? s.server_id : s.server_name;
        const std::string escaped = html_escape(raw_name);
        std::string ctx_name = escaped;
        std::size_t body_cap;
        if (max_chars < context_upper(escaped, compact) + kMinContentUnits + 2) {
            // Pathological / budget-edge name: abbreviate the per-part context
            // name only; the body is still split semantically.
            const std::string abbr =
                bounded_name(escaped, html_escape(s.server_id), kMaxNameUnits);
            if (max_chars < context_upper(abbr, compact) + kMinContentUnits + 2) {
                // Defensive: even the bounded abbreviation cannot fit (only
                // below the validated minimum). Attach a concise
                // identity/status block to the header context so the server is
                // never dropped and never fails the report.
                ctx_name = header_name_escaped;
                body_cap = max_chars - context_upper(ctx_name, compact) - 2;
                const std::string fb =
                    "🖥 " + abbr + "\n状态：采集成功\n内容过长，明细已省略";
                for (const std::string& chunk : split_utf8(fb, body_cap)) {
                    blocks.push_back({chunk, ctx_name});
                }
                continue;
            }
            ctx_name = abbr;
            body_cap = max_chars - context_upper(abbr, compact) - 2;
        } else {
            body_cap = max_chars - context_upper(escaped, compact) - 2;
        }
        const auto server_blocks = granular_blocks(s, ctx_name, body_cap);
        blocks.insert(blocks.end(), server_blocks.begin(), server_blocks.end());
    }
    // Per-failure semantic blocks: one block per failed server with its own
    // per-part context identity (bounded when the escaped name would not leave
    // room for content), the first carrying the "失败节点：" heading. The
    // success/failure counts live in the header part only, so they are never
    // duplicated. Every block is sized to fit a fresh part under its context
    // name and is entity-safe split if the line itself overflows; no unsized
    // block is ever emitted.
    bool first_failure = true;
    for (const ReportServer& s : report.servers) {
        if (s.collected) {
            continue;
        }
        const std::string raw_name =
            s.server_name.empty() ? s.server_id : s.server_name;
        const std::string escaped = html_escape(raw_name);
        const std::string escaped_id = html_escape(s.server_id);
        const std::string msg = s.failure_message.empty()
                                    ? error_category_name(s.failure_category)
                                    : s.failure_message;

        // Per-part context identity: the full escaped name when it fits,
        // otherwise the deterministic bounded abbreviation (recognizable
        // prefix + ellipsis + stable id/hash). Below the validated minimum even
        // that degrades to the header context while the body keeps the
        // abbreviated identity.
        std::string ctx_name = escaped;
        if (max_chars < context_upper(escaped, compact) + kMinContentUnits + 2) {
            ctx_name = bounded_name(escaped, escaped_id, kMaxNameUnits);
        }
        if (max_chars < context_upper(ctx_name, compact) + kMinContentUnits + 2) {
            ctx_name = header_name_escaped;
        }
        const std::size_t body_cap = max_chars - context_upper(ctx_name, compact) - 2;

        // Body identity: the full escaped name when it fits the body cap,
        // otherwise the bounded abbreviation.
        const std::string body_name = bounded_name(escaped, escaped_id, kMaxBodyNameUnits);
        const std::string line = (first_failure ? "失败节点：\n- " : "- ") + body_name + "：" +
                                 html_escape(msg);
        if (utf16_length(line) <= body_cap) {
            blocks.push_back({line, ctx_name});
        } else {
            for (const std::string& chunk : split_utf8(line, body_cap)) {
                blocks.push_back({chunk, ctx_name});
            }
        }
        first_failure = false;
    }

    // Pack blocks into parts. Part 1 is the header part: it absorbs any block
    // that fits its own budget, so the header is never split from the content
    // it can carry. Every later part packs only blocks from one server (under
    // that server's name), so a part never mixes VPSes except the header part.
    struct PartBuilder {
        std::string body;
        std::string name;
        bool is_header;
    };
    PartBuilder current{compact ? render_report_header_compact(report)
                                : render_report_header(report),
                        header_name_escaped, true};
    std::vector<PartBuilder> parts;
    const auto flush = [&]() {
        parts.push_back(std::move(current));
        current = PartBuilder{};
    };
    const auto fits = [](const std::string& body, const std::string& add, std::size_t cap) {
        return utf16_length(body) + 2 + utf16_length(add) <= cap;
    };

    for (const Block& b : blocks) {
        if (current.is_header) {
            if (fits(current.body, b.text, cap_of(header_name_escaped))) {
                current.body += "\n\n" + b.text;
            } else {
                flush();
                current.body = b.text;
                current.name = b.context_name;
                current.is_header = false;
            }
            continue;
        }
        if (b.context_name == current.name &&
            fits(current.body, b.text, cap_of(current.name))) {
            current.body += "\n\n" + b.text;
        } else {
            flush();
            current.body = b.text;
            current.name = b.context_name;
            current.is_header = false;
        }
    }
    flush();

    if (parts.size() >= 1000000) {
        throw std::invalid_argument(
            "build_report_parts: report would split into more than 999999 parts");
    }

    std::vector<ReportPart> result;
    result.reserve(parts.size());
    const std::size_t n = parts.size();
    for (std::size_t i = 0; i < n; ++i) {
        // Part names are already escaped (full names, abbreviations, and the
        // header name alike), so they embed directly into the context line.
        const std::string esc = parts[i].name.empty() ? header_name_escaped : parts[i].name;
        const std::string ctx =
            compact ? ("📊 " + html_escape(report.report_date) + " " + esc + " 分片 " +
                       std::to_string(i + 1) + "/" + std::to_string(n))
                    : ("📊 " + html_escape(report.report_date) + " 08:00 · " + esc + " · 分片 " +
                       std::to_string(i + 1) + "/" + std::to_string(n));
        result.push_back({ctx + "\n\n" + parts[i].body, i + 1, n});
    }
    return result;
}

}  // namespace xui
