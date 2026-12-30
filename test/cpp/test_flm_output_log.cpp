#include "lemon/backends/fastflowlm/flm_output_log.h"

#include <cstdio>
#include <string>

using lemon::backends::FlmOutputClassifier;
using lemon::backends::flm_error_message;
using lemon::utils::ProcessLineClassifier;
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

template <typename Classifier>
void expect(Classifier& classify, const std::string& line, ProcessLineLevel expected) {
    const ProcessLineLevel actual = classify(line);
    const bool ok = actual == expected;
    std::printf("[%s] %-8s <- %s\n", ok ? "PASS" : "FAIL", level_name(actual), line.c_str());
    if (!ok) {
        std::printf("  want: %s\n", level_name(expected));
        ++failures;
    }
}

void expect(const std::string& line, ProcessLineLevel expected) {
    FlmOutputClassifier classify;
    expect(classify, line, expected);
}

void expect_message(const std::string& line, const std::string& expected) {
    const std::string actual = flm_error_message(line);
    const bool ok = actual == expected;
    std::printf("[%s] error message '%s' <- %s\n", ok ? "PASS" : "FAIL", actual.c_str(),
                line.c_str());
    if (!ok) ++failures;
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

    // Older FLM, and newer FLM with FLM_LOG_CONTENT set, print the body as indented JSON.
    {
        FlmOutputClassifier stdout_stream;
        expect(stdout_stream, "[LOG]  Body: ", ProcessLineLevel::Debug);
        expect(stdout_stream, "{", ProcessLineLevel::Debug);
        expect(stdout_stream, "    \"messages\": [", ProcessLineLevel::Debug);
        expect(stdout_stream, "        {", ProcessLineLevel::Debug);
        expect(stdout_stream, "            \"content\": \"my secret ...failed error\",", ProcessLineLevel::Debug);
        expect(stdout_stream, "            \"role\": \"user\"", ProcessLineLevel::Debug);
        expect(stdout_stream, "        }", ProcessLineLevel::Debug);
        expect(stdout_stream, "    ],", ProcessLineLevel::Debug);
        expect(stdout_stream, "    \"options\": {", ProcessLineLevel::Debug);
        expect(stdout_stream, "        \"stop\": [\"Error\"]", ProcessLineLevel::Debug);
        expect(stdout_stream, "    },", ProcessLineLevel::Debug);
        expect(stdout_stream, "    \"stream\": true", ProcessLineLevel::Debug);
        expect(stdout_stream, "}", ProcessLineLevel::Debug);
        expect(stdout_stream, "[ERROR]  Failed to load model: llama3.2:1b", ProcessLineLevel::Error);
        expect(stdout_stream, "    indented text after the body", ProcessLineLevel::Info);
    }
    {
        FlmOutputClassifier stdout_stream;
        expect(stdout_stream, "[LOG]  Body: \r", ProcessLineLevel::Debug);
        expect(stdout_stream, "[\r", ProcessLineLevel::Debug);
        expect(stdout_stream, "    \"failed\"\r", ProcessLineLevel::Debug);
        expect(stdout_stream, "]\r", ProcessLineLevel::Debug);
        expect(stdout_stream, "[FLM]  WebServer started", ProcessLineLevel::Info);
    }
    {
        // Another I/O thread can print between the header and the body.
        FlmOutputClassifier stdout_stream;
        expect(stdout_stream, "[LOG]  Body: ", ProcessLineLevel::Debug);
        expect(stdout_stream, "[FLM]  Loading model", ProcessLineLevel::Info);
        expect(stdout_stream, "", ProcessLineLevel::Drop);
        expect(stdout_stream, "{", ProcessLineLevel::Debug);
        expect(stdout_stream, "    \"content\": \"secret error\"", ProcessLineLevel::Debug);
        expect(stdout_stream, "}", ProcessLineLevel::Debug);
        expect(stdout_stream, "Failed to load model: llama3.2:1b", ProcessLineLevel::Error);
    }
    {
        // A line printed inside a body is classified on its own; the body stays hidden.
        FlmOutputClassifier stdout_stream;
        expect(stdout_stream, "[LOG]  Body: ", ProcessLineLevel::Debug);
        expect(stdout_stream, "{", ProcessLineLevel::Debug);
        expect(stdout_stream, "    \"model\": \"llama3.2:1b\",", ProcessLineLevel::Debug);
        expect(stdout_stream, "[ERROR]  NPU device not found", ProcessLineLevel::Error);
        expect(stdout_stream, "    \"content\": \"failed\"", ProcessLineLevel::Debug);
        expect(stdout_stream, "}", ProcessLineLevel::Debug);
        expect(stdout_stream, "    indented text after the body", ProcessLineLevel::Info);
    }
    {
        FlmOutputClassifier stdout_stream;
        expect(stdout_stream, "[LOG]  Body: ", ProcessLineLevel::Debug);
        expect(stdout_stream, "{}", ProcessLineLevel::Debug);
        expect(stdout_stream, "404 error not found", ProcessLineLevel::Error);
    }
    {
        // A header with no body behind it does not hide the next line.
        FlmOutputClassifier stdout_stream;
        expect(stdout_stream, "[LOG]  Body: ", ProcessLineLevel::Debug);
        expect(stdout_stream, "[ERROR]  NPU device not found", ProcessLineLevel::Error);
    }
    {
        // The single-line summary opens no body record.
        FlmOutputClassifier stdout_stream;
        expect(stdout_stream, "[LOG]  Body (812 bytes; FLM_LOG_CONTENT=1 shows the text): "
                              "{\"messages\":\"<3 items>\",\"stream\":true}",
               ProcessLineLevel::Debug);
        expect(stdout_stream, "    indented", ProcessLineLevel::Info);
    }
    {
        // Each stream keeps its own state.
        FlmOutputClassifier stdout_stream;
        FlmOutputClassifier stderr_stream;
        expect(stdout_stream, "[LOG]  Body: ", ProcessLineLevel::Debug);
        expect(stdout_stream, "{", ProcessLineLevel::Debug);
        expect(stderr_stream, "    stderr text", ProcessLineLevel::Info);
        expect(stdout_stream, "    \"content\": \"secret\"", ProcessLineLevel::Debug);
        FlmOutputClassifier copy = stdout_stream;
        expect(copy, "}", ProcessLineLevel::Debug);
        expect(stdout_stream, "    \"stream\": true", ProcessLineLevel::Debug);
    }
    {
        // The process layer copies one classifier per reader and keeps a pristine copy.
        const ProcessLineClassifier pristine = FlmOutputClassifier{};
        ProcessLineClassifier stdout_reader = pristine;
        ProcessLineClassifier stderr_reader = pristine;
        expect(stdout_reader, "{", ProcessLineLevel::Debug);
        expect(stdout_reader, "    \"content\": \"secret error\"", ProcessLineLevel::Debug);
        expect(stderr_reader, "    stderr error", ProcessLineLevel::Error);
        ProcessLineClassifier restarted = pristine;
        expect(restarted, "    restarted error", ProcessLineLevel::Error);
        expect(stdout_reader, "}", ProcessLineLevel::Debug);
    }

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

    expect_message("[ERROR]  --family nope cannot run this model folder\r",
                   "--family nope cannot run this model folder");
    expect_message("[ERROR]", "");
    expect_message("[ERROR]  \r", "");
    expect_message("Error parsing arguments: unrecognised option '--model-dir'",
                   "Error parsing arguments: unrecognised option '--model-dir'");
    expect_message("[LOG]  Body: [ERROR] typed by a user", "");
    expect_message("[FLM]  WebServer started on port 8001 with 4 I/O threads", "");

    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("All FLM output classification tests passed\n");
    return 0;
}
