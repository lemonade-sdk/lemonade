#include "lemon/utils/cmd_command_line.h"

#include <cstdio>
#include <string>

using lemon::utils::build_cmd_exe_command_line;

namespace {

int failures = 0;

void check(const char* name, bool condition) {
    std::printf("[%s] %s\n", condition ? "PASS" : "FAIL", name);
    if (!condition) {
        ++failures;
    }
}

// Model of the quote handling documented in `cmd /?` for the text after /c.
// Without /s, quotes survive only for `"<exe>"`-style input with exactly two
// quotes and no special characters between them; otherwise (and always with
// /s) a leading quote is removed together with the last quote on the line.
std::string cmd_processed_command(const std::string& cmdline) {
    const std::string marker = " /c ";
    const size_t pos = cmdline.find(marker);
    const bool has_s = cmdline.find(" /s ") != std::string::npos &&
                       cmdline.find(" /s ") < pos;
    std::string rest = cmdline.substr(pos + marker.size());
    if (rest.empty() || rest.front() != '"') {
        return rest;
    }
    if (!has_s) {
        const size_t second = rest.find('"', 1);
        const bool two_quotes = second != std::string::npos &&
                                rest.find('"', second + 1) == std::string::npos;
        const std::string inner = two_quotes ? rest.substr(1, second - 1) : "";
        const bool special = inner.find_first_of("&<>()@^|") != std::string::npos;
        const bool whitespace = inner.find(' ') != std::string::npos;
        if (two_quotes && !special && whitespace) {
            return rest;
        }
    }
    rest.erase(0, 1);
    const size_t last = rest.rfind('"');
    if (last != std::string::npos) {
        rest.erase(last, 1);
    }
    return rest;
}

} // namespace

int main() {
    const std::string paren_command =
        "\"C:\\Users\\bob(x)\\flm.exe\" list --json 2>NUL";

    check("unquoted command is wrapped with /d /s /c",
          build_cmd_exe_command_line("flm list") == "cmd /d /s /c \"flm list\"");

    check("quoted path with '(' is wrapped in one outer quote pair",
          build_cmd_exe_command_line(paren_command) ==
              "cmd /d /s /c \"\"C:\\Users\\bob(x)\\flm.exe\" list --json 2>NUL\"");

    check("old form drops quotes around a path with '('",
          cmd_processed_command("cmd /c " + paren_command) != paren_command);

    check("new form keeps quotes around a path with '('",
          cmd_processed_command(build_cmd_exe_command_line(paren_command)) ==
              paren_command);

    return failures == 0 ? 0 : 1;
}
