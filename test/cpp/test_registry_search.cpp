// Registry search: which provider tasks each `kind` keeps, and the cache that keeps
// repeated searches off the registries' rate limits. No network: the cache is driven
// through its fetch seam and an injected clock.
#include <lemon/models/registry_search_cache.h>
#include <lemon/models/registry_types.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using lemon::RegistrySearchError;
using lemon::RegistrySearchFormat;
using lemon::RegistrySearchKind;
using lemon::RegistrySearchResponse;
using lemon::models::RegistrySearchCache;
using json = nlohmann::json;

static int g_failures = 0;

static void check(const char* name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++g_failures;
}

static std::vector<std::string> ids(const RegistrySearchResponse& response) {
    std::vector<std::string> out;
    for (const auto& result : response.results) out.push_back(result.repo_id);
    return out;
}

static void test_kind_filtering() {
    const json body = json::array({
        json{{"id", "org/text"}, {"pipeline_tag", "text-generation"}},
        json{{"id", "org/vision"}, {"pipeline_tag", "image-text-to-text"}},
        json{{"id", "org/embed"}, {"pipeline_tag", "feature-extraction"}},
        json{{"id", "org/sentence"}, {"pipeline_tag", "sentence-similarity"}},
        json{{"id", "org/rerank"}, {"pipeline_tag", "text-ranking"}},
        json{{"id", "org/image"}, {"pipeline_tag", "text-to-image"}},
        json{{"id", "org/edit"}, {"pipeline_tag", "image-to-image"}},
        json{{"id", "org/asr"}, {"pipeline_tag", "automatic-speech-recognition"}},
        json{{"id", "org/tts"}, {"pipeline_tag", "text-to-speech"}},
        json{{"id", "org/video"}, {"pipeline_tag", "text-to-video"}},
        json{{"id", "org/untagged"}},
    });
    const auto hf = lemon::models::huggingface_descriptor().id;
    const auto search = [&](RegistrySearchKind kind) {
        return ids(lemon::normalize_registry_search_response(hf, body, 50, kind));
    };

    const std::vector<std::string> llm = {"org/text", "org/vision", "org/embed", "org/sentence",
                                          "org/rerank", "org/untagged"};
    check("llm keeps text, vision, embedding and reranking models", search(RegistrySearchKind::Llm) == llm);
    check("llm is the default kind",
          ids(lemon::normalize_registry_search_response(hf, body, 50)) == llm);
    check("image keeps generation and editing pipelines",
          search(RegistrySearchKind::Image) ==
              std::vector<std::string>({"org/image", "org/edit", "org/untagged"}));
    check("transcription keeps speech recognition",
          search(RegistrySearchKind::Transcription) ==
              std::vector<std::string>({"org/asr", "org/untagged"}));
    check("tts keeps text to speech",
          search(RegistrySearchKind::Tts) == std::vector<std::string>({"org/tts", "org/untagged"}));
    check("all keeps every repository", search(RegistrySearchKind::All).size() == body.size());

    const json modelscope = {{"data", {{"models", json::array({
        json{{"id", "ms/sd"}, {"task", "text-to-image-synthesis"}},
        json{{"id", "ms/asr"}, {"task", "auto-speech-recognition"}},
    })}}}};
    const auto ms = lemon::models::modelscope_descriptor().id;
    check("ModelScope's image task spelling counts as image",
          ids(lemon::normalize_registry_search_response(ms, modelscope, 50,
                                                        RegistrySearchKind::Image)) ==
              std::vector<std::string>({"ms/sd"}));
    check("ModelScope's speech recognition spelling counts as transcription",
          ids(lemon::normalize_registry_search_response(ms, modelscope, 50,
                                                        RegistrySearchKind::Transcription)) ==
              std::vector<std::string>({"ms/asr"}));
}

static void test_kind_names() {
    bool round_trips = true;
    for (const auto kind : {RegistrySearchKind::Llm, RegistrySearchKind::Image,
                            RegistrySearchKind::Transcription, RegistrySearchKind::Tts,
                            RegistrySearchKind::All}) {
        const auto parsed =
            lemon::parse_registry_search_kind(lemon::registry_search_kind_name(kind));
        round_trips = round_trips && parsed && *parsed == kind;
    }
    check("every kind name parses back to its kind", round_trips);
    check("unknown kind names are rejected",
          !lemon::parse_registry_search_kind("chat") && !lemon::parse_registry_search_kind("") &&
              !lemon::parse_registry_search_kind("LLM"));
}

struct FakeClock {
    RegistrySearchCache::Clock::time_point now = RegistrySearchCache::Clock::time_point{} +
                                                 std::chrono::hours(1);
    std::function<RegistrySearchCache::Clock::time_point()> fn() {
        return [this] { return now; };
    }
};

static RegistrySearchCache::Request request(const std::string& query,
                                            RegistrySearchKind kind = RegistrySearchKind::Llm) {
    return {lemon::models::huggingface_descriptor().id, query, 12, RegistrySearchFormat::Gguf,
            kind};
}

static RegistrySearchResponse answer(const std::string& repo) {
    RegistrySearchResponse response;
    lemon::RegistrySearchResult result;
    result.repo_id = repo;
    response.results.push_back(result);
    response.total = 1;
    return response;
}

static void test_cache_reuses_answers() {
    FakeClock clock;
    RegistrySearchCache cache(RegistrySearchCache::Policy{}, clock.fn());
    int fetches = 0;
    const auto fetch = [&] {
        ++fetches;
        return answer("org/model-" + std::to_string(fetches));
    };

    const auto first = cache.search(request("Qwen3"), fetch);
    const auto again = cache.search(request("qwen3"), fetch);
    check("a repeated search is answered from memory, whatever its case",
          fetches == 1 && ids(again) == ids(first));

    cache.search(request("qwen3", RegistrySearchKind::Image), fetch);
    auto other_format = request("qwen3");
    other_format.format = RegistrySearchFormat::Any;
    cache.search(other_format, fetch);
    auto other_limit = request("qwen3");
    other_limit.limit = 30;
    cache.search(other_limit, fetch);
    auto other_source = request("qwen3");
    other_source.source = lemon::models::modelscope_descriptor().id;
    cache.search(other_source, fetch);
    check("kind, format, limit and source each make a different search", fetches == 5);

    clock.now += std::chrono::minutes(5);
    cache.search(request("qwen3"), fetch);
    check("an answer older than the TTL is fetched again", fetches == 6);

    int failures = 0;
    const auto failing = [&]() -> RegistrySearchResponse {
        ++failures;
        throw std::runtime_error("network down");
    };
    for (int attempt = 0; attempt < 2; ++attempt) {
        try {
            cache.search(request("llama"), failing);
        } catch (const std::runtime_error&) {
        }
    }
    check("a failed search is not cached", failures == 2);
}

static void test_cache_is_bounded() {
    FakeClock clock;
    RegistrySearchCache::Policy policy;
    policy.max_entries = 2;
    RegistrySearchCache cache(policy, clock.fn());
    int fetches = 0;
    const auto fetch = [&] {
        ++fetches;
        return answer("org/model");
    };
    cache.search(request("aaa"), fetch);
    clock.now += std::chrono::seconds(1);
    cache.search(request("bbb"), fetch);
    clock.now += std::chrono::seconds(1);
    cache.search(request("ccc"), fetch);
    cache.search(request("bbb"), fetch);
    cache.search(request("ccc"), fetch);
    check("a full cache keeps its newest answers", fetches == 3);
    cache.search(request("aaa"), fetch);
    check("a full cache drops its oldest answer", fetches == 4);
}

static void test_cache_shares_searches_in_flight() {
    RegistrySearchCache cache;
    std::mutex mutex;
    std::condition_variable changed;
    bool started = false;
    bool release = false;
    std::atomic<int> fetches{0};
    const auto slow = [&] {
        ++fetches;
        std::unique_lock<std::mutex> lock(mutex);
        started = true;
        changed.notify_all();
        changed.wait(lock, [&] { return release; });
        return answer("org/slow");
    };

    RegistrySearchResponse first;
    RegistrySearchResponse second;
    std::thread owner([&] { first = cache.search(request("gemma"), slow); });
    {
        std::unique_lock<std::mutex> lock(mutex);
        changed.wait(lock, [&] { return started; });
    }
    std::thread waiter([&] { second = cache.search(request("gemma"), slow); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    {
        std::lock_guard<std::mutex> lock(mutex);
        release = true;
    }
    changed.notify_all();
    owner.join();
    waiter.join();
    check("identical searches in flight share one request",
          fetches == 1 && ids(first) == ids(second) && ids(first).size() == 1);

    started = false;
    release = false;
    std::atomic<int> failing_fetches{0};
    const auto failing = [&]() -> RegistrySearchResponse {
        ++failing_fetches;
        std::unique_lock<std::mutex> lock(mutex);
        started = true;
        changed.notify_all();
        changed.wait(lock, [&] { return release; });
        throw RegistrySearchError(502, "upstream broke");
    };
    std::atomic<int> errors{0};
    const auto run = [&] {
        try {
            cache.search(request("phi"), failing);
        } catch (const RegistrySearchError& error) {
            if (error.status_code() == 502) ++errors;
        }
    };
    std::thread failing_owner(run);
    {
        std::unique_lock<std::mutex> lock(mutex);
        changed.wait(lock, [&] { return started; });
    }
    std::thread failing_waiter(run);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    {
        std::lock_guard<std::mutex> lock(mutex);
        release = true;
    }
    changed.notify_all();
    failing_owner.join();
    failing_waiter.join();
    check("a search waiting on a failed one gets its error",
          errors == 2 && failing_fetches <= 2 && failing_fetches >= 1);
}

static void test_cache_backs_off_after_rate_limit() {
    FakeClock clock;
    RegistrySearchCache cache(RegistrySearchCache::Policy{}, clock.fn());
    int fetches = 0;
    const auto fetch = [&] {
        ++fetches;
        return answer("org/model");
    };
    cache.search(request("cached"), fetch);

    const auto limited = [&]() -> RegistrySearchResponse {
        ++fetches;
        throw RegistrySearchError(429, "slow down", 30);
    };
    try {
        cache.search(request("first"), limited);
    } catch (const RegistrySearchError&) {
    }
    check("the 429 itself reaches the caller", fetches == 2);

    int retry_after = 0;
    int status = 0;
    try {
        cache.search(request("second"), fetch);
    } catch (const RegistrySearchError& error) {
        status = error.status_code();
        retry_after = error.retry_after_seconds();
    }
    check("a rate-limited registry is not asked again within Retry-After",
          fetches == 2 && status == 429 && retry_after > 0 && retry_after <= 30);
    check("cached answers are still served while cooling down",
          ids(cache.search(request("cached"), fetch)).size() == 1 && fetches == 2);

    auto other_source = request("second");
    other_source.source = lemon::models::modelscope_descriptor().id;
    cache.search(other_source, fetch);
    check("another registry is unaffected", fetches == 3);

    clock.now += std::chrono::seconds(31);
    cache.search(request("second"), fetch);
    check("the registry is asked again once Retry-After has passed", fetches == 4);

    const auto limited_without_header = [&]() -> RegistrySearchResponse {
        ++fetches;
        throw RegistrySearchError(429, "slow down");
    };
    try {
        cache.search(request("third"), limited_without_header);
    } catch (const RegistrySearchError&) {
    }
    clock.now += std::chrono::seconds(59);
    bool still_cooling = false;
    try {
        cache.search(request("fourth"), fetch);
    } catch (const RegistrySearchError& error) {
        still_cooling = error.status_code() == 429;
    }
    clock.now += std::chrono::seconds(2);
    cache.search(request("fourth"), fetch);
    check("a 429 without Retry-After cools down for the default minute",
          still_cooling && fetches == 6);
}

int main() {
    test_kind_filtering();
    test_kind_names();
    test_cache_reuses_answers();
    test_cache_is_bounded();
    test_cache_shares_searches_in_flight();
    test_cache_backs_off_after_rate_limit();
    std::printf("\n%s: %d failure(s)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
