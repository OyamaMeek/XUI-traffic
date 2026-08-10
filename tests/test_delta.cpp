// Continuous daily delta calculation tests (CLAUDE.md 9.3). Covers normal,
// zero, absent/new, rollback, failed/non-contiguous baselines, uint64
// boundaries, distinct N/A reasons, checked aggregation arithmetic, and the
// previous-report-date helper.

#include "test_harness.hpp"
#include "xui_reporter/delta_calculator.hpp"

#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>

using xui::BaselineStatus;
using xui::DeltaResult;
using xui::DeltaStatus;
using xui::TrafficCounter;
using xui::calculate_delta;
using xui::checked_add;
using xui::delta_status_reason;
using xui::previous_report_date;

namespace {

TrafficCounter tc(std::uint64_t up, std::uint64_t down, std::uint64_t total) {
    return {up, down, total};
}

}  // namespace

// --- normal deltas ---

TEST_CASE(delta_normal_subtracts_previous) {
    auto r = calculate_delta(tc(110, 220, 330), tc(100, 200, 300), BaselineStatus::available);
    CHECK(r.status == DeltaStatus::normal);
    CHECK(r.up_delta == 10);
    CHECK(r.down_delta == 20);
    CHECK(r.total_delta == 30);
}

TEST_CASE(delta_zero_when_unchanged) {
    auto r = calculate_delta(tc(100, 200, 300), tc(100, 200, 300), BaselineStatus::available);
    CHECK(r.status == DeltaStatus::normal);
    CHECK(r.up_delta == 0);
    CHECK(r.down_delta == 0);
    CHECK(r.total_delta == 0);
}

// total_delta follows the explicit spec delta_total = current_total - previous_total
// even when the stored total is not the sum of up+down.
TEST_CASE(delta_total_is_current_minus_previous_total) {
    auto r = calculate_delta(tc(10, 20, 50), tc(5, 10, 30), BaselineStatus::available);
    CHECK(r.status == DeltaStatus::normal);
    CHECK(r.up_delta == 5);
    CHECK(r.down_delta == 10);
    CHECK(r.total_delta == 20);   // 50 - 30, not 5 + 10
}

// --- N/A: first run / absent baseline ---

TEST_CASE(delta_no_previous_run_is_na) {
    auto r = calculate_delta(tc(1, 2, 3), std::nullopt, BaselineStatus::no_previous_run);
    CHECK(r.status == DeltaStatus::no_baseline);
    CHECK(r.up_delta == 0);
    CHECK(r.down_delta == 0);
    CHECK(r.total_delta == 0);
}

TEST_CASE(delta_new_entity_is_na) {
    auto r = calculate_delta(tc(1, 2, 3), std::nullopt, BaselineStatus::available);
    CHECK(r.status == DeltaStatus::new_entity);
    CHECK(r.up_delta == 0);
    CHECK(r.down_delta == 0);
    CHECK(r.total_delta == 0);
}

// --- N/A: failed / non-contiguous baseline ---

TEST_CASE(delta_previous_server_failed_is_na) {
    auto r = calculate_delta(tc(1, 2, 3), tc(0, 0, 0), BaselineStatus::previous_server_failed);
    CHECK(r.status == DeltaStatus::missing_baseline);
    CHECK(r.up_delta == 0);
    CHECK(r.down_delta == 0);
    CHECK(r.total_delta == 0);
}

TEST_CASE(delta_non_continuous_is_na) {
    auto r = calculate_delta(tc(1, 2, 3), std::nullopt, BaselineStatus::non_continuous);
    CHECK(r.status == DeltaStatus::non_continuous);
    CHECK(r.up_delta == 0);
    CHECK(r.down_delta == 0);
    CHECK(r.total_delta == 0);
}

// The baseline gate wins: even a present previous value must not be compared
// when the baseline is unusable.
TEST_CASE(delta_unusable_baseline_ignores_present_previous) {
    auto r = calculate_delta(tc(9, 9, 9), tc(1, 1, 1), BaselineStatus::previous_server_failed);
    CHECK(r.status == DeltaStatus::missing_baseline);
    CHECK(r.up_delta == 0);
}

// --- N/A: counter rollback (no unsigned underflow) ---

TEST_CASE(delta_rollback_up_is_na) {
    auto r = calculate_delta(tc(50, 200, 300), tc(100, 200, 300), BaselineStatus::available);
    CHECK(r.status == DeltaStatus::rollback);
    CHECK(r.up_delta == 0);
    CHECK(r.down_delta == 0);
    CHECK(r.total_delta == 0);
}

TEST_CASE(delta_rollback_down_is_na) {
    auto r = calculate_delta(tc(100, 50, 300), tc(100, 200, 300), BaselineStatus::available);
    CHECK(r.status == DeltaStatus::rollback);
    CHECK(r.up_delta == 0);
}

TEST_CASE(delta_rollback_total_is_na) {
    auto r = calculate_delta(tc(100, 200, 50), tc(100, 200, 300), BaselineStatus::available);
    CHECK(r.status == DeltaStatus::rollback);
    CHECK(r.total_delta == 0);
}

TEST_CASE(delta_rollback_at_max_no_underflow) {
    // previous is UINT64_MAX, current is 0: a naive unsigned subtraction would
    // wrap to UINT64_MAX and look like a huge positive delta.
    auto r = calculate_delta(tc(0, 0, 0), tc(UINT64_MAX, UINT64_MAX, UINT64_MAX),
                             BaselineStatus::available);
    CHECK(r.status == DeltaStatus::rollback);
    CHECK(r.up_delta == 0);
    CHECK(r.down_delta == 0);
    CHECK(r.total_delta == 0);
}

// --- integer boundaries ---

TEST_CASE(delta_large_values_no_overflow) {
    auto r = calculate_delta(tc(UINT64_MAX, UINT64_MAX, UINT64_MAX),
                             tc(UINT64_MAX - 5, UINT64_MAX - 10, UINT64_MAX - 15),
                             BaselineStatus::available);
    CHECK(r.status == DeltaStatus::normal);
    CHECK(r.up_delta == 5);
    CHECK(r.down_delta == 10);
    CHECK(r.total_delta == 15);
}

TEST_CASE(delta_zero_to_max_yields_full_range) {
    auto r = calculate_delta(tc(UINT64_MAX, 0, 0), tc(0, 0, 0), BaselineStatus::available);
    CHECK(r.status == DeltaStatus::normal);
    CHECK(r.up_delta == UINT64_MAX);
}

// --- distinct N/A reasons ---

TEST_CASE(delta_reasons_are_distinct_and_stable) {
    // Normal has no reason.
    CHECK(delta_status_reason(DeltaStatus::normal)[0] == '\0');

    const std::string no_baseline = delta_status_reason(DeltaStatus::no_baseline);
    const std::string new_entity = delta_status_reason(DeltaStatus::new_entity);
    const std::string missing = delta_status_reason(DeltaStatus::missing_baseline);
    const std::string non_cont = delta_status_reason(DeltaStatus::non_continuous);
    const std::string rollback = delta_status_reason(DeltaStatus::rollback);

    CHECK(!no_baseline.empty());
    CHECK(!new_entity.empty());
    CHECK(!missing.empty());
    CHECK(!non_cont.empty());
    CHECK(!rollback.empty());

    CHECK(no_baseline != new_entity);
    CHECK(no_baseline != missing);
    CHECK(no_baseline != non_cont);
    CHECK(no_baseline != rollback);
    CHECK(new_entity != missing);
    CHECK(new_entity != non_cont);
    CHECK(new_entity != rollback);
    CHECK(missing != non_cont);
    CHECK(missing != rollback);
    CHECK(non_cont != rollback);
}

// --- checked aggregation arithmetic ---

TEST_CASE(checked_add_normal) {
    auto r = checked_add(200, 300);
    CHECK(r.value == 500);
    CHECK(!r.overflow);
}

TEST_CASE(checked_add_at_boundary_no_overflow) {
    auto r = checked_add(UINT64_MAX - 1, 1);
    CHECK(r.value == UINT64_MAX);
    CHECK(!r.overflow);
}

TEST_CASE(checked_add_overflow_clamps) {
    auto r = checked_add(UINT64_MAX, 1);
    CHECK(r.overflow);
    CHECK(r.value == UINT64_MAX);
}

TEST_CASE(checked_add_zero_ok) {
    auto r = checked_add(0, 0);
    CHECK(r.value == 0);
    CHECK(!r.overflow);
}

// --- previous report date helper ---

TEST_CASE(previous_date_mid_month) {
    CHECK(previous_report_date("2026-01-10") == "2026-01-09");
}

TEST_CASE(previous_date_month_boundary) {
    CHECK(previous_report_date("2026-03-01") == "2026-02-28");
}

TEST_CASE(previous_date_end_of_month) {
    CHECK(previous_report_date("2026-01-31") == "2026-01-30");
}

TEST_CASE(previous_date_leap_year) {
    CHECK(previous_report_date("2024-03-01") == "2024-02-29");
}

TEST_CASE(previous_date_year_boundary) {
    CHECK(previous_report_date("2026-01-01") == "2025-12-31");
}

TEST_CASE(previous_date_normal_leap_day) {
    CHECK(previous_report_date("2024-02-29") == "2024-02-28");
}

TEST_CASE(previous_date_invalid_throws) {
    CHECK_THROWS_AS(previous_report_date("2026-02-30"), std::invalid_argument);
    CHECK_THROWS_AS(previous_report_date("2026-13-01"), std::invalid_argument);
    CHECK_THROWS_AS(previous_report_date("2026-1-01"), std::invalid_argument);
    CHECK_THROWS_AS(previous_report_date("20260109"), std::invalid_argument);
    CHECK_THROWS_AS(previous_report_date("2026-01-1"), std::invalid_argument);
    CHECK_THROWS_AS(previous_report_date(""), std::invalid_argument);
}

TEST_MAIN()
