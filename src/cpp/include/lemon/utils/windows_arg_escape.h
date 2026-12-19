#pragma once

#include <string>

namespace lemon::utils {

// Quote one argument for a Windows command line (CommandLineToArgvW rules):
// backslashes are literal except before a quote, where each is doubled;
// a quote itself is escaped as \". The closing quote counts, so a trailing
// backslash (e.g. a drive root "D:\") must be doubled or it would escape
// the closing quote and corrupt the argument.
inline std::string escape_windows_arg(const std::string& arg) {
    std::string result = "\"";
    size_t backslashes = 0;
    for (char c : arg) {
        if (c == '\\') {
            ++backslashes;
            continue;
        }
        if (c == '"') {
            result.append(backslashes * 2 + 1, '\\');
            result += '"';
        } else {
            result.append(backslashes, '\\');
            result += c;
        }
        backslashes = 0;
    }
    result.append(backslashes * 2, '\\');
    result += '"';
    return result;
}

}  // namespace lemon::utils
