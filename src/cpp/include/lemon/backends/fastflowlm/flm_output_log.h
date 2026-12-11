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

// Classifies the lines of one flm serve output stream. FLM releases before the
// body summary print every JSON request body, user text included, as indented
// JSON on the lines after "[LOG]  Body: ", as newer ones still do when
// FLM_LOG_CONTENT is set. That whole record stays at DEBUG; the first line that
// cannot continue it ends it and is classified on its own.
class FlmOutputClassifier {
public:
    utils::ProcessLineLevel operator()(const std::string& line) {
        std::string_view text = line;
        if (!text.empty() && text.back() == '\r') {
            text.remove_suffix(1);
        }

        const BodyState state = body_;
        body_ = BodyState::None;
        if (state == BodyState::Expected) {
            if (text == "{" || text == "[") {
                body_ = BodyState::Open;
                body_close_ = text == "{" ? "}" : "]";
                return utils::ProcessLineLevel::Debug;
            }
            if (is_single_line_json(text)) {
                return utils::ProcessLineLevel::Debug;
            }
        } else if (state == BodyState::Open) {
            if (text == body_close_) {
                return utils::ProcessLineLevel::Debug;
            }
            if (!text.empty() && text.front() == ' ') {
                body_ = BodyState::Open;
                return utils::ProcessLineLevel::Debug;
            }
        }

        const size_t end = text.find_last_not_of(' ');
        if (end != std::string_view::npos && text.substr(0, end + 1) == "[LOG]  Body:") {
            body_ = BodyState::Expected;
        }
        return classify_flm_output_line(line);
    }

private:
    enum class BodyState { None, Expected, Open };

    static bool is_single_line_json(std::string_view text) {
        if (text == "{}" || text == "[]" || text == "true" || text == "false" || text == "null") {
            return true;
        }
        return !text.empty() && (text.front() == '"' || text.front() == '-' ||
                                 std::isdigit(static_cast<unsigned char>(text.front())));
    }

    BodyState body_ = BodyState::None;
    std::string_view body_close_;
};

} // namespace backends
} // namespace lemon
