#include "lemon/utils/cmd_command_line.h"

#include <cstdio>
#include <string>
#include <vector>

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

// True when `ch` appears outside double quotes, where cmd.exe treats it as an
// operator instead of a path character.
bool unquoted(const std::string& command, char ch) {
    bool in_quotes = false;
    for (char c : command) {
        if (c == '"') {
            in_quotes = !in_quotes;
        } else if (c == ch && !in_quotes) {
            return true;
        }
    }
    return false;
}

std::string quoted(const std::string& path) {
    return "\"" + path + "\"";
}

} // namespace

int main() {
    const std::string paren_path =
        "C:\\Users\\bob(Technology)\\.cache\\lemonade\\bin\\flm\\npu\\flm.exe";

    check("whole command is wrapped in one outer quote pair with /d /s /c",
          build_cmd_exe_command_line("flm list") == "cmd /d /s /c \"flm list\"");

    const std::string old_style = "cmd /c " + quoted(paren_path) + " list --json";
    check("model reproduces #2264: old form drops quotes around a path with '('",
          unquoted(cmd_processed_command(old_style), '('));

    const std::vector<std::string> commands = {
        // FLM callers (fastflowlm_models.cpp)
        quoted(paren_path) + " list --filter installed --quiet --json 2>NUL",
        quoted(paren_path) + " list --json",
        quoted(paren_path) + " version --json 2>NUL",
        quoted(paren_path) + " validate --json",
        quoted("C:\\Program Files (x86)\\FLM\\flm.exe") + " version --json 2>NUL",
        quoted("C:\\Users\\a & b ^c\\flm.exe") + " list --json",
        quoted("C:\\Users\\bob\\flm.exe") + " list --json",
        // Unquoted callers (system_info.cpp, llamacpp_server.cpp)
        "nvidia-smi --query-gpu=memory.total --format=csv,noheader,nounits",
        "llama-server --version 2>NUL",
        // Multiple quoted arguments and a pipe
        quoted(paren_path) + " run " + quoted("a b") + " | findstr x",
    };

    for (const auto& command : commands) {
        const std::string processed =
            cmd_processed_command(build_cmd_exe_command_line(command));
        check(("cmd.exe sees the command verbatim: " + command).c_str(),
              processed == command);
    }

    const std::string flm = quoted("C:\\Users\\a & b ^c (x)\\flm.exe") + " list --json 2>NUL";
    const std::string processed = cmd_processed_command(build_cmd_exe_command_line(flm));
    check("special characters in the exe path stay inside quotes",
          !unquoted(processed, '(') && !unquoted(processed, ')') &&
          !unquoted(processed, '&') && !unquoted(processed, '^'));
    check("redirection after the quoted path stays active",
          unquoted(processed, '>'));

    return failures == 0 ? 0 : 1;
}
