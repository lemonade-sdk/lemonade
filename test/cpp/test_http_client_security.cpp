// Unit tests for the HttpSecurityPolicy trust boundaries applied by
// lemon::utils::HttpClient. A local httplib server on loopback stands in for
// both a Lemonade-managed backend and an external host so we can exercise the
// scheme and redirect restrictions without real TLS.
//
// Checks use an explicit pass/fail counter (not assert()) so the test stays
// effective under the Release build the CI `default` preset uses, where
// -DNDEBUG would compile assert() to a no-op.

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include <httplib.h>
#include <curl/curl.h>

#include <lemon/utils/http_client.h>

using lemon::utils::HttpClient;
using lemon::utils::HttpSecurityPolicy;
using lemon::utils::MultipartField;

#ifndef _WIN32
class EnvVarGuard {
public:
    explicit EnvVarGuard(const char* name) : name_(name) {
        const char* value = std::getenv(name);
        present_ = value != nullptr;
        if (present_) value_ = value;
    }
    ~EnvVarGuard() {
        if (present_) setenv(name_.c_str(), value_.c_str(), 1);
        else unsetenv(name_.c_str());
    }

private:
    std::string name_;
    std::string value_;
    bool present_ = false;
};
#endif

struct TestResult {
    int passed = 0;
    int failed = 0;

    void check(bool cond, const std::string& name) {
        if (cond) {
            printf("[PASS] %s\n", name.c_str());
            ++passed;
        } else {
            printf("[FAIL] %s\n", name.c_str());
            ++failed;
        }
    }
};

int main() {
    TestResult r;
    printf("=== HttpClient security policy Unit Tests ===\n\n");

    httplib::Server svr;

    // Bind port first so route handlers can reference it.
    const int port = svr.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        printf("[FAIL] failed to bind loopback test server\n");
        return 1;
    }

    svr.Get("/ok", [](const httplib::Request&, httplib::Response& res) {
        res.set_content("ok", "text/plain");
    });
    svr.Get("/redirect", [](const httplib::Request&, httplib::Response& res) {
        res.set_redirect("/ok");
    });
    // Redirects to itself forever; a bounded client stops at MAXREDIRS.
    svr.Get("/loop", [](const httplib::Request&, httplib::Response& res) {
        res.set_redirect("/loop");
    });
    svr.Get("/to-file", [](const httplib::Request&, httplib::Response& res) {
        res.set_redirect("file:///etc/passwd");
    });
    svr.Post("/post-ok", [](const httplib::Request&, httplib::Response& res) {
        res.set_content("post-ok", "text/plain");
    });
    svr.Post("/post-redirect", [](const httplib::Request&, httplib::Response& res) {
        res.set_redirect("/post-ok");
    });

    std::thread server_thread([&svr]() { svr.listen_after_bind(); });
    svr.wait_until_ready();

    const std::string base = "http://127.0.0.1:" + std::to_string(port);

    // Trusted loopback: plain http GET succeeds.
    try {
        auto resp = HttpClient::get(base + "/ok", {}, 5, HttpSecurityPolicy::TrustedLoopback);
        r.check(resp.status_code == 200 && resp.body == "ok",
                "loopback: http GET returns 200");
    } catch (const std::exception& e) {
        r.check(false, std::string("loopback: http GET returns 200 (threw: ") + e.what() + ")");
    }

    // Trusted loopback: redirects are not followed (302 returned verbatim).
    try {
        auto resp = HttpClient::get(base + "/redirect", {}, 5, HttpSecurityPolicy::TrustedLoopback);
        r.check(resp.status_code == 302 && resp.body != "ok",
                "loopback: redirect is not followed");
    } catch (const std::exception& e) {
        r.check(false, std::string("loopback: redirect is not followed (threw: ") + e.what() + ")");
    }

    // External policy: an http:// initial URL is rejected before any request.
    {
        bool rejected = false;
        try {
            HttpClient::get(base + "/ok", {}, 5, HttpSecurityPolicy::ExternalHttpsOnly);
        } catch (const std::exception&) {
            rejected = true;
        }
        r.check(rejected, "external: initial http:// is rejected");
    }

    // Insecure opt-in: plain http GET succeeds.
    try {
        auto resp = HttpClient::get(base + "/ok", {}, 5, HttpSecurityPolicy::AllowInsecureHttp);
        r.check(resp.status_code == 200 && resp.body == "ok",
                "insecure: http GET returns 200");
    } catch (const std::exception& e) {
        r.check(false, std::string("insecure: http GET returns 200 (threw: ") + e.what() + ")");
    }

    // Insecure opt-in: a single http->http redirect within the limit is followed.
    try {
        auto resp = HttpClient::get(base + "/redirect", {}, 5, HttpSecurityPolicy::AllowInsecureHttp);
        r.check(resp.status_code == 200 && resp.body == "ok",
                "insecure: redirect within limit is followed");
    } catch (const std::exception& e) {
        r.check(false, std::string("insecure: redirect within limit is followed (threw: ") + e.what() + ")");
    }

    // Insecure opt-in: a redirect chain past MAXREDIRS is rejected.
    {
        bool rejected = false;
        try {
            HttpClient::get(base + "/loop", {}, 5, HttpSecurityPolicy::AllowInsecureHttp);
        } catch (const std::exception&) {
            rejected = true;
        }
        r.check(rejected, "insecure: redirect chain past the limit is rejected");
    }

    // Insecure opt-in: a redirect to a non-http(s) scheme is rejected.
    {
        bool rejected = false;
        try {
            HttpClient::get(base + "/to-file", {}, 5, HttpSecurityPolicy::AllowInsecureHttp);
        } catch (const std::exception&) {
            rejected = true;
        }
        r.check(rejected, "insecure: redirect to file:// is rejected");
    }

    // Trusted loopback: JSON POST succeeds over plain HTTP.
    try {
        auto resp = HttpClient::post(
            base + "/post-ok",
            "{}",
            {},
            5,
            HttpSecurityPolicy::TrustedLoopback);
        r.check(resp.status_code == 200 && resp.body == "post-ok",
                "loopback: http POST returns 200");
    } catch (const std::exception& e) {
        r.check(false, std::string("loopback: http POST returns 200 (threw: ") +
                           e.what() + ")");
    }

    // The default policy is external HTTPS-only, so an initial plain HTTP URL
    // is rejected without requiring callers to opt into the secure behavior.
    {
        bool rejected = false;
        try {
            HttpClient::post(base + "/post-ok", "{}", {}, 5);
        } catch (const std::exception&) {
            rejected = true;
        }
        r.check(rejected, "default: initial http:// POST is rejected");
    }

    // Explicit insecure POST remains supported, but POST redirects remain
    // disabled exactly as they were before policy enforcement was added.
    try {
        auto resp = HttpClient::post(
            base + "/post-redirect",
            "{}",
            {},
            5,
            HttpSecurityPolicy::AllowInsecureHttp);
        r.check(resp.status_code == 302 && resp.body != "post-ok",
                "insecure: POST redirect is not followed");
    } catch (const std::exception& e) {
        r.check(false, std::string("insecure: POST redirect is not followed (threw: ") +
                           e.what() + ")");
    }

    // Trusted loopback: multipart POST succeeds over plain HTTP.
    const std::vector<MultipartField> fields = {
        {"file", "test", "test.txt", "text/plain"},
    };
    try {
        auto resp = HttpClient::post_multipart(
            base + "/post-ok",
            fields,
            5,
            HttpSecurityPolicy::TrustedLoopback);
        r.check(resp.status_code == 200 && resp.body == "post-ok",
                "loopback: multipart POST returns 200");
    } catch (const std::exception& e) {
        r.check(false, std::string("loopback: multipart POST returns 200 (threw: ") +
                           e.what() + ")");
    }

    // External policy: multipart POST rejects an initial plain HTTP URL.
    {
        bool rejected = false;
        try {
            HttpClient::post_multipart(
                base + "/post-ok",
                fields,
                5,
                HttpSecurityPolicy::ExternalHttpsOnly);
        } catch (const std::exception&) {
            rejected = true;
        }
        r.check(rejected, "external: initial http:// multipart POST is rejected");
    }

    // Trusted loopback: streaming POST succeeds over plain HTTP.
    try {
        std::string streamed_body;
        auto resp = HttpClient::post_stream(
            base + "/post-ok",
            "{}",
            [&streamed_body](const char* data, size_t length) {
                streamed_body.append(data, length);
                return true;
            },
            {},
            5,
            nullptr,
            HttpSecurityPolicy::TrustedLoopback);
        r.check(resp.status_code == 200 && streamed_body == "post-ok",
                "loopback: streaming POST returns 200");
    } catch (const std::exception& e) {
        r.check(false, std::string("loopback: streaming POST returns 200 (threw: ") +
                           e.what() + ")");
    }

    // External policy: streaming POST rejects an initial plain HTTP URL.
    {
        bool rejected = false;
        try {
            HttpClient::post_stream(
                base + "/post-ok",
                "{}",
                [](const char*, size_t) { return true; },
                {},
                5,
                nullptr,
                HttpSecurityPolicy::ExternalHttpsOnly);
        } catch (const std::exception&) {
            rejected = true;
        }
        r.check(rejected, "external: initial http:// streaming POST is rejected");
    }

    r.check(
        HttpClient::is_reachable(
            base + "/ok", 5, HttpSecurityPolicy::TrustedLoopback),
        "loopback: reachability probe succeeds");
    r.check(
        !HttpClient::is_reachable(
            base + "/ok", 5, HttpSecurityPolicy::ExternalHttpsOnly),
        "external: http:// reachability probe is rejected");

    // Note: An HTTPS→HTTP protocol-downgrade test (client connects to https://
    // and is redirected to http://) is not exercised here. Running a curl
    // request against a plain httplib::Server with an https:// URL fails at the
    // TLS handshake before curl can reach the redirect-protocol check, so the
    // test would pass on an unrelated failure rather than exercising the actual
    // CURLOPT_REDIR_PROTOCOLS_STR="https" logic. That scenario is validated by
    // the ExternalHttpsOnly policy configuration in apply_http_security_policy()
    // and by the AllowInsecureHttp file://-block, which uses the same libcurl
    // mechanism to restrict redirect targets.

#ifndef _WIN32
    {
        httplib::Server proxy;
        const int proxy_port = proxy.bind_to_any_port("127.0.0.1");
        if (proxy_port <= 0) {
            r.check(false, "proxy: failed to bind proxy test server");
        } else {
            std::atomic<int> proxy_requests{0};
            proxy.set_pre_routing_handler(
                [&proxy_requests](const httplib::Request&, httplib::Response& res) {
                    ++proxy_requests;
                    res.set_content("proxy", "text/plain");
                    return httplib::Server::HandlerResponse::Handled;
                });
            std::thread proxy_thread([&proxy]() { proxy.listen_after_bind(); });
            proxy.wait_until_ready();
            EnvVarGuard http_proxy_guard("http_proxy");
            EnvVarGuard https_proxy_guard("HTTP_PROXY");
            EnvVarGuard no_proxy_guard("no_proxy");
            EnvVarGuard no_proxy_upper_guard("NO_PROXY");
            const std::string proxy_url = "http://127.0.0.1:" + std::to_string(proxy_port);
            setenv("http_proxy", proxy_url.c_str(), 1);
            setenv("HTTP_PROXY", proxy_url.c_str(), 1);
            unsetenv("no_proxy");
            unsetenv("NO_PROXY");

            try {
                const bool reachable =
                    HttpClient::is_reachable(base + "/ok", 5, HttpSecurityPolicy::TrustedLoopback);
                r.check(reachable && proxy_requests == 0,
                        "loopback: readiness ignores environment proxy");
            } catch (const std::exception& e) {
                r.check(false, std::string("loopback: readiness ignores environment proxy (threw: ") +
                                           e.what() + ")");
            }
            try {
                auto resp = HttpClient::post(base + "/post-ok", "{}", {}, 5,
                                             HttpSecurityPolicy::TrustedLoopback);
                r.check(resp.status_code == 200 && resp.body == "post-ok" && proxy_requests == 0,
                        "loopback: non-streaming POST ignores environment proxy");
            } catch (const std::exception& e) {
                r.check(false, std::string("loopback: non-streaming POST ignores environment proxy (threw: ") +
                                           e.what() + ")");
            }
            try {
                std::string streamed_body;
                auto resp = HttpClient::post_stream(
                    base + "/post-ok", "{}",
                    [&streamed_body](const char* data, size_t length) {
                        streamed_body.append(data, length);
                        return true;
                    },
                    {}, 5, nullptr, HttpSecurityPolicy::TrustedLoopback);
                r.check(resp.status_code == 200 && streamed_body == "post-ok" &&
                            proxy_requests == 0,
                        "loopback: streaming POST ignores environment proxy");
            } catch (const std::exception& e) {
                r.check(false, std::string("loopback: streaming POST ignores environment proxy (threw: ") +
                                           e.what() + ")");
            }
            proxy.stop();
            proxy_thread.join();
        }
    }
#endif

    svr.stop();
    server_thread.join();

    printf("\n=== %d passed, %d failed ===\n", r.passed, r.failed);
    return r.failed == 0 ? 0 : 1;
}
