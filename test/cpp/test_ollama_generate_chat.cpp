#include "lemon/server/gateway_conversion.h"

#include <cstdio>
#include <nlohmann/json.hpp>
#include <string>

using json = nlohmann::json;
using lemon::ollama_generate_messages;
using lemon::ollama_response_format;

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

static void test_format_json(TestResult& r) {
    const json rf = ollama_response_format("json");
    r.check(rf == json{{"type", "json_object"}}, "format json becomes json_object");
}

static void test_format_schema(TestResult& r) {
    const json schema = json::parse(R"({"type":"object","properties":{"age":{"type":"integer"}}})");
    const json rf = ollama_response_format(schema);
    r.check(rf.value("type", "") == "json_schema", "schema format becomes json_schema");
    r.check(rf.contains("json_schema") && rf["json_schema"].value("schema", json()) == schema,
            "schema is passed through unchanged");
    r.check(rf.contains("json_schema") && !rf["json_schema"].value("name", "").empty(),
            "json_schema has a name");
}

static void test_format_nothing(TestResult& r) {
    r.check(ollama_response_format(json()).is_null(), "missing format asks for nothing");
    r.check(ollama_response_format("").is_null(), "empty format asks for nothing");
    r.check(ollama_response_format("yaml").is_null(), "unknown string format asks for nothing");
}

static void test_messages_system_first(TestResult& r) {
    const json messages = ollama_generate_messages("Answer in French.", "Hello", json());
    r.check(messages.is_array() && messages.size() == 2, "system and prompt make two messages");
    r.check(messages.size() == 2 && messages[0] == json{{"role", "system"}, {"content", "Answer in French."}},
            "system message comes first");
    r.check(messages.size() == 2 && messages[1].value("role", "") == "user", "prompt is the user message");
    r.check(messages.size() == 2 && messages[1].value("content", json()) == "Hello",
            "prompt without media stays a plain string");
}

static void test_messages_without_system_prompt(TestResult& r) {
    const json messages = ollama_generate_messages("", "Hello", json());
    r.check(messages.size() == 1 && messages[0].value("role", "") == "user",
            "no system message when system is empty");
}

static void test_messages_with_media(TestResult& r) {
    const json messages = ollama_generate_messages("Be brief.", "Describe this", json::array({"AAAA"}));
    r.check(messages.size() == 2, "system plus media prompt make two messages");
    const json& content = messages.size() == 2 ? messages[1]["content"] : json();
    r.check(content.is_array() && content.size() == 2, "media prompt has text and image parts");
    r.check(content.is_array() && content.size() == 2 &&
                content[0] == json{{"type", "text"}, {"text", "Describe this"}},
            "text part comes first");
    r.check(content.is_array() && content.size() == 2 &&
                content[1]["image_url"].value("url", "") == "data:image/png;base64,AAAA",
            "image is attached as a data URL");
}

int main() {
    TestResult r;
    printf("=== Ollama Generate Chat Unit Tests ===\n\n");

    test_format_json(r);
    test_format_schema(r);
    test_format_nothing(r);
    test_messages_system_first(r);
    test_messages_without_system_prompt(r);
    test_messages_with_media(r);

    printf("\n%d passed, %d failed\n", r.passed, r.failed);
    return r.failed == 0 ? 0 : 1;
}
