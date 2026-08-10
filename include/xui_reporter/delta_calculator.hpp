#pragma once

#include "xui_reporter/models.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace xui {

// Why there is no usable previous-day baseline (CLAUDE.md 3.5). This is the
// server-level answer to "may we compare against the immediately previous
// Asia/Shanghai 08:00 snapshot?".
enum class BaselineStatus {
    available,               // previous-day run exists and this server succeeded
    no_previous_run,         // first run: no previous-day run exists at all
    previous_server_failed,  // previous-day run exists but this server failed
    non_continuous,          // no exact previous-day run (only older snapshots)
};

// Delta computation outcome for a single entity (inbound or client).
enum class DeltaStatus {
    normal,            // continuous baseline; deltas are valid (may be zero)
    no_baseline,       // first run, nothing to compare against
    new_entity,        // entity exists now but not in the previous baseline
    missing_baseline,  // previous-day server failed or had no snapshots
    non_continuous,    // only older-than-previous-day data exists
    rollback,          // a counter went backwards (deltas stay zero, no underflow)
};

struct DeltaResult {
    DeltaStatus status = DeltaStatus::no_baseline;
    std::uint64_t up_delta = 0;
    std::uint64_t down_delta = 0;
    std::uint64_t total_delta = 0;
};

// Compute one entity's daily delta. `previous` is the entity's value in the
// immediately previous Asia/Shanghai 08:00 snapshot when that entity existed
// there; `baseline` says whether that baseline is usable at the server level.
//
//   current - previous                    -> normal (per component, verified
//                                             current >= previous first)
//   available but entity not in baseline  -> new_entity
//   no_previous_run                       -> no_baseline
//   previous_server_failed                -> missing_baseline
//   non_continuous                        -> non_continuous
//   any counter decreased                 -> rollback (deltas stay zero)
//
// Never throws and never wraps: a rollback yields zero deltas instead of an
// unsigned underflow, so a stale or reset 3X-UI counter cannot corrupt the
// report with a huge bogus number.
DeltaResult calculate_delta(const TrafficCounter& current,
                            const std::optional<TrafficCounter>& previous,
                            BaselineStatus baseline) noexcept;

// Stable, distinct machine-readable N/A reason for a status ("normal" returns
// an empty string). The report layer maps these codes to user-facing text.
const char* delta_status_reason(DeltaStatus status) noexcept;

// Checked 64-bit addition for aggregating counters; never wraps. On overflow
// `value` is UINT64_MAX and `overflow` is true (CLAUDE.md 3.6 "汇总必须使用
// 整数相加，并检查溢出").
struct AddResult {
    std::uint64_t value = 0;
    bool overflow = false;
};
AddResult checked_add(std::uint64_t a, std::uint64_t b) noexcept;

// Previous Asia/Shanghai calendar date in YYYY-MM-DD (month/year/leap aware).
// Used by the database to locate the exact previous-day baseline. Throws
// std::invalid_argument for malformed or non-existent dates.
std::string previous_report_date(const std::string& report_date);

}  // namespace xui
