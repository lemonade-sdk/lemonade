#pragma once

#include <string>

namespace lemon::utils {

// /s makes cmd.exe strip only the added outer quote pair, so quoted paths
// containing special characters like '(' survive. /d keeps AutoRun output out
// of captured stdout.
inline std::string build_cmd_exe_command_line(const std::string& command) {
    return "cmd /d /s /c \"" + command + "\"";
}

} // namespace lemon::utils
