#pragma once

#include <string>

namespace lemon::utils {

// Build the CreateProcess command line that runs `command` through cmd.exe.
//
// Without /s, cmd.exe keeps the quotes of `cmd /c "<exe>" args` only when the
// quoted part contains no special characters; a quoted path with '(' (e.g.
// C:\Users\bob(Technology)\...\flm.exe) loses its quotes and is split at the
// paren. Wrapping the whole command in one extra pair of quotes and passing /s
// makes cmd.exe strip exactly that outer pair, so `command` is parsed verbatim
// (its own quotes, redirections and pipes intact). /d skips AutoRun commands,
// which could otherwise write into the captured output.
inline std::string build_cmd_exe_command_line(const std::string& command) {
    return "cmd /d /s /c \"" + command + "\"";
}

} // namespace lemon::utils
