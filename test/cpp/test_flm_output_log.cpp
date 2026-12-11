#include "lemon/backends/fastflowlm/flm_output_log.h"

#include <cstdio>
#include <string>

using lemon::backends::classify_flm_output_line;
using lemon::utils::ProcessLineLevel;

namespace {

const char* level_name(ProcessLineLevel level) {
    switch (level) {
    case ProcessLineLevel::Drop: return "drop";
    case ProcessLineLevel::Debug: return "debug";
    case ProcessLineLevel::Info: return "info";
    case ProcessLineLevel::Warning: return "warning";
    case ProcessLineLevel::Error: return "error";
    }
    return "?";
}

int failures = 0;

void expect(const std::string& line, ProcessLineLevel expected) {
    const ProcessLineLevel actual = classify_flm_output_line(line);
    const bool ok = actual == expected;
    std::printf("[%s] %-8s <- %s\n", ok ? "PASS" : "FAIL", level_name(actual), line.c_str());
    if (!ok) {
        std::printf("  want: %s\n", level_name(expected));
        ++failures;
    }
}

}  // namespace

int main() {
    // A readiness/watchdog probe of /api/tags, as flm serve prints it.
    expect("[\xF0\x9F\x94\x97 ]  TCP connection established - Remote: 127.0.0.1:51234",
           ProcessLineLevel::Debug);
    expect("================================================", ProcessLineLevel::Debug);
    expect("[\xE2\xAC\x87\xEF\xB8\x8F ]  Incoming Request: GET", ProcessLineLevel::Debug);
    expect("[LOG]  Time stamp: 10:42:07 12-10-2026", ProcessLineLevel::Debug);
    expect("[LOG]  Target: /api/tags", ProcessLineLevel::Debug);
    expect("[LOG]  Target: /v1/systemone/models", ProcessLineLevel::Debug);
    expect("[LOG]  Version: 11", ProcessLineLevel::Debug);
    expect("[LOG]  Keep-Alive: 1", ProcessLineLevel::Debug);
    expect("", ProcessLineLevel::Drop);
    expect("\r", ProcessLineLevel::Drop);
    expect("flm.http_response id=req-1 method=GET route=/v1/systemone/models status=200",
           ProcessLineLevel::Debug);
    expect("flm.http_response id=req-4 method=GET route=/v1/models status=304",
           ProcessLineLevel::Debug);

    // Request bodies are summarized without user text, and the summary stays out of INFO.
    expect("[LOG]  Body (812 bytes; FLM_LOG_CONTENT=1 shows the text): "
           "{\"messages\":\"<3 items>\",\"model\":\"llama3.2:1b\",\"stream\":true}",
           ProcessLineLevel::Debug);
    expect("[LOG]  Body: ", ProcessLineLevel::Debug);

    // Failures stay visible.
    expect("flm.http_response id=req-2 method=POST route=/v1/chat/completions status=500",
           ProcessLineLevel::Warning);
    expect("flm.http_response id=req-3 method=GET route=unmatched status=404",
           ProcessLineLevel::Warning);
    expect("[WARNING]  --auto-model is enabled without --decision", ProcessLineLevel::Warning);
    expect("[Warning]  Default model tag not found. Falling back", ProcessLineLevel::Warning);
    expect("[ERROR]  NPU device not found", ProcessLineLevel::Error);
    expect("Failed to load model: llama3.2:1b", ProcessLineLevel::Error);
    expect("[LOG]  Error parsing request body: <hidden>", ProcessLineLevel::Error);

    expect("[FLM]  WebServer started on port 8001 with 4 I/O threads", ProcessLineLevel::Info);
    expect("Enter 'exit' to stop the server", ProcessLineLevel::Drop);

    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("All FLM output classification tests passed\n");
    return 0;
}
