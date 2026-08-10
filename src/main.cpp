// Thin entry point: parse argv, build the logger, and delegate to
// run_application. All orchestration lives in orchestrator.cpp (CLAUDE.md 4.2).

#include "xui_reporter/cli.hpp"
#include "xui_reporter/logger.hpp"
#include "xui_reporter/orchestrator.hpp"

#include <iostream>
#include <string>

int main(int argc, char** argv) {
    xui::CliOptions options;
    std::string error;
    if (!xui::parse_cli(argc, argv, options, error)) {
        std::cerr << "error: " << error << "\n\n";
        xui::print_usage(std::cerr);
        return static_cast<int>(xui::kExitUsage);
    }
    xui::Logger logger;
    return static_cast<int>(xui::run_application(options, logger));
}
