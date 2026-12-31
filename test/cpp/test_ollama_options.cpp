#include "lemon/server/gateway_conversion.h"

#include <cstdio>
#include <string>

using lemon::map_ollama_options;
using json = nlohmann::json;

struct TestResult {
    int passed = 0;
    int failed = 0;

    void check(bool condition, const std::string& name) {
        printf("[%s] %s\n", condition ? "PASS" : "FAIL", name.c_str());
        if (condition) {
            ++passed;
        } else {
            ++failed;
        }
    }
};

struct Case {
    const char* name;
    json options;
    json request;
    json expected;
    bool cloud = false;
};

static void test_map_ollama_options(TestResult& r) {
    const Case cases[] = {
        {"repeat_penalty in options",
         {{"repeat_penalty", 1.1}}, json::object(), {{"repeat_penalty", 1.1}}},
        {"repeat_penalty at the top level",
         json::object(), {{"repeat_penalty", 1.1}}, {{"repeat_penalty", 1.1}}},
        {"top level wins over options",
         {{"repeat_penalty", 1.1}}, {{"repeat_penalty", 1.0}}, {{"repeat_penalty", 1.0}}},
        {"num_predict becomes max_tokens",
         {{"num_predict", 32}}, json::object(), {{"max_tokens", 32}}},
        {"unmapped key is ignored",
         {{"num_ctx", 4096}}, json::object(), json::object()},
        {"cloud drops repeat_penalty in options and keeps the rest",
         {{"repeat_penalty", 1.1}, {"temperature", 0.5}}, json::object(), {{"temperature", 0.5}}, true},
        {"cloud drops repeat_penalty at the top level",
         json::object(), {{"repeat_penalty", 1.1}}, json::object(), true},
    };

    for (const auto& c : cases) {
        json openai_req = json::object();
        map_ollama_options(c.options, c.request, c.cloud, openai_req);
        r.check(openai_req == c.expected, c.name);
    }
}

int main() {
    TestResult r;
    printf("=== Ollama Options Mapping Unit Tests ===\n\n");

    test_map_ollama_options(r);

    printf("\n%d/%d tests passed\n", r.passed, r.passed + r.failed);
    return r.failed == 0 ? 0 : 1;
}
