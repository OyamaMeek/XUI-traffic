#pragma once

#include <string>
#include <string_view>
#include <vector>

// Secret-safe helpers. Used by the logger and by callers before logging
// anything that could contain credentials, cookies, or tokens.

namespace xui::redact {

// Fully hide a secret value (password, token, cookie). Returns a fixed
// placeholder that never contains any part of the input.
inline std::string mask_secret(std::string_view /*secret*/) {
    return "***";
}

// Remove userinfo (user:pass@) and query/fragment strings from a URL so it
// can be logged without leaking credentials or tokens.
inline std::string redact_url(std::string_view url) {
    std::string s(url);

    const std::size_t scheme = s.find("://");
    if (scheme != std::string::npos) {
        const std::size_t auth_start = scheme + 3;
        const std::size_t path_start = s.find_first_of("/?#", auth_start);
        const std::size_t at = s.find('@', auth_start);
        if (at != std::string::npos && (path_start == std::string::npos || at < path_start)) {
            s.erase(auth_start, at - auth_start + 1);  // drop userinfo
        }
    }

    const std::size_t q = s.find('?');
    const std::size_t f = s.find('#');
    std::size_t cut = std::string::npos;
    if (q != std::string::npos && f != std::string::npos) {
        cut = (q < f) ? q : f;
    } else if (q != std::string::npos) {
        cut = q;
    } else if (f != std::string::npos) {
        cut = f;
    }
    if (cut != std::string::npos) {
        s.erase(cut);
    }
    return s;
}

// Replace every occurrence of each non-empty secret in `text` with "***".
inline std::string sanitize(std::string_view text, const std::vector<std::string>& secrets) {
    std::string result(text);
    for (const std::string& s : secrets) {
        if (s.empty()) {
            continue;
        }
        std::size_t pos = 0;
        while ((pos = result.find(s, pos)) != std::string::npos) {
            result.replace(pos, s.size(), "***");
            pos += 3;
        }
    }
    return result;
}

}  // namespace xui::redact
