#include "xui_reporter/logger.hpp"
#include "xui_reporter/redact.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <ostream>
#include <string>

namespace xui {

namespace {

const char* level_tag(LogLevel lv) {
    switch (lv) {
        case LogLevel::trace:
            return "TRACE";
        case LogLevel::debug:
            return "DEBUG";
        case LogLevel::info:
            return "INFO";
        case LogLevel::warn:
            return "WARN";
        case LogLevel::error:
            return "ERROR";
    }
    return "?";
}

std::string timestamp_utc() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#if defined(_WIN32)
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return std::string(buf);
}

std::string format_line(LogLevel lv, std::string_view module, const std::string& message) {
    return timestamp_utc() + " " + level_tag(lv) + " " + std::string(module) + " " + message;
}

}  // namespace

LogLevel parse_log_level(std::string_view name) {
    std::string lower;
    lower.reserve(name.size());
    for (const char c : name) {
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    if (lower == "trace") {
        return LogLevel::trace;
    }
    if (lower == "debug") {
        return LogLevel::debug;
    }
    if (lower == "info") {
        return LogLevel::info;
    }
    if (lower == "warn" || lower == "warning") {
        return LogLevel::warn;
    }
    if (lower == "error") {
        return LogLevel::error;
    }
    throw std::invalid_argument("unknown log level: " + std::string(name));
}

Logger::Logger(LogLevel level, std::ostream* out, std::ostream* err)
    : level_(level), out_(out), err_(err) {}

void Logger::set_level(LogLevel level) noexcept { level_ = level; }

LogLevel Logger::level() const noexcept { return level_; }

void Logger::add_secret(std::string secret) {
    // Very short secrets would corrupt the entire line when substituted;
    // skip them rather than mangling every log line.
    if (secret.size() < 4) {
        return;
    }
    if (std::find(secrets_.begin(), secrets_.end(), secret) != secrets_.end()) {
        return;
    }
    secrets_.push_back(std::move(secret));
}

std::string Logger::sanitize(std::string_view text) const {
    return redact::sanitize(std::string(text), secrets_);
}

void Logger::log(LogLevel lv, std::string_view module, const std::string& message) {
    if (static_cast<int>(lv) < static_cast<int>(level_)) {
        return;
    }
    std::ostream* os = (lv >= LogLevel::warn) ? err_ : out_;
    std::string line = format_line(lv, module, message);
    line = redact::sanitize(line, secrets_);
    *os << line << '\n';
    os->flush();
}

Logger& Logger::instance() {
    static Logger logger;
    return logger;
}

}  // namespace xui
