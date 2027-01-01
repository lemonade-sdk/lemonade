#include "lemon/backends/gufo/slot_cache.h"

#include <cstdlib>
#include <iostream>

using nlohmann::json;
namespace gufo = lemon::backends::gufo;

namespace {
int failures = 0;
void expect(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}
}  // namespace

int main() {
    // A generating session shaped like gufo's /slots output: n_prompt_tokens
    // stays at the admitted prompt size while n_decoded grows.
    json slots = json::array({{
        {"id", 0},
        {"n_ctx", 4096},
        {"speculative", true},
        {"is_processing", true},
        {"id_task", 7},
        {"task_id", 7},
        {"state", 1},
        {"n_prompt_tokens", 100},
        {"n_prompt_tokens_cache", 64},
        {"n_prompt_tokens_processed", 36},
        {"prompt_ms", 120.5},
        {"predicted_ms", 800.0},
        {"draft_rounds", 3},
        {"draft_proposed", 12},
        {"draft_accepted", 9},
        {"prompt", ""},
        {"next_token", json::array({{
            {"has_next_token", true},
            {"has_new_line", false},
            {"n_remain", 50},
            {"n_decoded", 42},
        }})},
        {"model", "qwen4-35b-a3b"},
    }});
    gufo::add_cache_token_counts(slots);
    expect(slots[0].value("n_cache_tokens", -1) == 142,
           "an active session reports prompt plus decoded tokens");
    expect(slots[0]["id"] == 0 && slots[0]["state"] == 1 &&
               slots[0]["model"] == "qwen4-35b-a3b",
           "the annotation leaves every other field intact");
    expect(slots[0]["next_token"][0]["n_decoded"] == 42, "next_token is not modified");

    // During partial prefill, only cached and processed tokens are occupied;
    // the whole admitted prompt must not be counted before it is processed.
    json partial = json::array({{
        {"n_prompt_tokens", 100},
        {"n_prompt_tokens_cache", 64},
        {"n_prompt_tokens_processed", 20},
        {"next_token", json::array({{{"n_decoded", 0}}})},
    }});
    gufo::add_cache_token_counts(partial);
    expect(partial[0]["n_cache_tokens"] == 84,
           "partial prefill counts cached and processed tokens, not the whole prompt");

    // Legacy slots without native cache/processed fields retain the fallback.
    json legacy = json::array({{
        {"n_prompt_tokens", 100},
        {"next_token", json::array({{{"n_decoded", 42}}})},
    }});
    gufo::add_cache_token_counts(legacy);
    expect(legacy[0]["n_cache_tokens"] == 142,
           "legacy slots use prompt plus decoded tokens");

    // gufo zeroes idle sessions rather than reporting the previous request.
    slots = json::array({{
        {"id", 1},
        {"is_processing", false},
        {"state", 0},
        {"n_prompt_tokens", 0},
        {"next_token", json::array({{{"has_next_token", false}, {"n_decoded", 0}}})},
    }});
    gufo::add_cache_token_counts(slots);
    expect(slots[0]["n_cache_tokens"] == 0, "an idle session reports zero occupancy");

    // Degenerate shapes fall back to prompt-only occupancy instead of failing.
    json no_next = json::array({{{"id", 2}, {"n_prompt_tokens", 100}}});
    gufo::add_cache_token_counts(no_next);
    expect(no_next[0]["n_cache_tokens"] == 100, "a slot without next_token keeps its prompt count");

    json empty_next = json::array({{
        {"id", 3}, {"n_prompt_tokens", 100}, {"next_token", json::array()},
    }});
    gufo::add_cache_token_counts(empty_next);
    expect(empty_next[0]["n_cache_tokens"] == 100, "an empty next_token keeps the prompt count");

    json null_entry = json::array({{
        {"id", 4}, {"n_prompt_tokens", 100}, {"next_token", json::array({nullptr})},
    }});
    gufo::add_cache_token_counts(null_entry);
    expect(null_entry[0]["n_cache_tokens"] == 100, "a non-object next_token entry is ignored");

    json object_next = json::array({{
        {"id", 5}, {"n_prompt_tokens", 100}, {"next_token", {{"n_decoded", 42}}},
    }});
    gufo::add_cache_token_counts(object_next);
    expect(object_next[0]["n_cache_tokens"] == 100, "only the array next_token shape is honored");

    json no_decoded = json::array({{
        {"id", 6}, {"n_prompt_tokens", 100}, {"next_token", json::array({{{"n_remain", 10}}})},
    }});
    gufo::add_cache_token_counts(no_decoded);
    expect(no_decoded[0]["n_cache_tokens"] == 100, "a missing n_decoded keeps the prompt count");

    json string_decoded = json::array({{
        {"id", 7}, {"n_prompt_tokens", 100}, {"next_token", json::array({{{"n_decoded", "42"}}})},
    }});
    gufo::add_cache_token_counts(string_decoded);
    expect(string_decoded[0]["n_cache_tokens"] == 100, "a non-integer n_decoded is ignored");

    // Slots without a usable prompt count are skipped, not annotated.
    json no_prompt = json::array({{
        {"id", 8}, {"next_token", json::array({{{"n_decoded", 42}}})},
    }});
    gufo::add_cache_token_counts(no_prompt);
    expect(!no_prompt[0].contains("n_cache_tokens"), "a slot without n_prompt_tokens is untouched");

    json float_prompt = json::array({{{"id", 9}, {"n_prompt_tokens", 100.5}}});
    gufo::add_cache_token_counts(float_prompt);
    expect(!float_prompt[0].contains("n_cache_tokens"), "a non-integer n_prompt_tokens is untouched");

    // Hostile or empty payloads pass through without throwing.
    json junk = json::array({"junk", 42, nullptr});
    const json junk_before = junk;
    gufo::add_cache_token_counts(junk);
    expect(junk == junk_before, "non-object entries are left alone");

    json empty = json::array();
    gufo::add_cache_token_counts(empty);
    expect(empty.empty(), "an empty slot list is a no-op");

    // Mixed batches annotate each session independently.
    json mixed = json::array({
        {{"id", 10}, {"n_prompt_tokens", 200},
         {"next_token", json::array({{{"n_decoded", 8}}})}},
        {{"id", 11}, {"n_prompt_tokens", 300}},
    });
    gufo::add_cache_token_counts(mixed);
    expect(mixed[0]["n_cache_tokens"] == 208 && mixed[1]["n_cache_tokens"] == 300,
           "mixed sessions are annotated independently");

    if (failures == 0) std::cout << "Gufo slot cache-token tests passed\n";
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}