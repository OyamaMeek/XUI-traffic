// Fixed-offset timezone math and deterministic content hashing
// (CLAUDE.md 2.3, 6.2). All references computed with an independent civil-date
// algorithm so a buggy timezone implementation cannot self-verify.

#include "test_harness.hpp"
#include "xui_reporter/time_utils.hpp"

#include <ctime>
#include <string>

namespace {

using xui::content_hash;
using xui::current_report_date;
using xui::iso8601_utc;
using xui::scheduled_at_for;
using xui::timezone_offset_minutes;

// days since 1970-01-01 (Howard Hinnant's civil algorithm), independent of
// timegm/mktime and of the host zone.
std::int64_t days_from_civil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

std::time_t utc_instant(int y, unsigned m, unsigned d, unsigned h = 0,
                        unsigned mi = 0, unsigned s = 0) {
    const std::int64_t days = days_from_civil(y, m, d);
    return static_cast<std::time_t>(days * 86400 + h * 3600 + mi * 60 + s);
}

}  // namespace

TEST_CASE(time_utils_offset_minutes) {
    CHECK(timezone_offset_minutes("Asia/Shanghai").has_value());
    CHECK(*timezone_offset_minutes("Asia/Shanghai") == 480);
    CHECK(timezone_offset_minutes("UTC").has_value());
    CHECK(*timezone_offset_minutes("UTC") == 0);
    CHECK(timezone_offset_minutes("Etc/UTC").has_value());
    CHECK(*timezone_offset_minutes("Etc/UTC") == 0);
    CHECK(!timezone_offset_minutes("America/New_York").has_value());
    CHECK(!timezone_offset_minutes("").has_value());
}

TEST_CASE(time_utils_report_date_utc) {
    CHECK(current_report_date(utc_instant(2026, 1, 10, 0, 0, 0), 0) == "2026-01-10");
    CHECK(current_report_date(utc_instant(2026, 1, 10, 23, 59, 59), 0) == "2026-01-10");
    CHECK(current_report_date(utc_instant(2026, 1, 11, 0, 0, 0), 0) == "2026-01-11");
}

TEST_CASE(time_utils_report_date_shanghai_offset) {
    // Shanghai = UTC+8: 07:59:59 UTC is 15:59:59 local (still the same day).
    CHECK(current_report_date(utc_instant(2026, 1, 9, 15, 59, 59), 480) == "2026-01-09");
    // 16:00 UTC is 00:00 local the next day.
    CHECK(current_report_date(utc_instant(2026, 1, 9, 16, 0, 0), 480) == "2026-01-10");
    // Exactly 08:00 local.
    CHECK(current_report_date(utc_instant(2026, 1, 10, 0, 0, 0), 480) == "2026-01-10");
}

TEST_CASE(time_utils_report_date_leap_day) {
    CHECK(current_report_date(utc_instant(2024, 2, 29, 23, 0, 0), 0) == "2024-02-29");
    CHECK(current_report_date(utc_instant(2024, 3, 1, 0, 0, 0), 0) == "2024-03-01");
    // Leap-year Feb 29 in Shanghai local time.
    CHECK(current_report_date(utc_instant(2024, 2, 28, 16, 0, 0), 480) == "2024-02-29");
}

TEST_CASE(time_utils_scheduled_at_is_0800_local) {
    // 08:00 Shanghai = 00:00 UTC.
    CHECK(scheduled_at_for("2026-01-10", 480) == utc_instant(2026, 1, 10, 0, 0, 0));
    // 08:00 UTC.
    CHECK(scheduled_at_for("2026-01-10", 0) == utc_instant(2026, 1, 10, 8, 0, 0));
    // Across a month and a year boundary.
    CHECK(scheduled_at_for("2026-02-01", 480) == utc_instant(2026, 2, 1, 0, 0, 0));
    CHECK(scheduled_at_for("2025-01-01", 480) == utc_instant(2025, 1, 1, 0, 0, 0));
}

TEST_CASE(time_utils_scheduled_at_round_trip) {
    for (const char* date : {"2026-01-10", "2026-12-31", "2024-02-29", "2024-02-28",
                             "2025-01-01", "2026-08-09"}) {
        CHECK(current_report_date(scheduled_at_for(date, 480), 480) == std::string(date));
    }
}

TEST_CASE(time_utils_iso8601_utc) {
    CHECK(iso8601_utc(utc_instant(2026, 1, 10, 0, 0, 0)) == "2026-01-10T00:00:00Z");
    CHECK(iso8601_utc(utc_instant(2026, 1, 10, 8, 30, 5)) == "2026-01-10T08:30:05Z");
}

TEST_CASE(time_utils_content_hash_deterministic) {
    CHECK(content_hash("hello") == content_hash("hello"));
    CHECK(content_hash("hello") != content_hash("world"));
    CHECK(content_hash("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    const std::string h = content_hash("📊 3X-UI 流量日报");
    CHECK(h.size() == 64);
    for (const char c : h) {
        CHECK((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
    }
}

TEST_CASE(time_utils_content_hash_sha256_standard_vectors) {
    CHECK(content_hash("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(content_hash("The quick brown fox jumps over the lazy dog") ==
          "d7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e592");
}

TEST_MAIN()
