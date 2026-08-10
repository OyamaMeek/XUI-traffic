#pragma once

#include <iosfwd>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace xui {

enum class LogLevel {
    trace = 0,
    debug = 1,
    info = 2,
    warn = 3,
    error = 4,
};

// Case-insensitive ("info", "INFO", "warning", ...). Throws
// std::invalid_argument for unknown names.
LogLevel parse_log_level(std::string_view name);

// Structured line logger. Info/debug/trace go to the "out" stream, warn and
// error to the "err" stream (production: stdout and stderr, collected by
// journald). Each line is:
//
//   <UTC timestamp> <LEVEL> <module> <message>
//
// Registered secrets (passwords, tokens, cookies) are replaced with "***"
// in every line. Secrets shorter than 4 characters are not registered, to
// avoid corrupting the whole log line.
class Logger {
public:
    explicit Logger(LogLevel level = LogLevel::info,
                    std::ostream* out = &std::cout,
                    std::ostream* err = &std::cerr);

    void set_level(LogLevel level) noexcept;
    LogLevel level() const noexcept;

    // Register a secret value to be redacted from all future log output.
    void add_secret(std::string secret);

    // Redact every registered secret (and any token-bearing URLs) from `text`,
    // returning the safe string. Used to sanitize untrusted remote data before
    // it reaches SendResult fields or is logged. Same rules as log lines.
    std::string sanitize(std::string_view text) const;

    void log(LogLevel level, std::string_view module, const std::string& message);

    void trace(std::string_view module, const std::string& m) { log(LogLevel::trace, module, m); }
    void debug(std::string_view module, const std::string& m) { log(LogLevel::debug, module, m); }
    void info(std::string_view module, const std::string& m) { log(LogLevel::info, module, m); }
    void warn(std::string_view module, const std::string& m) { log(LogLevel::warn, module, m); }
    void error(std::string_view module, const std::string& m) { log(LogLevel::error, module, m); }

    // Process-wide default logger (stdout/stderr, INFO).
    static Logger& instance();

private:
    LogLevel level_;
    std::ostream* out_;
    std::ostream* err_;
    std::vector<std::string> secrets_;
};

}  // namespace xui
