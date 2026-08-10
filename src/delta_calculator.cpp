#include "xui_reporter/delta_calculator.hpp"

#include <cstdint>
#include <cstdio>
#include <optional>
#include <stdexcept>
#include <string>

namespace xui {

namespace {

// Days since 1970-01-01 from a civil (proleptic Gregorian) date, and the
// inverse. Howard Hinnant's well-tested algorithms, used so a "previous day"
// is computed exactly across month/year/leap boundaries for the Asia/Shanghai
// report date.
std::int64_t days_from_civil(int y, unsigned m, unsigned d) noexcept {
    y -= static_cast<int>(m <= 2);
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);                     // [0, 399]
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;           // [0, 365]
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;                    // [0, 146096]
    return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

void civil_from_days(std::int64_t z, int* y, unsigned* m, unsigned* d) noexcept {
    z += 719468;
    const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);                  // [0, 146096]
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;    // [0, 399]
    const std::int64_t yy = static_cast<std::int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);                  // [0, 365]
    const unsigned mp = (5 * doy + 2) / 153;                                       // [0, 11]
    const unsigned dd = doy - (153 * mp + 2) / 5 + 1;                              // [1, 31]
    const unsigned mm = mp < 10 ? mp + 3 : mp - 9;                                 // [1, 12]
    *y = static_cast<int>(yy + (mm <= 2));
    *m = mm;
    *d = dd;
}

// Parse a strict YYYY-MM-DD substring of digits [a,b] and validate by a
// civil round-trip (rejects 2026-02-30, 2026-13-01, etc.).
bool parse_date(const std::string& s, std::int64_t* days) {
    if (s.size() != 10 || s[4] != '-' || s[7] != '-') {
        return false;
    }
    auto digits = [&s](std::size_t a, std::size_t b) -> int {
        int v = 0;
        for (std::size_t i = a; i <= b; ++i) {
            const char c = s[i];
            if (c < '0' || c > '9') {
                return -1;
            }
            v = v * 10 + (c - '0');
        }
        return v;
    };
    const int y = digits(0, 3);
    const int m = digits(5, 6);
    const int d = digits(8, 9);
    if (y < 0 || m < 1 || m > 12 || d < 1 || d > 31) {
        return false;
    }
    const std::int64_t ds = days_from_civil(y, static_cast<unsigned>(m), static_cast<unsigned>(d));
    int y2 = 0;
    unsigned m2 = 0, d2 = 0;
    civil_from_days(ds, &y2, &m2, &d2);
    if (y2 != y || static_cast<int>(m2) != m || static_cast<int>(d2) != d) {
        return false;  // e.g. 2026-02-30 normalizes to a different civil date
    }
    *days = ds;
    return true;
}

}  // namespace

DeltaResult calculate_delta(const TrafficCounter& current,
                            const std::optional<TrafficCounter>& previous,
                            BaselineStatus baseline) noexcept {
    switch (baseline) {
        case BaselineStatus::no_previous_run:
            return {DeltaStatus::no_baseline, 0, 0, 0};
        case BaselineStatus::previous_server_failed:
            return {DeltaStatus::missing_baseline, 0, 0, 0};
        case BaselineStatus::non_continuous:
            return {DeltaStatus::non_continuous, 0, 0, 0};
        case BaselineStatus::available:
            break;
    }
    if (!previous.has_value()) {
        return {DeltaStatus::new_entity, 0, 0, 0};
    }
    const TrafficCounter& p = *previous;
    if (current.up < p.up || current.down < p.down || current.total < p.total) {
        // Never subtract: a rollback must not wrap to a huge unsigned value.
        return {DeltaStatus::rollback, 0, 0, 0};
    }
    return {DeltaStatus::normal,
            current.up - p.up,
            current.down - p.down,
            current.total - p.total};
}

const char* delta_status_reason(DeltaStatus status) noexcept {
    switch (status) {
        case DeltaStatus::normal:
            return "";
        case DeltaStatus::no_baseline:
            return "no_baseline";
        case DeltaStatus::new_entity:
            return "new_entity";
        case DeltaStatus::missing_baseline:
            return "missing_baseline";
        case DeltaStatus::non_continuous:
            return "non_continuous";
        case DeltaStatus::rollback:
            return "rollback";
    }
    return "unknown";
}

AddResult checked_add(std::uint64_t a, std::uint64_t b) noexcept {
    if (a > UINT64_MAX - b) {
        return {UINT64_MAX, true};
    }
    return {a + b, false};
}

std::string previous_report_date(const std::string& report_date) {
    std::int64_t days = 0;
    if (!parse_date(report_date, &days)) {
        throw std::invalid_argument("previous_report_date: report_date must be YYYY-MM-DD");
    }
    --days;
    int y = 0;
    unsigned m = 0, d = 0;
    civil_from_days(days, &y, &m, &d);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d-%02u-%02u", y, m, d);
    return buf;
}

}  // namespace xui
