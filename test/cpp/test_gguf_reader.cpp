// Standalone test for the GGUF KV-header reader (src/cpp/include/lemon/gguf_reader.h).

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "lemon/gguf_reader.h"

namespace {

int failures = 0;

void check(bool condition, const std::string& description) {
    if (condition) {
        std::cout << "  PASS: " << description << "\n";
    } else {
        std::cout << "  FAIL: " << description << "\n";
        ++failures;
    }
}

// A GGUF header written by hand, in the order the fields appear on disk.
class GgufWriter {
  public:
    void header(uint64_t kv_count) {
        bytes_.append("GGUF", 4);
        put(3u);
        put<uint64_t>(0);  // tensor_count: the reader never reads past the KV pairs
        put<uint64_t>(kv_count);
    }

    void string(const std::string& key, const std::string& value) {
        put_string(key);
        put<uint32_t>(8);  // STRING
        put_string(value);
    }

    void int32(const std::string& key, int32_t value) {
        put_string(key);
        put<uint32_t>(4);  // INT32
        put(value);
    }

    void boolean(const std::string& key, bool value) {
        put_string(key);
        put<uint32_t>(7);  // BOOL
        put<uint8_t>(value ? 1 : 0);
    }

    void float_array(const std::string& key, size_t count) {
        put_string(key);
        put<uint32_t>(9);  // ARRAY
        put<uint32_t>(6);  // FLOAT32
        put<uint64_t>(count);
        for (size_t i = 0; i < count; ++i) put(static_cast<float>(i));
    }

    void bool_array(const std::string& key, const std::vector<uint8_t>& values) {
        put_string(key);
        put<uint32_t>(9);
        put<uint32_t>(7); // BOOL
        put<uint64_t>(values.size());
        for (auto v : values) put(v);
    }

    void int_array(const std::string& key, const std::vector<int32_t>& values) {
        put_string(key);
        put<uint32_t>(9);
        put<uint32_t>(5); // INT32
        put<uint64_t>(values.size());
        for (auto v : values) put(v);
    }

    void oversized_int_array(const std::string& key, uint64_t count) {
        put_string(key);
        put<uint32_t>(9);
        put<uint32_t>(5);  // INT32
        put<uint64_t>(count);  // No elements: reader must reject before allocation
    }

    void string_array(const std::string& key, const std::vector<std::string>& values) {
        put_string(key);
        put<uint32_t>(9);  // ARRAY
        put<uint32_t>(8);  // STRING
        put<uint64_t>(values.size());
        for (const auto& value : values) put_string(value);
    }

    void write(const std::filesystem::path& path) const {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(bytes_.data(), static_cast<std::streamsize>(bytes_.size()));
    }

  private:
    template <typename T>
    void put(T value) {
        bytes_.append(reinterpret_cast<const char*>(&value), sizeof(T));
    }

    void put_string(const std::string& value) {
        put<uint64_t>(value.size());
        bytes_.append(value);
    }

    std::string bytes_;
};

}  // namespace

int main() {
    std::cout << "=== GGUF reader tests ===\n";

    const auto dir = std::filesystem::temp_directory_path() / "lemonade_gguf_reader_test";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const auto path = dir / "model.gguf";

    // A vocabulary with entries that read like capability hints, followed by the keys
    // that do. A miscounted skip lands mid-string and loses everything after it.
    GgufWriter writer;
    writer.header(9);
    writer.string("tokenizer.ggml.tokens", "vision");
    writer.string_array("tokenizer.ggml.tokens_array", {"vision encoder", "tool_call", "image"});
    writer.float_array("tokenizer.ggml.scores", 2048);
    writer.string("general.architecture", "qwen2");
    writer.int32("qwen2.context_length", 4096);
    writer.int32("qwen2.nextn_predict_layers", 1);
    writer.string("general.name", "Qwen Vision Tune");
    writer.string("tokenizer.chat_template", "<|im_start|>tool_call ...");
    writer.int32("qwen2.block_count", 32);
    writer.write(path);

    lemon::GgufMetadata meta;
    check(lemon::read_gguf_metadata(meta, path.string()), "reads a header with arrays before the keys");
    check(meta.architecture == "qwen2", "architecture survives the skipped arrays");
    check(meta.context_length == 4096, "context length survives the skipped arrays");
    check(meta.block_count == 32, "block count after a long header is read");
    check(meta.caps.mtp, "an int32 nextn_predict_layers sets mtp");
    check(meta.caps.vision, "a hint-bearing key names the vision capability");
    check(meta.caps.tool_calling, "the chat template names the tool-calling capability");

    lemon::GgufMetadata scalar_template;
    std::string text;
    check(lemon::parse_gguf_metadata(scalar_template, path.string(),
                                    [&](const std::string& value) { text = value; }) &&
              text == "<|im_start|>tool_call ...",
          "visitor receives the original scalar template");

    GgufWriter templates;
    templates.header(4);
    templates.string("general.name", "unrelated name");
    templates.string("tokenizer.chat_template.tools", "named template");
    templates.string("tokenizer.ggml.tokens", "vocabulary");
    templates.string_array("tokenizer.chat_template", {"first", "second"});
    templates.write(path);

    lemon::GgufMetadata parsed;
    std::vector<std::string> seen;
    const auto visit = [&](const std::string& value) { seen.push_back(value); };
    check(lemon::parse_gguf_metadata(parsed, path.string(), visit) &&
              seen == std::vector<std::string>{"first", "second"},
          "only default chat template entries reach the visitor");

    // Only hint-bearing keys carry capabilities: a vocabulary entry that happens to
    // read like a hint must not label the model.
    GgufWriter quiet;
    quiet.header(3);
    quiet.string_array("tokenizer.ggml.tokens", {"vision", "image", "tool_call"});
    quiet.string("general.architecture", "llama");
    quiet.int32("llama.context_length", 2048);
    quiet.write(path);

    lemon::GgufMetadata alone;
    check(lemon::read_gguf_metadata(alone, path.string()), "reads a header whose arrays carry no hints");
    check(alone.context_length == 2048, "context length read after a hint-free vocabulary");
    check(!alone.caps.vision, "vocabulary entries do not name the vision capability");
    check(!alone.caps.tool_calling, "vocabulary entries do not name the tool-calling capability");

    // GGUF does not fix the key order: SystemOne keys written before
    // general.architecture still count.
    GgufWriter decision;
    decision.header(4);
    decision.boolean("modern-bert.attention.causal", false);
    decision.string("modern-bert.decision.type", "laya");
    decision.int32("modern-bert.decision.max_head_tokens", 192);
    decision.string("general.architecture", "modern-bert");
    decision.write(path);

    lemon::GgufMetadata early;
    check(lemon::read_gguf_metadata(early, path.string()), "reads decision keys before the architecture");
    check(!early.causal_attention, "attention.causal before the architecture is read");
    check(early.decision_type == "laya", "decision.type before the architecture is read");
    check(early.decision_max_head_tokens == 192, "decision.max_head_tokens before the architecture is read");

    GgufWriter foreign;
    foreign.header(3);
    foreign.string("clip.decision.type", "laya");
    foreign.boolean("clip.attention.causal", false);
    foreign.string("general.architecture", "llama");
    foreign.write(path);

    lemon::GgufMetadata other;
    check(lemon::read_gguf_metadata(other, path.string()), "reads decision keys of another prefix");
    check(other.decision_type.empty() && other.causal_attention,
          "decision keys of another prefix are ignored");

    GgufWriter mixed;
    mixed.header(5);
    mixed.boolean("qwen35.attention.causal", false);
    mixed.string("qwen35.decision.type", "vllm-d3");
    mixed.boolean("other.attention.causal", true);
    mixed.string("other.decision.type", "laya");
    mixed.string("general.architecture", "qwen35");
    mixed.write(path);

    lemon::GgufMetadata both;
    check(lemon::read_gguf_metadata(both, path.string()), "reads decision keys of two prefixes");
    check(!both.causal_attention && both.decision_type == "vllm-d3",
          "a later key of another prefix does not replace the architecture's key");

    GgufWriter gemma;
    gemma.header(4);
    gemma.string("general.architecture", "gemma4");
    gemma.int32("gemma4.block_count", 48);
    gemma.int32("gemma4.attention.sliding_window", 1024);
    gemma.int32("gemma4.attention.key_length_swa", 256);
    gemma.write(path);
    lemon::GgufMetadata gemma_meta;
    check(lemon::read_gguf_metadata(gemma_meta, path.string()), "reads Gemma4 metadata");
    check(gemma_meta.sliding_window == 1024, "reads bounded SWA window");

    // F16 K/V can have different dimensions; explicit patterns may be stored
    // as GGUF BOOL arrays or as integer arrays of 0/1 values.
    GgufWriter full;
    full.header(12);
    full.string("general.architecture", "gemma4");
    full.int32("gemma4.block_count", 4);
    full.int32("gemma4.embedding_length", 1024);
    full.int32("gemma4.attention.head_count", 8);
    full.int_array("gemma4.attention.head_count_kv", {1, 8, 4, 2});
    full.int32("gemma4.attention.key_length", 64);
    full.int32("gemma4.attention.value_length", 128);
    full.int32("gemma4.attention.key_length_swa", 16);
    full.int32("gemma4.attention.value_length_swa", 32);
    full.int32("gemma4.attention.sliding_window", 1024);
    full.bool_array("gemma4.attention.sliding_window_pattern", {0, 1, 0, 1});
    full.int32("gemma4.attention.shared_kv_layers", 0);
    full.write(path);
    lemon::GgufMetadata full_meta;
    check(lemon::read_gguf_metadata(full_meta, path.string()),
          "GGUF bool array and variable K/V header parsed");
    check(full_meta.sliding_window_pattern == std::vector<bool>({false,true,false,true}),
          "explicit BOOL pattern is kept in layer order");
    check(full_meta.head_count_kv_per_layer == std::vector<int64_t>({1,8,4,2}),
          "variable KV heads are preserved");
    check(full_meta.head_count == 8 && full_meta.key_length == 64 &&
          full_meta.value_length == 128 && full_meta.key_length_swa == 16 &&
          full_meta.value_length_swa == 32,
          "different full and SWA K/V dimensions read exactly");

    GgufWriter numeric;
    numeric.header(4);
    numeric.string("general.architecture", "gemma3");
    numeric.int32("gemma3.block_count", 4);
    numeric.int_array("gemma3.attention.sliding_window_pattern", {1,0,1,0});
    numeric.int32("gemma3.attention.sliding_window", 1024);
    numeric.write(path);
    lemon::GgufMetadata integer_meta;
    check(lemon::read_gguf_metadata(integer_meta, path.string()) &&
          integer_meta.sliding_window_pattern_valid &&
          integer_meta.sliding_window_pattern == std::vector<bool>({true,false,true,false}),
          "GGUF 0/1 integer per-layer pattern accepted");

    GgufWriter scalar;
    scalar.header(3);
    scalar.string("general.architecture", "cohere2moe");
    scalar.int32("cohere2moe.block_count", 8);
    scalar.int32("cohere2moe.attention.sliding_window_pattern", 4);
    scalar.write(path);
    lemon::GgufMetadata scalar_meta;
    check(lemon::read_gguf_metadata(scalar_meta, path.string()) &&
          scalar_meta.sliding_window_pattern_scalar_present &&
          scalar_meta.sliding_window_pattern_period == 4,
          "GGUF scalar periodic pattern is retained for architecture phase");

    GgufWriter broken;
    broken.header(4);
    broken.string("general.architecture", "gemma3");
    broken.int32("gemma3.block_count", 4);
    broken.int_array("gemma3.attention.sliding_window_pattern", {1,2,0,1});
    broken.int32("gemma3.attention.value_length", 128);
    broken.write(path);
    lemon::GgufMetadata broken_meta;
    check(lemon::read_gguf_metadata(broken_meta, path.string()) &&
          !broken_meta.sliding_window_pattern_valid &&
          broken_meta.value_length == 128,
          "invalid array elements force fallback without losing reader alignment");

    GgufWriter explicit_zero;
    explicit_zero.header(3);
    explicit_zero.string("general.architecture", "gemma2");
    explicit_zero.int32("gemma2.block_count", 4);
    explicit_zero.int32("gemma2.attention.sliding_window", 0);
    explicit_zero.write(path);
    lemon::GgufMetadata zero_meta;
    check(lemon::read_gguf_metadata(zero_meta, path.string()) &&
          !zero_meta.bounded_swa_metadata_valid,
          "invalid explicit window does not inherit implicit Gemma2 default");

    GgufWriter duplicate;
    duplicate.header(4);
    duplicate.string("general.architecture", "gemma3");
    duplicate.int32("gemma3.block_count", 4);
    duplicate.bool_array("gemma3.attention.sliding_window_pattern", {1, 0, 1, 0});
    duplicate.bool_array("gemma3.attention.sliding_window_pattern", {1, 0, 1, 0});
    duplicate.write(path);
    lemon::GgufMetadata duplicate_meta;
    check(lemon::read_gguf_metadata(duplicate_meta, path.string()) &&
          !duplicate_meta.sliding_window_pattern_valid,
          "contradictory duplicated GGUF SWA patterns force fallback");

    GgufWriter unsupported;
    unsupported.header(4);
    unsupported.string("general.architecture", "gemma3");
    unsupported.int32("gemma3.block_count", 4);
    unsupported.float_array("gemma3.attention.sliding_window_pattern", 4);
    unsupported.int32("gemma3.attention.key_length", 128);
    unsupported.write(path);
    lemon::GgufMetadata unsupported_meta;
    check(lemon::read_gguf_metadata(unsupported_meta, path.string()) &&
          !unsupported_meta.sliding_window_pattern_valid &&
          unsupported_meta.key_length == 128,
          "unsupported GGUF pattern element type is skipped safely");

    GgufWriter huge_heads;
    huge_heads.header(3);
    huge_heads.string("general.architecture", "gemma4");
    huge_heads.int32("gemma4.block_count", 4);
    huge_heads.oversized_int_array("gemma4.attention.head_count_kv", uint64_t{1} << 40);
    huge_heads.write(path);
    lemon::GgufMetadata huge_heads_meta;
    huge_heads_meta.architecture = "sentinel";
    huge_heads_meta.block_count = 77;
    check(!lemon::read_gguf_metadata(huge_heads_meta, path.string()) &&
          huge_heads_meta.architecture == "sentinel" && huge_heads_meta.block_count == 77,
          "malformed GGUF must leave caller metadata untouched");

    // Mixed recurrent/attention architectures may have zero KV heads on
    // recurrent layers. This is not a corrupt GGUF header.
    GgufWriter zero_heads;
    zero_heads.header(3);
    zero_heads.string("general.architecture", "llama");
    zero_heads.int32("llama.block_count", 4);
    zero_heads.int_array("llama.attention.head_count_kv", {0, 8, 0, 8});
    zero_heads.write(path);
    lemon::GgufMetadata zero_heads_meta;
    check(lemon::read_gguf_metadata(zero_heads_meta, path.string()) &&
          zero_heads_meta.head_count_kv_per_layer ==
              std::vector<int64_t>({0, 8, 0, 8}),
          "zero KV-head layers remain accepted by GGUF reader");

    GgufWriter huge_blocks;
    huge_blocks.header(3);
    huge_blocks.string("general.architecture", "gemma4");
    huge_blocks.int32("gemma4.block_count", INT32_MAX);
    huge_blocks.int32("gemma4.attention.head_count_kv", 8);
    huge_blocks.write(path);
    lemon::GgufMetadata huge_blocks_meta;
    huge_blocks_meta.architecture = "sentinel";
    check(!lemon::read_gguf_metadata(huge_blocks_meta, path.string()) &&
          huge_blocks_meta.architecture == "sentinel",
          "scalar-block failure must not expose partial GGUF metadata");

    using Status = lemon::GgufArchitectureStatus;
    const auto architecture_of = [&](const GgufWriter& file, std::string& architecture) {
        file.write(path);
        architecture.clear();
        return lemon::read_gguf_architecture(path.string(), architecture);
    };
    std::string architecture;

    GgufWriter arch_last;
    arch_last.header(6);
    arch_last.string("general.architecturf", "decoy");
    arch_last.string_array("gemma3.attention.sliding_window_pattern", {"full", "sliding"});
    arch_last.float_array("tokenizer.ggml.scores", 2048);
    arch_last.boolean("tokenizer.ggml.add_bos_token", true);
    arch_last.int32("gemma3.block_count", 4);
    arch_last.string("general.architecture", "gemma3");
    check(architecture_of(arch_last, architecture) == Status::Found && architecture == "gemma3",
          "architecture is found after every other value type");

    GgufWriter arch_first;
    arch_first.header(1000);
    arch_first.string("general.architecture", "qwen3");
    check(architecture_of(arch_first, architecture) == Status::Found && architecture == "qwen3",
          "architecture read stops at the key");

    GgufWriter no_arch;
    no_arch.header(1);
    no_arch.int32("general.file_type", 1);
    check(architecture_of(no_arch, architecture) == Status::Missing, "absent architecture is missing");

    GgufWriter empty_arch;
    empty_arch.header(1);
    empty_arch.string("general.architecture", "");
    check(architecture_of(empty_arch, architecture) == Status::Missing, "empty architecture is missing");

    GgufWriter cut_off;
    cut_off.header(1);
    cut_off.oversized_int_array("gemma3.layers", 1000);
    check(architecture_of(cut_off, architecture) == Status::Unreadable,
          "header cut off inside its last array is unreadable");

    GgufWriter overflowing;
    overflowing.header(2);
    overflowing.oversized_int_array("gemma3.layers", UINT64_MAX);
    check(architecture_of(overflowing, architecture) == Status::Unreadable,
          "overflowing array length is unreadable");

    GgufWriter long_arch;
    long_arch.header(1);
    long_arch.string("general.architecture", std::string(4096, 'a'));
    check(architecture_of(long_arch, architecture) == Status::Unreadable && architecture.empty(),
          "oversized architecture is unreadable");

    GgufWriter over_budget;
    over_budget.header(2);
    over_budget.string("general.description", std::string(33 * 1024 * 1024, 'a'));
    over_budget.string("general.architecture", "qwen3");
    check(architecture_of(over_budget, architecture) == Status::Unreadable,
          "strings past the scan budget are unreadable");

    std::ofstream(path, std::ios::binary | std::ios::trunc) << "not a gguf";
    check(lemon::read_gguf_architecture(path.string(), architecture) == Status::Unreadable &&
              lemon::read_gguf_architecture((dir / "absent.gguf").string(), architecture) ==
                  Status::Unreadable,
          "non-GGUF and absent files are unreadable");

    std::filesystem::remove_all(dir);
    std::cout << (failures == 0 ? "PASSED: all checks passed\n" : "FAILED: some checks failed\n");
    return failures == 0 ? 0 : 1;
}
