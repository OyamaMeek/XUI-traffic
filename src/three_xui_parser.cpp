#include "xui_reporter/three_xui_parser.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace xui {

namespace {

// Parse a decimal digit string into an unsigned 64-bit value with overflow
// checking. Rejects empty strings, non-digits, and values above UINT64_MAX.
bool parse_digits(const std::string& s, std::uint64_t& out) {
    if (s.empty()) {
        return false;
    }
    std::uint64_t value = 0;
    for (const char ch : s) {
        if (ch < '0' || ch > '9') {
            return false;
        }
        const unsigned digit = static_cast<unsigned>(ch - '0');
        if (value > (UINT64_MAX - digit) / 10) {
            return false;
        }
        value = value * 10 + digit;
    }
    out = value;
    return true;
}

// Parse a possibly-signed decimal digit string into an int64 with overflow
// checking. Rejects empty strings, non-digits, and out-of-range values.
bool parse_int64_digits(const std::string& s, std::int64_t& out) {
    std::size_t i = 0;
    bool negative = false;
    if (!s.empty() && (s[0] == '-' || s[0] == '+')) {
        negative = (s[0] == '-');
        i = 1;
    }
    if (i >= s.size()) {
        return false;
    }
    std::uint64_t value = 0;
    for (; i < s.size(); ++i) {
        const char ch = s[i];
        if (ch < '0' || ch > '9') {
            return false;
        }
        const unsigned digit = static_cast<unsigned>(ch - '0');
        const std::uint64_t limit =
            negative ? static_cast<std::uint64_t>(INT64_MAX) + 1 : static_cast<std::uint64_t>(INT64_MAX);
        if (value > (limit - digit) / 10) {
            return false;
        }
        value = value * 10 + digit;
    }
    if (negative) {
        const std::uint64_t min_magnitude = static_cast<std::uint64_t>(INT64_MAX) + 1;
        out = (value == min_magnitude) ? INT64_MIN : -static_cast<std::int64_t>(value);
    } else {
        out = static_cast<std::int64_t>(value);
    }
    return true;
}

std::string opt_string(const nlohmann::json& obj, const char* key) {
    const auto it = obj.find(key);
    if (it != obj.end() && it->is_string()) {
        return it->get<std::string>();
    }
    return {};
}

// Accept "enable" and "enabled" booleans; anything else defaults to true.
bool enabled_flag(const nlohmann::json& obj) {
    for (const char* key : {"enable", "enabled"}) {
        const auto it = obj.find(key);
        if (it != obj.end() && it->is_boolean()) {
            return it->get<bool>();
        }
    }
    return true;
}

// Parse one unsigned 64-bit traffic field. Integers (any representation) are
// used directly; decimal digit strings are parsed with overflow checking;
// anything else yields 0 with a warning. Never throws.
std::uint64_t parse_u64_field(const nlohmann::json& obj, const char* key,
                              std::vector<ParseWarning>& warnings, const std::string& where) {
    const auto it = obj.find(key);
    if (it == obj.end()) {
        return 0;
    }
    const nlohmann::json& v = *it;
    if (v.is_number_unsigned()) {
        return v.get<std::uint64_t>();
    }
    if (v.is_number_integer()) {
        const std::int64_t x = v.get<std::int64_t>();
        if (x < 0) {
            warnings.push_back({where + ": '" + key + "' is negative; using 0"});
            return 0;
        }
        return static_cast<std::uint64_t>(x);
    }
    if (v.is_string()) {
        std::uint64_t out = 0;
        if (parse_digits(v.get<std::string>(), out)) {
            return out;
        }
        warnings.push_back({where + ": '" + key +
                            "' is not a valid non-negative integer; using 0"});
        return 0;
    }
    warnings.push_back({where + ": '" + key + "' is not a valid integer; using 0"});
    return 0;
}

std::uint64_t checked_add(std::uint64_t a, std::uint64_t b,
                          std::vector<ParseWarning>& warnings, const std::string& where) {
    if (b > UINT64_MAX - a) {
        warnings.push_back({where + ": overflow; clamped to maximum"});
        return UINT64_MAX;
    }
    return a + b;
}

// Fill `tc` from "up"/"down"/"total". A missing "total" is computed as
// up + down with overflow clamping (CLAUDE.md 3.3 rule 7).
void parse_traffic(const nlohmann::json& obj, TrafficCounter& tc,
                   std::vector<ParseWarning>& warnings, const std::string& where) {
    tc.up = parse_u64_field(obj, "up", warnings, where);
    tc.down = parse_u64_field(obj, "down", warnings, where);
    if (obj.find("total") != obj.end()) {
        tc.total = parse_u64_field(obj, "total", warnings, where);
    } else {
        tc.total = checked_add(tc.up, tc.down, warnings, where + " 'total'");
    }
}

std::int64_t parse_inbound_id(const nlohmann::json& inbound,
                              std::vector<ParseWarning>& warnings) {
    const auto it = inbound.find("id");
    if (it == inbound.end()) {
        warnings.push_back({"inbound entry: missing 'id'; using 0"});
        return 0;
    }
    const nlohmann::json& v = *it;
    if (v.is_number_integer()) {
        return v.get<std::int64_t>();
    }
    if (v.is_string()) {
        std::int64_t out = 0;
        if (parse_int64_digits(v.get<std::string>(), out)) {
            return out;
        }
    }
    warnings.push_back({"inbound entry: 'id' is not a valid integer; using 0"});
    return 0;
}

// Resolve the "settings" field into an object (or none), parsing it first if
// it is a JSON string. Failures become warnings, never exceptions.
std::optional<nlohmann::json> extract_settings(const nlohmann::json& inbound,
                                               std::vector<ParseWarning>& warnings,
                                               const std::string& where) {
    const auto it = inbound.find("settings");
    if (it == inbound.end()) {
        return std::nullopt;
    }
    const nlohmann::json& s = *it;
    if (s.is_object()) {
        return s;
    }
    if (s.is_string()) {
        try {
            nlohmann::json parsed = nlohmann::json::parse(s.get<std::string>());
            if (parsed.is_object()) {
                return parsed;
            }
            warnings.push_back({where + ": 'settings' JSON string is not an object"});
        } catch (const nlohmann::json::exception&) {
            warnings.push_back({where + ": 'settings' is not a valid JSON string"});
        }
        return std::nullopt;
    }
    warnings.push_back({where + ": 'settings' is not an object or string"});
    return std::nullopt;
}

std::vector<ClientTraffic>::iterator find_client(std::vector<ClientTraffic>& clients,
                                                 const std::string& email) {
    return std::find_if(clients.begin(), clients.end(),
                        [&](const ClientTraffic& c) { return c.email == email; });
}

// Resolve a stable, collision-safe client identifier. Prefer the configured
// `email`; otherwise fall back to the `id` field; otherwise to a
// deterministic per-inbound positional identifier in a source-specific
// namespace (`prefix`), so multiple missing-email clients can never collapse
// into one key and configured clients can never collide with clientStats-only
// entries. Every missing-email case produces a data-quality warning; the
// chosen identifier is what the report and the database key on.
std::string resolve_client_identifier(const nlohmann::json& obj, std::size_t index,
                                      const char* prefix,
                                      std::vector<ParseWarning>& warnings,
                                      const std::string& where) {
    if (const std::string email = opt_string(obj, "email"); !email.empty()) {
        return email;
    }
    if (const std::string id = opt_string(obj, "id"); !id.empty()) {
        warnings.push_back(
            {where + ": client without 'email'; using 'id' as identifier"});
        return id;
    }
    const std::string fallback = std::string(prefix) + "#" + std::to_string(index);
    warnings.push_back({where + ": client without 'email' or 'id'; using fallback identifier '" +
                        fallback + "'"});
    return fallback;
}

// Merge "settings.clients" definitions into `clients`, preserving settings
// order. Clients already present (deduplicated by their resolved identifier)
// are left untouched so their stats can be filled in by merge_client_stats.
void merge_settings_clients(const nlohmann::json& settings, std::vector<ClientTraffic>& clients,
                            std::vector<ParseWarning>& warnings, const std::string& where) {
    const auto it = settings.find("clients");
    if (it == settings.end()) {
        return;
    }
    if (!it->is_array()) {
        warnings.push_back({where + ": 'clients' is not an array"});
        return;
    }
    std::size_t index = 0;
    for (const auto& c : *it) {
        if (!c.is_object()) {
            warnings.push_back({where + ": client entry is not an object"});
            ++index;
            continue;
        }
        const std::string identifier =
            resolve_client_identifier(c, index, "client", warnings, where);
        ++index;
        if (find_client(clients, identifier) != clients.end()) {
            continue;
        }
        ClientTraffic ct;
        ct.email = identifier;
        ct.enabled = enabled_flag(c);
        clients.push_back(std::move(ct));
    }
}

// Merge "clientStats" traffic into `clients` by their resolved identifier.
// Stats enrich existing entries (settings order preserved); stats-only
// identifiers are appended with an unknown enabled state assumed true.
void merge_client_stats(const nlohmann::json& inbound, std::vector<ClientTraffic>& clients,
                        std::vector<ParseWarning>& warnings, const std::string& where) {
    const auto it = inbound.find("clientStats");
    if (it == inbound.end()) {
        return;
    }
    if (!it->is_array()) {
        warnings.push_back({where + ": 'clientStats' is not an array"});
        return;
    }
    std::size_t index = 0;
    for (const auto& entry : *it) {
        if (!entry.is_object()) {
            warnings.push_back({where + ": clientStats entry is not an object"});
            ++index;
            continue;
        }
        const std::string identifier =
            resolve_client_identifier(entry, index, "stats", warnings, where);
        ++index;
        TrafficCounter tc;
        parse_traffic(entry, tc, warnings, where);
        const auto found = find_client(clients, identifier);
        if (found != clients.end()) {
            found->traffic = tc;
        } else {
            ClientTraffic ct;
            ct.email = identifier;
            ct.enabled = true;   // no settings entry; assume enabled
            ct.traffic = tc;
            clients.push_back(std::move(ct));
        }
    }
}

}  // namespace

ParserError::ParserError(const std::string& message, ErrorCategory category)
    : std::runtime_error(message), category_(category) {}

ErrorCategory ParserError::category() const noexcept {
    return category_;
}

ServerTraffic parse_inbounds_response(const std::string& raw, const std::string& server_id,
                                      const std::string& server_name,
                                      std::vector<ParseWarning>& warnings) {
    nlohmann::json root;
    try {
        root = nlohmann::json::parse(raw);
    } catch (const nlohmann::json::exception&) {
        throw ParserError("inbounds response is not valid JSON",
                          ErrorCategory::json_parse_error);
    }

    if (!root.is_object()) {
        throw ParserError("inbounds response must be a JSON object", ErrorCategory::schema_error);
    }
    const auto obj = root.find("obj");
    if (obj == root.end()) {
        throw ParserError("inbounds response is missing 'obj'", ErrorCategory::schema_error);
    }
    if (!obj->is_array()) {
        throw ParserError("inbounds response 'obj' must be an array", ErrorCategory::schema_error);
    }

    ServerTraffic st;
    st.server_id = server_id;
    st.server_name = server_name;

    for (const auto& item : *obj) {
        if (!item.is_object()) {
            warnings.push_back({"inbounds list contains a non-object entry; ignored"});
            continue;
        }
        InboundTraffic in;
        in.inbound_id = parse_inbound_id(item, warnings);
        const std::string where = "inbound #" + std::to_string(in.inbound_id);
        in.remark = opt_string(item, "remark");
        in.protocol = opt_string(item, "protocol");
        in.enabled = enabled_flag(item);
        parse_traffic(item, in.traffic, warnings, where);

        if (auto settings = extract_settings(item, warnings, where)) {
            merge_settings_clients(*settings, in.clients, warnings, where);
        }
        merge_client_stats(item, in.clients, warnings, where);

        st.inbounds.push_back(std::move(in));
    }
    return st;
}

}  // namespace xui
