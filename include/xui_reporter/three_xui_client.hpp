#pragma once

#include "xui_reporter/config.hpp"
#include "xui_reporter/http_client.hpp"
#include "xui_reporter/logger.hpp"
#include "xui_reporter/models.hpp"
#include "xui_reporter/three_xui_parser.hpp"

#include <string>
#include <vector>

namespace xui {

// Outcome of collecting one server. On success `traffic` is fully populated
// and `warnings` carries data-quality notes. On failure `category` and
// `error_message` (short, secret-safe) describe the problem; `http_status`
// is the HTTP status seen at the failure point (0 when none).
struct CollectResult {
    ServerTraffic traffic;
    bool success = false;
    ErrorCategory category = ErrorCategory::unknown_error;
    std::string error_message;
    std::vector<ParseWarning> warnings;
    int http_status = 0;
};

// Performs the 3X-UI login + inbounds-list flow for one server over an
// isolated libcurl session (one independent cookie engine per call/server,
// CLAUDE.md 3.2). `collect` never throws for network/API failures; the
// outcome is reported through CollectResult.
//
// Policy:
//   - HTTP-level transient transport failures are retried a finite number of
//     times inside HttpClient;
//   - on an unauthorized inbounds response exactly one re-login is attempted
//     before the server is marked failed;
//   - HTTP status codes and the JSON `success` business flag are both checked;
//   - logs carry only server id, stage, HTTP status, and error category -
//     never username, password, cookie, request body, or credential-bearing
//     URLs;
//   - when verify_tls is false a clear warning is logged.
class ThreeXuiClient {
public:
    CollectResult collect(const ServerConfig& config, Logger& logger);
};

}  // namespace xui
