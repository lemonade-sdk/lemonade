#pragma once

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <string>
#include <string_view>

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

// The message of a line flm prints as an error, or "" for any other line.
inline std::string flm_error_message(const std::string& line) {
    constexpr std::string_view marker = "[ERROR]";
    const bool marked = line.rfind(marker, 0) == 0;
    // Errors in the command line itself come without the marker.
    if (!marked && line.rfind("Error", 0) != 0) return "";
    const auto first = line.find_first_not_of(" \t\r\n", marked ? marker.size() : 0);
    if (first == std::string::npos) return "";
    return line.substr(first, line.find_last_not_of(" \t\r\n") - first + 1);
}

// Classifies the lines of one flm serve output stream. FLM releases before the
// body summary print every JSON request body, user text included, as indented
// JSON on the lines after "[LOG]  Body: ", as newer ones still do when
// FLM_LOG_CONTENT is set. FLM prints nothing else as a bare "{" or "[" line, so
// one opens a body record wherever it appears, since another I/O thread can
// print between the header and the body. Until the closing bracket, indented
// lines stay at DEBUG; any other line is classified on its own.
class FlmOutputClassifier {
public:
    utils::ProcessLineLevel operator()(const std::string& line) {
        std::string_view text = line;
        if (!text.empty() && text.back() == '\r') {
            text.remove_suffix(1);
        }

        if (text == "{" || text == "[") {
            body_close_ = text == "{" ? "}" : "]";
            return utils::ProcessLineLevel::Debug;
        }
        if (text == "{}" || text == "[]") {
            return utils::ProcessLineLevel::Debug;
        }
        if (!body_close_.empty()) {
            if (text == body_close_) {
                body_close_ = {};
                return utils::ProcessLineLevel::Debug;
            }
            if (!text.empty() && text.front() == ' ') {
                return utils::ProcessLineLevel::Debug;
            }
        }
        return classify_flm_output_line(line);
    }

private:
    std::string_view body_close_;
};

} // namespace backends
} // namespace lemon
