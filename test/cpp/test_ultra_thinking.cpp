#include "lemon/ultra_options.h"
#include "lemon/ultra_stream.h"
#include "lemon/ultra_thinking.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <thread>

using namespace lemon::ultra;
using namespace std::chrono_literals;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

json completion(json message, const std::string& finish = "stop", bool usage = true) {
    message["role"] = "assistant";
    json result = {{"id", "test"}, {"object", "chat.completion"}, {"model", "test"},
        {"choices", json::array({{{"index", 0}, {"message", message}, {"finish_reason", finish}}})}};
    if (usage) result["usage"] = {{"prompt_tokens", 10}, {"completion_tokens", 5}, {"total_tokens", 15},
        {"prompt_tokens_details", {{"cached_tokens", 3}}}};
    return result;
}

json call(const std::string& name, const json& args, int id) {
    return completion({{"content", nullptr}, {"tool_calls", json::array({{
        {"id", "call_" + std::to_string(id)}, {"type", "function"},
        {"function", {{"name", name}, {"arguments", args.dump()}}}
    }})}}, "tool_calls");
}

json request() {
    return {{"model", "test"}, {"messages", json::array({
        {{"role", "system"}, {"content", "Original system constraints"}},
        {{"role", "user"}, {"content", "Original question"}}
    })}, {"x_lemonade_thinking", "ultra"}, {"stream", false}};
}

void wait_for(const std::function<bool()>& condition, const char* message) {
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (!condition()) {
        if (std::chrono::steady_clock::now() >= deadline) throw std::runtime_error(message);
        std::this_thread::sleep_for(1ms);
    }
}

void test_options() {
    for (int i = 0; i <= 3; ++i) require(worker_count(i) == i, "worker count");
    for (const json& bad : {json(-1), json(4), json(1.5), json("2"), json(true)}) {
        bool threw = false;
        try { (void)worker_count(bad); } catch (const std::invalid_argument&) { threw = true; }
        require(threw, "invalid worker count accepted");
    }
    require(total_llama_context(32768, 3) == 131072, "fixed per-slot CTX");
    require(per_slot_auto_context(65536, 3) == 16384, "auto total budget");
    require(per_slot_auto_context(-2, 3) == -2, "fixed sentinel");
    require(tool_schema(3).dump().find(roles[1].prompt) == std::string::npos, "role prompt leaked to main");
}

void test_fork_join(bool loom) {
    std::atomic<int> active{0}, main_round{0}, finished{0};
    std::atomic<bool> coordinator_continued{false};
    std::vector<std::string> events;
    const auto inference = [&](const json& req, std::atomic<bool>& cancel) -> json {
        require(req["model"] == "test", "worker selected another model");
        require(!req.contains("x_lemonade_thinking"), "recursive Ultra");
        const auto system = req["messages"][0]["content"].get<std::string>();
        const bool dispatch = system.find("Ultra dispatch only") != std::string::npos;
        require(req["chat_template_kwargs"]["enable_thinking"] == !dispatch, "wrong thinking mode for generation");
        require(system.find("Original system constraints") != std::string::npos, "system constraints lost");
        if (system.find("private Ultra specialist") != std::string::npos) {
            require(!req.contains("tools"), "worker received executable tools");
            require(req["messages"].dump().find("Original question") != std::string::npos, "worker missing user question");
            require(req["messages"].dump().find("call_") == std::string::npos, "worker received private main transcript");
            ++active;
            wait_for([&] { return coordinator_continued.load() || cancel.load(); }, "worker was run synchronously");
            --active;
            ++finished;
            return completion({{"content", "Independent report"}});
        }
        switch (++main_round) {
            case 1:
                require(dispatch && req["tools"].size() == 1, "dispatch must expose only delegate");
                return call("ultra_delegate", {{"tasks", json::array({
                    {{"role", "coder"}, {"task", "Design the code"}},
                    {{"role", "reviewer"}, {"task", "Check the constraints"}}
                })}}, 1);
            case 2:
                wait_for([&] { return active.load() == 2 || cancel.load(); }, "both workers must overlap with main");
                require(active.load() == 2, "workers were not concurrent");
                require(req["tool_choice"] == "none", "parallel work must prevent immediate join");
                coordinator_continued.store(true);
                return completion({{"content", "Coordinator candidate"}});
            case 3:
                require(req["tool_choice"] == "auto", "private tools not restored after work");
                require(req["messages"].dump().find("Coordinator candidate") != std::string::npos, "coordinator work lost");
                require(req["messages"].dump().find("Independent report") != std::string::npos, "first report not collected");
                return call("ultra_join", {{"wait", "all"}, {"finalize", true}}, 3);
            case 4:
                require(finished.load() == 2, "finalized before joining workers");
                require(!req.contains("tools"), "private tool schemas leaked into final call");
                require(req["messages"].dump().find("Independent report") != std::string::npos, "reports missing from synthesis");
                return completion({{"content", "Final answer"}});
            default: throw std::runtime_error("Unexpected coordinator call");
        }
    };
    Run run(request(), 2, loom, inference, [&](const json& e) { events.push_back(e.value("event", "")); }, [] { return false; });
    const auto response = run.execute();
    require(response["choices"][0]["message"]["content"] == "Final answer", "wrong final answer");
    require(response["usage"]["prompt_tokens"] == 60, "aggregate prompt tokens");
    require(response["usage"]["completion_tokens"] == 30, "aggregate completion tokens");
    require(response["usage"]["prompt_tokens_details"]["cached_tokens"] == 18, "aggregate cached tokens");
    const auto& meta = response["x_lemonade_ultra"];
    require(meta["started"] == 2 && meta["completed"] == 2 && meta["failed"] == 0, "worker lifecycle");
    require(meta["final_usage"]["prompt_tokens"] == 10, "context vs total usage");
    require(meta["max_inflight_workers"] == 2, "max concurrent workers");
    require(std::count(events.begin(), events.end(), "worker_started") == 2, "missing delegate events");
    require(std::count(events.begin(), events.end(), "worker_completed") == 2, "missing completion events");
}

void test_join_any_and_reuse() {
    std::atomic<int> round{0}, first_workers{0};
    std::atomic<bool> release_slow{false};
    const auto inference = [&](const json& req, std::atomic<bool>& cancel) -> json {
        const auto system = req["messages"][0]["content"].get<std::string>();
        if (system.find("private Ultra specialist") != std::string::npos) {
            const auto context = req["messages"].dump();
            if (context.find("slow task") != std::string::npos) {
                ++first_workers;
                wait_for([&] { return release_slow.load() || cancel.load(); }, "slow worker not released");
            } else if (context.find("fast task") != std::string::npos) {
                ++first_workers;
            }
            return completion({{"content", "report"}}, "stop", false); // unknown usage
        }
        switch (++round) {
            case 1: return call("ultra_delegate", {{"tasks", json::array({
                {{"role", "solver"}, {"task", "slow task"}}, {{"role", "solver"}, {"task", "fast task"}}
            })}}, 1);
            case 2:
                require(req["tool_choice"] == "none", "missing first parallel work phase");
                return completion({{"content", "first candidate"}});
            case 3:
                require(first_workers.load() >= 1 && !release_slow.load(), "automatic join(any) waited for slow worker");
                require(req["messages"].dump().find("first candidate") != std::string::npos, "first draft lost");
                return call("ultra_delegate", {{"tasks", json::array({{{"role", "critic"}, {"task", "followup"}}})}}, 3);
            case 4:
                require(req["tool_choice"] == "none", "missing second parallel work phase");
                return completion({{"content", "second candidate"}});
            case 5:
                release_slow.store(true);
                return call("ultra_join", {{"wait", "all"}, {"finalize", true}}, 5);
            case 6: return completion({{"content", "done"}});
            default: throw std::runtime_error("unexpected round");
        }
    };
    Run run(request(), 2, false, inference, {}, [] { return false; });
    const auto response = run.execute();
    require(response["x_lemonade_ultra"]["started"] == 3, "slot not reused");
    require(!response.contains("usage"), "fabricated aggregate usage from incomplete samples");
}

void test_cancel_and_drain() {
    std::atomic<int> live{0}, round{0};
    std::atomic<bool> disconnected{false};
    const auto inference = [&](const json& req, std::atomic<bool>& cancel) -> json {
        const auto system = req["messages"][0]["content"].get<std::string>();
        if (system.find("private Ultra specialist") != std::string::npos) {
            ++live;
            wait_for([&] { return cancel.load(); }, "worker did not receive cancellation");
            --live;
            return completion({{"content", "cancelled"}});
        }
        if (++round == 1) return call("ultra_delegate", {{"tasks", json::array({{{"role", "coder"}, {"task", "long task"}}})}}, 1);
        wait_for([&] { return live.load() == 1; }, "worker never started");
        disconnected.store(true);
        wait_for([&] { return cancel.load(); }, "main did not receive cancellation");
        return completion({{"content", "cancelled"}});
    };
    bool threw = false;
    try {
        Run run(request(), 1, false, inference, {}, [&] { return disconnected.load(); });
        (void)run.execute();
    } catch (const std::runtime_error&) { threw = true; }
    require(threw && live.load() == 0, "cancel must drain workers before releasing lease");
}

void test_failed_worker_diagnostics() {
    int round = 0;
    std::atomic<bool> release_worker{false};
    json failure, coordinator_start, coordinator_end;
    const auto inference = [&](const json& req, std::atomic<bool>& cancel) -> json {
        const auto system = req["messages"][0]["content"].get<std::string>();
        if (system.find("private Ultra specialist") != std::string::npos) {
            wait_for([&] { return release_worker.load() || cancel.load(); }, "failed worker not released");
            auto response = completion({{"content", "partial"}}, "length");
            response["usage"]["completion_tokens"] = 16384;
            return response;
        }
        switch (++round) {
            case 1: return call("ultra_delegate", {{"tasks", json::array({{{"role", "coder"}, {"task", "Review the code"}}})}}, 1);
            case 2:
                release_worker.store(true);
                return completion({{"content", "Independent candidate"}});
            case 3: return call("ultra_join", {{"wait", "all"}, {"finalize", true}}, 3);
            case 4: return completion({{"content", "Final answer despite failed worker"}});
            default: throw std::runtime_error("Unexpected coordinator round");
        }
    };
    Run run(request(), 1, false, inference, [&](const json& e) {
        const auto kind = e.value("event", "");
        if (kind == "worker_failed") failure = e;
        if (kind == "coordinator_started") coordinator_start = e;
        if (kind == "coordinator_completed") coordinator_end = e;
    }, [] { return false; });
    const auto result = run.execute();
    require(result["x_lemonade_ultra"]["failed"] == 1, "worker failure lost");
    require(result["choices"][0]["finish_reason"] == "stop", "worker failure prevented recovery");
    require(failure["finish_reason"] == "length", "missing worker finish_reason");
    require(failure["completion_tokens"] == 16384, "missing worker token count");
    require(failure["error"].get<std::string>().find("finish_reason=length") != std::string::npos,
            "missing precise worker error");
    require(coordinator_start["round"] == 4 && coordinator_start["phase"] == "final", "missing coordinator start");
    require(coordinator_end["round"] == 4 && coordinator_end["completion_tokens"] == 5, "missing coordinator usage");
    require(generation_diagnostics(json::object()).empty(), "invented usage or finish reason");
}

void test_dispatch_fallback() {
    for (const bool loom : {false, true}) {
        int rounds = 0;
        const auto inference = [&](const json& req, std::atomic<bool>&) -> json {
            if (++rounds == 1) {
                require(req["chat_template_kwargs"]["enable_thinking"] == false, "dispatch is a control step");
                return completion({{"content", "NO_DELEGATION"}});
            }
            require(req["chat_template_kwargs"]["enable_thinking"] == true, "thinking must resume after dispatch");
            require(req["messages"].dump().find("NO_DELEGATION") == std::string::npos, "routing output leaked into solution");
            return completion({{"content", "Real answer"}});
        };
        Run run(request(), 1, loom, inference, {}, [] { return false; });
        const auto result = run.execute();
        require(rounds == 2, "unexpected fallback generations");
        require(result["choices"][0]["message"]["content"] == "Real answer", "dispatch output returned as answer");
        require(result["x_lemonade_ultra"]["started"] == 0, "unnecessary delegation forced");
        require(result["usage"]["completion_tokens"] == 10, "dispatch usage not counted");
    }
}

void test_same_round_join_deferred() {
    std::atomic<bool> release{false};
    int rounds = 0;
    const auto inference = [&](const json& req, std::atomic<bool>& cancel) -> json {
        if (req["messages"][0]["content"].get<std::string>().find("private Ultra specialist") != std::string::npos) {
            wait_for([&] { return release.load() || cancel.load(); }, "join bypassed parallel work");
            return completion({{"content", "specialist finding"}});
        }
        switch (++rounds) {
            case 1: return completion({{"content", "NO_DELEGATION"}});
            case 2: {
                auto mixed = call("ultra_delegate", {{"tasks", json::array({{{"role", "coder"}, {"task", "specific check"}}})}}, 1);
                const auto join_call = call("ultra_join", {{"wait", "all"}, {"finalize", true}}, 2);
                mixed["choices"][0]["message"]["tool_calls"].push_back(join_call["choices"][0]["message"]["tool_calls"][0]);
                return mixed;
            }
            case 3:
                require(req["tool_choice"] == "none", "join blocked work phase");
                require(req["messages"].dump().find("deferred") != std::string::npos, "same-round join was not deferred");
                release.store(true);
                return completion({{"content", "main candidate"}});
            case 4:
                require(req["messages"].dump().find("specialist finding") != std::string::npos, "missing worker evidence");
                return completion({{"content", "Final answer"}});
            default: throw std::runtime_error("unexpected round");
        }
    };
    Run run(request(), 1, false, inference, {}, [] { return false; });
    const auto result = run.execute();
    require(result["x_lemonade_ultra"]["completed"] == 1 && rounds == 4, "worker was not joined");
}

void test_private_stream() {
    const auto response = collect_completion(request(), [&](const std::string& body, httplib::DataSink& inner) {
        const auto req = json::parse(body);
        require(req["stream"] == true && req["stream_options"]["include_usage"] == true, "private SSE not requested");
        const std::string chunks =
            ": ping\n\n"
            "data: {\"id\":\"private\",\"created\":42,\"choices\":[{\"delta\":{\"reasoning_content\":\"private reasoning\"}}]}\n\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"report\"}}]}\n\n"
            "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
            "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":5}}\n\n"
            "data: [DONE]\n\n";
        for (std::size_t i = 0; i < chunks.size(); ++i) require(inner.write(chunks.data() + i, 1), "fragmented private SSE rejected");
        inner.done();
    });
    require(response["id"] == "private" && response["created"] == 42, "native metadata lost");
    require(response["choices"][0]["message"]["content"] == "report", "private report lost");
    require(response["choices"][0]["message"]["reasoning_content"] == "private reasoning", "private reasoning lost");
    require(response["usage"]["completion_tokens"] == 5, "actual usage lost");
    require(response["x_lemonade_private_stream"]["output_chunks"] == 2, "incorrect output chunk count");
    bool threw = false;
    try {
        (void)collect_completion(request(), [&](const std::string&, httplib::DataSink& inner) {
            const std::string partial = "data: {\"choices\":[{\"delta\":{\"content\":\"partial\"}}]}\n\n";
            inner.write(partial.data(), partial.size());
            inner.done();
        });
    } catch (const std::runtime_error&) { threw = true; }
    require(threw, "incomplete private stream accepted");
    const auto delegated = collect_completion(request(), [&](const std::string&, httplib::DataSink& inner) {
        auto send = [&](json chunk) {
            const std::string data = "data: " + chunk.dump() + "\n\n";
            require(inner.write(data.data(), data.size()), "tool fragment rejected");
        };
        auto fragment = [&](json call_fragment) {
            send({{"choices", json::array({{{"delta", {{"tool_calls", json::array({call_fragment})}}}}})}});
        };
        fragment({{"index", 0}, {"id", "call_1"}, {"function", {{"name", "ultra_delegate"}, {"arguments", "{\"tasks\":"}}}});
        fragment({{"index", 0}, {"function", {{"arguments", "[]}"}}}});
        send({{"choices", json::array({{{"delta", json::object()}, {"finish_reason", "tool_calls"}}})}});
        const std::string done = "data: [DONE]\n\n";
        require(inner.write(done.data(), done.size()), "DONE rejected");
        inner.done();
    });
    require(delegated["choices"][0]["message"]["tool_calls"][0]["function"]["arguments"] == "{\"tasks\":[]}", "private tool arguments were not reconstructed");
}

void test_stream() {
    httplib::DataSink outer;
    std::string wire;
    int closed = 0;
    outer.write = [&](const char* data, std::size_t n) { wire.append(data, n); return true; };
    outer.is_writable = [] { return true; };
    outer.done = [&] { ++closed; };
    Stream stream(outer, "test", true);
    stream.progress({{"event", "worker_started"}, {"id", 1}, {"role", "solver"}});
    const auto response = stream.native_final(request(), [&](const std::string& body, httplib::DataSink& inner) {
        require(json::parse(body)["stream"] == true, "final generation is not streaming");
        const std::string chunks = "data: {\"choices\":[{\"delta\":{\"content\":\"Final \"},\"finish_reason\":null}]}\n\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"answer\"},\"finish_reason\":null}]}\n\n"
            "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
            "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":5,\"total_tokens\":15}}\n\n"
            "data: [DONE]\n\n";
        for (std::size_t i = 0; i < chunks.size(); ++i) require(inner.write(chunks.data() + i, 1), "fragmented SSE rejected");
        inner.done();
    });
    require(response["choices"][0]["message"]["content"] == "Final answer", "SSE reconstruction");
    require(wire.find("Final ") != std::string::npos && wire.find("[DONE]") == std::string::npos, "native final not streamed or prematurely done");
    auto annotated = response;
    annotated["x_lemonade_ultra"] = {{"final_usage", response["usage"]}, {"model_calls", 4}};
    stream.finish(annotated);
    require(closed == 1 && wire.find("[DONE]") != std::string::npos, "stream termination");
}

int main() {
    try {
        test_options();
        test_fork_join(false);
        test_fork_join(true);
        test_join_any_and_reuse();
        test_cancel_and_drain();
        test_failed_worker_diagnostics();
        test_dispatch_fallback();
        test_same_round_join_deferred();
        test_private_stream();
        test_stream();
        std::cout << "UltraThinkingTest PASS\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& e) {
        std::cerr << "UltraThinkingTest FAIL: " << e.what() << '\n';
        return EXIT_FAILURE;
    }
}
