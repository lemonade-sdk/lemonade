// Asserts the container registry client's tag listing, digest resolution and
// Bearer challenge handling against a fake HTTP host.

#include "lemon/utils/container_registry.h"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <map>
#include <string>
#include <vector>

using lemon::utils::ContainerRegistry;
using lemon::utils::HttpResponse;
using lemon::utils::RegistryHttp;

namespace {

int failures = 0;

void check(const std::string& what, bool ok) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++failures;
}

struct FakeHttp {
    // Scripted answers: the first unconsumed response for a URL wins.
    mutable std::map<std::string, std::vector<HttpResponse>> pages;
    mutable std::vector<std::pair<std::string, std::map<std::string, std::string>>> requests;

    void answer(const std::string& url, HttpResponse resp) {
        pages[url].push_back(std::move(resp));
    }

    RegistryHttp registry() const {
        RegistryHttp http;
        http.get = [this](const std::string& url,
                          const std::map<std::string, std::string>& headers) {
            requests.emplace_back(url, headers);
            const auto it = pages.find(url);
            if (it == pages.end() || it->second.empty()) {
                HttpResponse missing;
                missing.status_code = 404;
                return missing;
            }
            HttpResponse resp = it->second.front();
            if (it->second.size() > 1) it->second.erase(it->second.begin());
            return resp;
        };
        return http;
    }

    std::string last_url() const {
        return requests.empty() ? "" : requests.back().first;
    }
};

HttpResponse ok(const std::string& body,
                const std::map<std::string, std::string>& headers = {}) {
    HttpResponse resp;
    resp.status_code = 200;
    resp.body = body;
    resp.headers = headers;
    return resp;
}

const ContainerRegistry::Image kGufo{"ghcr.io", "gufo-org/toolboxes/gufo-runtime"};
const std::string kGufoTags = "https://ghcr.io/v2/gufo-org/toolboxes/gufo-runtime/tags/list";
const std::string kDigest = "sha256:" + std::string(64, 'a');

void test_parse_image() {
    const auto ghcr = ContainerRegistry::parse_image("ghcr.io/gufo-org/toolboxes/gufo-runtime");
    check("ghcr reference parses", ghcr.has_value() && ghcr->host == "ghcr.io" &&
          ghcr->path == "gufo-org/toolboxes/gufo-runtime");

    const auto hub = ContainerRegistry::parse_image("docker.io/kyuz0/amd-strix-halo-toolboxes");
    check("docker.io maps to the registry host",
          hub.has_value() && hub->host == "registry-1.docker.io" &&
          hub->path == "kyuz0/amd-strix-halo-toolboxes");

    check("a hostless reference does not parse",
          !ContainerRegistry::parse_image("busybox").has_value());
    check("a digest-pinned reference does not parse",
          !ContainerRegistry::parse_image("ghcr.io/a/b@sha256:deadbeef").has_value());

    const auto local = ContainerRegistry::parse_image("localhost:5000/team/engine");
    check("a registry with a port parses", local.has_value() &&
          local->host == "localhost:5000" && local->path == "team/engine");
}

void test_list_tags_sorted() {
    FakeHttp fake;
    fake.answer(kGufoTags, ok(R"({"name":"gufo-org/toolboxes/gufo-runtime",
                                   "tags":["0.44.0","0.45.0","0.9.0"]})"));
    const ContainerRegistry registry(fake.registry());
    const auto tags = registry.list_tags(kGufo);
    check("tags come back newest first",
          tags == std::vector<std::string>({"0.45.0", "0.44.0", "0.9.0"}));
}

void test_bearer_challenge() {
    FakeHttp fake;
    HttpResponse challenge;
    challenge.status_code = 401;
    challenge.headers["www-authenticate"] =
        "Bearer realm=\"https://ghcr.io/token\",service=\"ghcr.io\","
        "scope=\"repository:gufo-org/toolboxes/gufo-runtime:pull\"";
    fake.answer(kGufoTags, challenge);
    fake.answer(kGufoTags, ok(R"({"tags":["0.44.0"]})"));
    fake.answer("https://ghcr.io/token?service=ghcr.io&scope="
                "repository%3Agufo-org%2Ftoolboxes%2Fgufo-runtime%3Apull",
                ok(R"({"token":"abc123"})"));

    const ContainerRegistry registry(fake.registry());
    const auto tags = registry.list_tags(kGufo);
    check("the challenge is answered with a token and a retry",
          tags == std::vector<std::string>({"0.44.0"}));
    const bool sent_auth = fake.requests.size() == 3 &&
                           fake.requests[2].second.count("Authorization") &&
                           fake.requests[2].second.at("Authorization") == "Bearer abc123";
    check("the retry carries the bearer token", sent_auth);
}

void test_access_token_field() {
    FakeHttp fake;
    HttpResponse challenge;
    challenge.status_code = 401;
    challenge.headers["www-authenticate"] = "Bearer realm=\"https://auth.example/token\"";
    fake.answer(kGufoTags, challenge);
    fake.answer(kGufoTags, ok(R"({"tags":["1.0.0"]})"));
    fake.answer("https://auth.example/token", ok(R"({"access_token":"xyz"})"));
    const ContainerRegistry registry(fake.registry());
    check("access_token answers the challenge",
          registry.list_tags(kGufo) == std::vector<std::string>({"1.0.0"}));
}

void test_pagination() {
    FakeHttp fake;
    fake.answer(kGufoTags,
                ok(R"({"tags":["0.44.0"]})",
                   {{"link", "<" + kGufoTags + "?last=0.44.0>; rel=\"next\""}}));
    fake.answer(kGufoTags + "?last=0.44.0", ok(R"({"tags":["0.45.0","0.44.0"]})"));
    const ContainerRegistry registry(fake.registry());
    const auto tags = registry.list_tags(kGufo);
    check("pages are followed and tags deduplicated",
          tags == std::vector<std::string>({"0.45.0", "0.44.0"}));
}

void test_relative_pagination() {
    FakeHttp fake;
    fake.answer(kGufoTags, ok(R"({"tags":["0.1.0"]})",
                              {{"link", "</v2/gufo-org/toolboxes/gufo-runtime/tags/list"
                                       "?last=0.1.0>; rel=\"next\""}}));
    fake.answer(kGufoTags + "?last=0.1.0", ok(R"({"tags":["0.2.0"]})"));
    const ContainerRegistry registry(fake.registry());
    const auto tags = registry.list_tags(kGufo);
    check("a relative next link is fetched from the same registry host",
          tags == std::vector<std::string>({"0.2.0", "0.1.0"}));
}

void test_list_tag_errors() {
    {
        FakeHttp fake;  // Unknown URL answers 404.
        const ContainerRegistry registry(fake.registry());
        bool threw = false;
        try {
            registry.list_tags(kGufo);
        } catch (const std::runtime_error& e) {
            threw = std::string(e.what()).find("HTTP 404") != std::string::npos;
        }
        check("a 404 on tags throws", threw);
    }
    {
        FakeHttp fake;
        fake.answer(kGufoTags, ok("not json"));
        const ContainerRegistry registry(fake.registry());
        bool threw = false;
        try {
            registry.list_tags(kGufo);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        check("an unparseable tag body throws", threw);
    }
}

void test_digest() {
    const std::string url = "https://ghcr.io/v2/gufo-org/toolboxes/gufo-runtime/manifests/0.44.0";
    {
        FakeHttp fake;
        fake.answer(url, ok("{\"schemaVersion\":2}", {{"docker-content-digest", kDigest}}));
        const ContainerRegistry registry(fake.registry());
        check("the manifest digest is returned", registry.digest(kGufo, "0.44.0") == kDigest);
    }
    {
        FakeHttp fake;
        fake.answer(url, ok("{}"));
        const ContainerRegistry registry(fake.registry());
        bool threw = false;
        try {
            registry.digest(kGufo, "0.44.0");
        } catch (const std::runtime_error&) {
            threw = true;
        }
        check("a missing digest header throws", threw);
    }
    {
        FakeHttp fake;
        fake.answer(url, ok("{}", {{"docker-content-digest", "sha512:abc"}}));
        const ContainerRegistry registry(fake.registry());
        bool threw = false;
        try {
            registry.digest(kGufo, "0.44.0");
        } catch (const std::runtime_error&) {
            threw = true;
        }
        check("a non-sha256 digest throws", threw);
    }
    {
        FakeHttp fake;
        HttpResponse missing;
        missing.status_code = 404;
        fake.answer(url, missing);
        const ContainerRegistry registry(fake.registry());
        bool threw = false;
        try {
            registry.digest(kGufo, "nope");
        } catch (const std::runtime_error&) {
            threw = true;
        }
        check("a missing tag throws", threw);
    }
}

void test_newest_tag() {
    check("version tags outrank latest",
          ContainerRegistry::newest_tag({"latest", "0.44.0", "0.45.0", "0.9.0"}) == "0.45.0");
    check("digit runs compare by number",
          ContainerRegistry::newest_tag({"v1.9.0", "v1.10.0"}) == "v1.10.0");
    check("latest stands when nothing else has digits",
          ContainerRegistry::newest_tag({"latest", "nightly"}) == "latest");
    check("no tags has no newest", ContainerRegistry::newest_tag({}).empty());
}

}  // namespace

int main() {
    test_parse_image();
    test_list_tags_sorted();
    test_bearer_challenge();
    test_access_token_field();
    test_pagination();
    test_relative_pagination();
    test_list_tag_errors();
    test_digest();
    test_newest_tag();

    if (failures == 0) {
        std::printf("\nAll container registry checks passed.\n");
        return 0;
    }
    std::printf("\n%d container registry check(s) failed.\n", failures);
    return 1;
}
