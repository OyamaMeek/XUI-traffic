#pragma once

#include "xui_reporter/http_client.hpp"
#include "xui_reporter/models.hpp"

#include <stdexcept>
#include <string>
#include <vector>

namespace xui {

// A non-fatal data-quality note collected while normalizing a response.
// Messages are short and secret-safe; they may name entity identifiers but
// never credential material.
struct ParseWarning {
    std::string message;
};

// Thrown when the response has no extractable inbounds structure (invalid
// JSON, missing or non-array "obj"). Field-level problems inside a list entry
// are recovered from with warnings instead of throwing, so one bad inbound
// never loses the whole server (CLAUDE.md 3.3).
class ParserError : public std::runtime_error {
public:
    ParserError(const std::string& message, ErrorCategory category);
    ErrorCategory category() const noexcept;

private:
    ErrorCategory category_;
};

// Normalize a raw 3X-UI /panel/api/inbounds/list response body into the
// unified domain model. `server_id` and `server_name` are copied into the
// result so callers do not have to fill them in afterwards.
//
// Compatibility rules (CLAUDE.md 3.3):
//   - inbound traffic may use "up"/"down"/"total"; a missing "total" is
//     computed as up + down with overflow clamping and a warning;
//   - client definitions live under "settings.clients" and traffic under
//     "clientStats"; the two are merged by the stable "email" key, keeping
//     settings order and appending stats-only clients;
//   - clients present in settings but with no clientStats are emitted with
//     zero traffic so enabled-but-idle clients stay visible;
//   - "settings" may be a JSON object or a JSON string (parsed on demand);
//     a malformed settings string is recovered from with a warning;
//   - "enable"/"enabled" booleans are both accepted for inbounds and clients;
//   - unrecognized fields are ignored; wrong-typed counters produce a warning
//     and a zero value rather than failing the whole server;
//   - counters are parsed as unsigned 64-bit integers only, never floats.
ServerTraffic parse_inbounds_response(const std::string& raw,
                                      const std::string& server_id,
                                      const std::string& server_name,
                                      std::vector<ParseWarning>& warnings);

}  // namespace xui
