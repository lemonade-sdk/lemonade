#pragma once

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <string>

#include "lemon/utils/process_manager.h"

namespace lemon {
namespace backends {

// Log level for one line of flm serve output. FLM frames every request, the
// readiness and watchdog probes included, with lines of its own: those stay at
// DEBUG. So does the request body summary, which FLM prints without user text
// unless FLM_LOG_CONTENT is set.
inline utils::ProcessLineLevel classify_flm_output_line(const std::string& line) {
    using utils::ProcessLineLevel;
    const auto starts_with = [&](const char* prefix) { return line.rfind(prefix, 0) == 0; };
    const auto contains = [&](const char* text) { return line.find(text) != std::string::npos; };

    if (line.find_first_not_of(" \t\r\n") == std::string::npos ||
        contains("Enter 'exit' to stop the server")) {
        return ProcessLineLevel::Drop;
    }

    if (starts_with("flm.http_response ")) {
        const size_t status_pos = line.find(" status=");
        if (status_pos == std::string::npos) {
            return ProcessLineLevel::Info;
        }
        const int status = std::atoi(line.c_str() + status_pos + 8);
        return status < 400 ? ProcessLineLevel::Debug : ProcessLineLevel::Warning;
    }

    if (line.find_first_not_of("=\r") == std::string::npos ||
        contains("]  TCP connection established") ||
        contains("]  Incoming Request: ") ||
        starts_with("[LOG]  Time stamp: ") ||
        starts_with("[LOG]  Target: ") ||
        starts_with("[LOG]  Version: ") ||
        starts_with("[LOG]  Keep-Alive: ") ||
        starts_with("[LOG]  Body")) {
        return ProcessLineLevel::Debug;
    }

    std::string lowered = line;
    std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lowered.rfind("[warning]", 0) == 0) {
        return ProcessLineLevel::Warning;
    }
    if (lowered.find("error") != std::string::npos || lowered.find("failed") != std::string::npos) {
        return ProcessLineLevel::Error;
    }
    return ProcessLineLevel::Info;
}

} // namespace backends
} // namespace lemon
