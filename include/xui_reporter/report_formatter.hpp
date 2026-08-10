#pragma once

#include "xui_reporter/database.hpp"          // ServerSnapshot
#include "xui_reporter/delta_calculator.hpp"  // DeltaStatus, BaselineStatus, checked_add
#include "xui_reporter/http_client.hpp"       // ErrorCategory
#include "xui_reporter/models.hpp"            // ServerTraffic, InboundTraffic, ClientTraffic

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace xui {

// ---------------------------------------------------------------------------
// Presentation primitives (CLAUDE.md 3.6, 3.7)
// ---------------------------------------------------------------------------

// IEC binary-unit byte formatting. Values < 1024 render as an integer byte
// count ("0 B", "1023 B"); larger values render with two decimals in the
// largest IEC unit that fits (B .. PiB). This is display-only: the stored and
// computed byte values are never altered by formatting, and all aggregation
// happens in integer arithmetic (checked_add) before a value ever reaches a
// formatter.
std::string format_bytes(std::uint64_t bytes);

// HTML-escape untrusted text for Telegram HTML parse mode. Escapes the five
// characters that can affect HTML parsing or attribute values: & < > " '.
// Quote-safe: the result is safe even if a future template places it inside
// an attribute. All other bytes (including UTF-8) pass through untouched.
std::string html_escape(std::string_view text);

// Length of `text` in UTF-16 code units, surrogate-aware: BMP characters
// count one unit, astral characters (e.g. emoji, most CJK supplement chars)
// count two, and invalid bytes count one. Telegram's message-length limit is
// conservatively bounded by this measure (it is an upper bound for both a
// code-point count and a UTF-16-unit count).
std::size_t utf16_length(std::string_view text);

// Split `text` into chunks, each at most `max_units` UTF-16 units long. Cuts
// only at UTF-8 codepoint boundaries and never inside an HTML entity, so
// every chunk is valid UTF-8 and contains no dangling '&' or partial entity
// (CLAUDE.md 2.5 "不得在 UTF-8 多字节字符中间截断"). Content is preserved
// exactly across the chunks. Returns at least one chunk. Throws
// std::invalid_argument when `max_units` cannot hold the next atomic unit (a
// single UTF-8 codepoint or a complete HTML entity): emitting it would exceed
// the limit, so the caller must fail clearly rather than produce an
// over-limit or corrupted chunk.
std::vector<std::string> split_utf8(std::string_view text, std::size_t max_units);

// User-facing N/A label for a delta status; "" for DeltaStatus::normal.
std::string delta_label(DeltaStatus status);

// Display abbreviation for a timezone name (Asia/Shanghai -> CST, UTC -> UTC);
// any other name is echoed back unchanged.
std::string timezone_abbrev(std::string_view timezone);

// ---------------------------------------------------------------------------
// Display model (VPS -> inbound -> client) built from collected traffic plus
// the immediately previous Asia/Shanghai 08:00 baseline.
// ---------------------------------------------------------------------------

struct ReportCounter {
    std::uint64_t up = 0;
    std::uint64_t down = 0;
    std::uint64_t total = 0;
};

struct ReportEntity {
    std::string name;               // email, or a stable fallback when empty
    bool enabled = true;
    bool name_fallback = false;     // true when name is a fallback (missing email)
    ReportCounter cumulative;
    DeltaStatus delta_status = DeltaStatus::no_baseline;
    ReportCounter delta;
};

struct ReportInbound {
    std::int64_t inbound_id = 0;
    std::string name;               // remark, or "Inbound #<id>" fallback
    bool enabled = true;
    ReportCounter cumulative;
    DeltaStatus delta_status = DeltaStatus::no_baseline;
    ReportCounter delta;
    std::vector<ReportEntity> clients;
};

struct ReportServer {
    std::string server_id;
    std::string server_name;
    bool collected = false;         // false -> shown only in the failure summary
    ErrorCategory failure_category = ErrorCategory::unknown_error;
    std::string failure_message;    // sanitized, short
    int http_status = 0;
    ReportCounter cumulative;       // aggregated from inbounds with checked_add
    DeltaStatus delta_status = DeltaStatus::no_baseline;
    ReportCounter delta;
    std::vector<ReportInbound> inbounds;
};

struct ReportData {
    std::string report_date;        // Asia/Shanghai date YYYY-MM-DD
    std::string timezone;
    std::vector<ReportServer> servers;
    int success_count = 0;
    int failure_count = 0;
};

// Previous-day baseline of one server, supplied by the caller (task 5 derives
// `status` from the previous-day run and per-server status records).
struct ServerBaseline {
    BaselineStatus status = BaselineStatus::no_previous_run;
    std::optional<ServerSnapshot> snapshot;  // present only when status == available
};

struct ServerReportInput {
    ServerTraffic traffic;
    ServerBaseline baseline;
};

struct ServerFailure {
    std::string server_id;
    std::string server_name;
    ErrorCategory category = ErrorCategory::unknown_error;
    std::string message;            // short, sanitized; empty -> category fallback
    int http_status = 0;
};

// Combine collected traffic with each server's previous-day baseline into the
// display model: checked-add aggregates, per-entity delta statuses and
// user-facing reasons, and name fallbacks. Failed servers are appended with
// collected=false so the renderer can surface them in the failure summary.
// Never throws.
ReportData build_report(const std::string& report_date,
                        const std::string& timezone,
                        const std::vector<ServerReportInput>& collected,
                        const std::vector<ServerFailure>& failures);

// One deterministic Telegram message part.
struct ReportPart {
    std::string text;
    std::size_t part_index = 1;     // 1-based
    std::size_t part_count = 1;
};

// Rendering primitives (also used by build_report_parts). All returned text is
// HTML-escaped and UTF-8 valid.
std::string render_report_header(const ReportData& report);   // title + time + period + summary
std::string render_report_header_compact(const ReportData& report);  // title + summary only
std::string render_server_block(const ReportServer& server);  // full VPS->inbound->client block
std::string render_server_context(const ReportServer& server);  // compact VPS header for split parts
std::string render_failure_summary(const ReportData& report);   // "" when no failures

// Deterministic semantic splitting of a report into Telegram message parts,
// each at most `max_chars` UTF-16 units (CLAUDE.md 2.5, 3.7, 9.4). Whole
// server blocks are packed first; a server too large for one part is expanded
// to per-inbound blocks, then per-client blocks; a block that is still
// indivisible is cut only at UTF-8/entity-safe boundaries. Every part carries
// a context line with the date, an HTML-escaped name, and deterministic part
// numbering (part i of n), and every part stays within `max_chars` — body
// budgets are reserved by the escaped UTF-16 length of the part's context
// name, not by raw bytes. When the full verbose header does not fit, a
// deterministic compact header/context variant is used. A server whose escaped
// name leaves too little room for content is never dropped: its per-part
// context name becomes a deterministic, HTML-safe abbreviation (recognizable
// prefix + ellipsis + stable server id or hash) while its body is still split
// semantically; if even that cannot fit (only below the validated minimum) the
// server degrades to a concise identity/status block under the header context.
// Failed servers are rendered as per-failure semantic blocks with the same
// bounded-identity rules, the "失败节点：" heading on the first block, and the
// success/failure counts kept in the header part only — no unsized block is
// ever emitted. Throws std::invalid_argument when `max_chars` is too small to
// hold a minimal context line plus the compact header or when a single atomic
// unit cannot fit a part; it never emits an over-limit part.
std::vector<ReportPart> build_report_parts(const ReportData& report, std::size_t max_chars);

}  // namespace xui
