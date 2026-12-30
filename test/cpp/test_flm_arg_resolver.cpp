#include "lemon/backends/fastflowlm/flm_arg_resolver.h"

#include <cstdio>
#include <exception>
#include <string>
#include <vector>

using lemon::ModelType;
using lemon::backends::build_flm_serve_args;
using lemon::backends::FLMArgResolution;
using lemon::backends::FlmModelSource;
using lemon::backends::resolve_flm_args;

namespace {

std::string join(const std::vector<std::string>& values) {
    std::string output;
    for (const auto& value : values) {
        if (!output.empty()) {
            output += " ";
        }
        output += value;
    }
    return output;
}

bool expect_args(const char* name, const std::string& input, int ctx_size,
                 const std::string& expected,
                 FlmModelSource source = FlmModelSource::Catalog) {
    try {
        FLMArgResolution resolution = resolve_flm_args(input, ctx_size, source);
        std::string actual = join(resolution.args);
        bool ok = actual == expected;
        std::printf("[%s] %s\n  got:  %s\n  want: %s\n",
                    ok ? "PASS" : "FAIL", name, actual.c_str(), expected.c_str());
        return ok;
    } catch (const std::exception& e) {
        std::printf("[FAIL] %s\n  unexpected error: %s\n", name, e.what());
        return false;
    }
}

bool expect_error(const char* name, const std::string& input, int ctx_size,
                  const std::string& expected_substring,
                  FlmModelSource source = FlmModelSource::Catalog) {
    try {
        (void)resolve_flm_args(input, ctx_size, source);
    } catch (const std::exception& e) {
        std::string message = e.what();
        bool ok = message.find(expected_substring) != std::string::npos;
        std::printf("[%s] %s\n  error: %s\n",
                    ok ? "PASS" : "FAIL", name, message.c_str());
        return ok;
    }

    std::printf("[FAIL] %s\n  expected error containing: %s\n",
                name, expected_substring.c_str());
    return false;
}

bool expect_serve_args(const char* name, ModelType type, const std::string& checkpoint,
                       const std::vector<std::string>& expected,
                       const std::string& flm_args = "--pmode balanced",
                       FlmModelSource source = FlmModelSource::Catalog) {
    const auto resolution = resolve_flm_args(flm_args, 8192, source);
    const auto actual = build_flm_serve_args(type, checkpoint, 8192, 8001, resolution, source);
    const bool ok = actual == expected;
    std::printf("[%s] %s\n  got:  %s\n  want: %s\n",
                ok ? "PASS" : "FAIL", name, join(actual).c_str(), join(expected).c_str());
    return ok;
}

} // namespace

int main() {
    int failures = 0;

    failures += !expect_serve_args("R2T2 ASR", ModelType::TRANSCRIPTION, "r2t2:1.7b",
        {"serve", "--asr", "r2t2:1.7b", "--port", "8001", "--host", "127.0.0.1",
         "--pmode", "balanced", "--quiet"});
    failures += !expect_serve_args("Whisper ASR", ModelType::TRANSCRIPTION, "whisper-v3:turbo",
        {"serve", "--asr", "whisper-v3:turbo", "--port", "8001", "--host", "127.0.0.1",
         "--pmode", "balanced", "--quiet"});
    failures += !expect_serve_args("embedding", ModelType::EMBEDDING, "embed-gemma:300m",
        {"serve", "--embed", "1", "--port", "8001", "--host", "127.0.0.1",
         "--pmode", "balanced", "--quiet"});
    failures += !expect_serve_args("decision", ModelType::CLASSIFICATION, "d3:lite",
        {"serve", "--decision", "d3:lite", "--port", "8001", "--host", "127.0.0.1",
         "--pmode", "balanced", "--quiet"});
    failures += !expect_serve_args("chat", ModelType::LLM, "inkling-2:mini",
        {"serve", "inkling-2:mini", "--ctx-len", "8192", "--port", "8001", "--host", "127.0.0.1",
         "--pmode", "balanced", "--quiet"});

    failures += !expect_serve_args("model folder", ModelType::LLM, "/models/My-Qwen3-NPU2",
        {"serve", "--model-dir", "/models/My-Qwen3-NPU2", "--ctx-len", "8192",
         "--port", "8001", "--host", "127.0.0.1",
         "--family", "qwen3", "--xclbin-folder", "Qwen3-4B-NPU2", "--quiet"},
        "--family qwen3 --xclbin-folder Qwen3-4B-NPU2", FlmModelSource::Folder);

    failures += !expect_args("empty args", "", 8192, "");
    failures += !expect_args(
        "all safe args",
        "--pmode balanced --prefill-chunk-len 4096 --img-pre-resize 3 "
        "--socket 20 --q-len 15 --preemption true",
        8192,
        "--pmode balanced --prefill-chunk-len 4096 --img-pre-resize 3 "
        "--socket 20 --q-len 15 --preemption 1");
    failures += !expect_args(
        "canonicalizes numeric and boolean values",
        "--socket 0010 --preemption false",
        8192,
        "--socket 10 --preemption 0");
    failures += !expect_args(
        "prefill auto value",
        "--prefill-chunk-len -1",
        8192,
        "--prefill-chunk-len -1");

    failures += !expect_error("host is blocked", "--host 0.0.0.0", 8192, "not allowed");
    failures += !expect_error("port is blocked", "--port 8000", 8192, "not allowed");
    failures += !expect_error("context override is blocked", "--ctx-len 16384", 8192, "not allowed");
    failures += !expect_error("model mode is blocked", "--asr 1", 8192, "not allowed");
    failures += !expect_error("embedding mode is blocked", "--embed 1", 8192, "not allowed");
    failures += !expect_error("quiet is blocked", "--quiet 1", 8192, "not allowed");
    failures += !expect_error("file input is blocked", "--prompt /etc/passwd", 8192, "not allowed");
    failures += !expect_error("positional command is blocked", "serve model", 8192, "canonical long flags");
    failures += !expect_error("short aliases are blocked", "-q 20", 8192, "canonical long flags");
    failures += !expect_error("equals syntax is blocked", "--q-len=20", 8192, "--flag=value");
    failures += !expect_error("unknown flag is blocked", "--future-flag 1", 8192, "not allowed");
    failures += !expect_error("duplicate flag is blocked", "--q-len 10 --q-len 20", 8192, "duplicate");
    failures += !expect_error("missing value is blocked", "--q-len", 8192, "requires a value");
    failures += !expect_error("quoted values are blocked", "--pmode \"balanced\"", 8192, "unquoted");
    failures += !expect_error("control characters are blocked", "--pmode balanced\n", 8192, "unquoted");
    failures += !expect_error("invalid power mode is blocked", "--pmode maximum", 8192, "must be one of");
    failures += !expect_error("zero prefill is blocked", "--prefill-chunk-len 0", 8192, "positive integer");
    failures += !expect_error("prefill over context is blocked", "--prefill-chunk-len 8193", 8192, "ctx_size");
    failures += !expect_error("negative resize is blocked", "--img-pre-resize -1", 8192, "between 0 and 4");
    failures += !expect_error("large resize is blocked", "--img-pre-resize 5", 8192, "between 0 and 4");
    failures += !expect_error("zero sockets are blocked", "--socket 0", 8192, "between 1 and 1024");
    failures += !expect_error("large queue is blocked", "--q-len 1025", 8192, "between 1 and 1024");
    failures += !expect_error("non-integer queue is blocked", "--q-len ten", 8192, "integer value");
    failures += !expect_error("invalid boolean is blocked", "--preemption yes", 8192, "0, 1, false, true");
    failures += !expect_error(
        "too many arguments are blocked",
        "--pmode balanced --prefill-chunk-len 1 --img-pre-resize 1 --socket 1 "
        "--q-len 1 --preemption 1 --family a --xclbin-folder b --pmode turbo",
        8192,
        "too many arguments",
        FlmModelSource::Folder);

    failures += !expect_args(
        "a model folder takes every flag at once",
        "--family qwen3.5 --xclbin-folder Qwen3.5-9B-NPU2 --pmode balanced "
        "--prefill-chunk-len 1 --img-pre-resize 1 --socket 1 --q-len 1 --preemption 1",
        8192,
        "--family qwen3.5 --xclbin-folder Qwen3.5-9B-NPU2 --pmode balanced "
        "--prefill-chunk-len 1 --img-pre-resize 1 --socket 1 --q-len 1 --preemption 1",
        FlmModelSource::Folder);
    failures += !expect_error("a model folder needs a family", "", 8192,
                              "--family <family>", FlmModelSource::Folder);
    failures += !expect_error("kernels alone do not name the family",
                              "--xclbin-folder Qwen3-4B-NPU2", 8192,
                              "--family <family>", FlmModelSource::Folder);
    failures += !expect_error("family is blocked for a catalog model", "--family qwen3", 8192,
                              "extra_models_dir");
    failures += !expect_error("kernels are blocked for a catalog model",
                              "--xclbin-folder Qwen3-4B-NPU2", 8192, "extra_models_dir");
    for (const char* value :
         {"../Qwen3-4B-NPU2", "/tmp/xclbins", "..", "a/../b", "--host", "a\\b", "C:"}) {
        failures += !expect_error("kernels are named, never located",
                                  std::string("--family qwen3 --xclbin-folder ") + value, 8192,
                                  "must be a name", FlmModelSource::Folder);
    }
    failures += !expect_error("model-dir stays managed", "--family qwen3 --model-dir /tmp/x", 8192,
                              "not allowed", FlmModelSource::Folder);

    if (failures != 0) {
        std::printf("%d FLM argument resolver test(s) failed\n", failures);
        return 1;
    }

    std::printf("All FLM argument resolver tests passed\n");
    return 0;
}
