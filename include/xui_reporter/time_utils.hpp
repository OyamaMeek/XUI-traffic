#pragma once

#include <ctime>
#include <optional>
#include <string>
#include <string_view>

namespace xui {

// --- Fixed-offset timezone handling (CLAUDE.md 2.3, 6.2) ---
//
// Asia/Shanghai is a fixed UTC+8 zone with no DST, so all date math can be
// done timezone-independently as a constant offset from UTC. We never consult
// the host zone: a configured zone outside this supported set is a hard init
// error, never a silent fallback.

// UTC offset in minutes for a supported fixed-offset zone name. Asia/Shanghai
// is +480, UTC is +0; anything else returns nullopt (the caller must refuse
// to run rather than guess).
std::optional<int> timezone_offset_minutes(std::string_view timezone);

// Civil date (YYYY-MM-DD) in the zone `offset_minutes` minutes east of UTC at
// instant `now_epoch`. Uses UTC civil math, so it is portable and independent
// of the host timezone / mktime / TZ env.
std::string current_report_date(std::time_t now_epoch, int offset_minutes);

// Epoch seconds of `report_date` (YYYY-MM-DD) at 08:00 in the zone
// `offset_minutes` east of UTC. 08:00 is the fixed daily report time
// (CLAUDE.md 2.3). Throws std::invalid_argument for a malformed date.
std::time_t scheduled_at_for(const std::string& report_date, int offset_minutes);

// ISO-8601 UTC timestamp (YYYY-MM-DDTHH:MM:SSZ) for `epoch`.
std::string iso8601_utc(std::time_t epoch);

// --- Deterministic content hashing for delivery idempotency ---
//
// SHA-256 over the UTF-8 bytes, returned as 64 lower-case hexadecimal
// characters. Deterministic across processes and platforms, so a re-run of the
// same report text produces the same hash and can skip parts already recorded
// as delivered.
std::string content_hash(std::string_view text);

}  // namespace xui
