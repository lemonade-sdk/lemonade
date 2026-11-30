#include "lemon_cli/lemonade_client.h"

#include <cstdio>
#include <functional>
#include <stdexcept>
#include <string>

using lemonade::LemonadeClient;

namespace {

// Nothing listens on port 1 on a developer machine or CI runner, so the connection is refused.
constexpr int kClosedPort = 1;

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

std::string error_from(const std::function<void()>& call) {
    try {
        call();
    } catch (const std::exception& e) {
        return e.what();
    }
    return "<no error>";
}

void test_request_error_names_the_url(TestResult& r) {
    LemonadeClient client("127.0.0.1", kClosedPort, "");
    const std::string message = error_from([&] { client.make_request("/api/v1/health"); });
    r.check(message.find("Could not connect") != std::string::npos, "request reports a connect failure");
    r.check(message.find("http://127.0.0.1:1") != std::string::npos, "request error names the URL tried: " + message);
}

void test_stream_error_names_the_url(TestResult& r) {
    LemonadeClient client("127.0.0.1", kClosedPort, "");
    const std::string message = error_from([&] {
        client.make_request("/api/v1/pull", "POST", "{}", "application/json",
                            [](const std::string&, const std::string&) {});
    });
    r.check(message.find("http://127.0.0.1:1") != std::string::npos, "stream error names the URL tried: " + message);
}

} // namespace

int main() {
    TestResult r;
    printf("=== CLI Connect Error Unit Tests ===\n\n");

    test_request_error_names_the_url(r);
    test_stream_error_names_the_url(r);

    printf("\n%d passed, %d failed\n", r.passed, r.failed);
    return r.failed == 0 ? 0 : 1;
}
