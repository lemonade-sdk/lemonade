// Unit tests for lemon::resolve_container_pin() — the pure policy that decides
// the "<tag>@<digest>" a container backend runs on, from the custom_backend_versions
// flag, the user's *_bin value, backend_versions.json, version.txt and the
// registry's answer. Callers gather those inputs; this covers the decision.
//
// Uses an explicit pass/fail counter, not assert(), which a Release build with
// -DNDEBUG would compile to a no-op.

#include <lemon/backend_version_policy.h>

#include <cstdio>
#include <string>

using lemon::ContainerPinResolution;
using lemon::resolve_container_pin;

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++failures;
}

const char* const kRecipe = "gufo";
const char* const kBackend = "rocm";
const char* const kBuiltin = "0.44.0@sha256:";
const char* const kInstalled = "0.44.0@sha256:aaa";
const char* const kResolved = "0.45.0@sha256:bbb";

ContainerPinResolution decide(const std::string& selection, bool custom_allowed,
                              bool is_path, const std::string& installed,
                              const std::string& resolved,
                              const std::string& error) {
    return resolve_container_pin(kRecipe, kBackend, custom_allowed, selection, is_path, kBuiltin,
                                 installed, resolved, error);
}

void test_default_and_flag_off() {
    for (const std::string selection : {std::string(), std::string("builtin"),
                                        std::string("latest"), std::string("0.45.0")}) {
        const auto r = decide(selection, /*custom_allowed=*/false, false, kInstalled, kResolved,
                              "");
        check(r.pin == kBuiltin && r.error.empty() && !r.used_installed_fallback,
              "flag off uses the built-in pin: '" + selection + "'");
    }
    for (const std::string selection : {std::string(), std::string("builtin")}) {
        const auto r = decide(selection, /*custom_allowed=*/true, false, kInstalled, "", "");
        check(r.pin == kBuiltin && r.error.empty(),
              "empty/builtin selection keeps the built-in pin: '" + selection + "'");
    }
}

void test_path_selection() {
    const auto r = decide("/home/me/gufo", true, /*is_path=*/true, kInstalled, "", "");
    check(r.pin.empty() && r.error.find("container backend") != std::string::npos &&
              r.error.find("not a path") != std::string::npos,
          "a path selection is refused with a clear message");
}

void test_live_resolution() {
    const auto r = decide("0.45.0", true, false, kInstalled, kResolved, "");
    check(r.pin == kResolved && r.error.empty() && !r.used_installed_fallback,
          "a resolved tag wins over what is installed");
}

void test_installed_fallback() {
    {
        const auto r = decide("latest", true, false, kInstalled, "", "offline mode");
        check(r.pin == kInstalled && r.used_installed_fallback && r.error.empty(),
              "latest with an unreachable registry falls back to installed");
    }
    {
        const auto r = decide("0.44.0", true, false, kInstalled, "", "network down");
        check(r.pin == kInstalled && r.used_installed_fallback && r.error.empty(),
              "an explicit tag matching the installed tag falls back to it");
    }
    {
        const auto r = decide("0.46.0", true, false, kInstalled, "", "network down");
        check(r.pin.empty() && !r.used_installed_fallback,
              "a tag newer than installed cannot fall back to a different tag");
        check(r.error.find("0.46.0") != std::string::npos &&
                  r.error.find("network down") != std::string::npos &&
                  r.error.find("gufo:rocm") != std::string::npos,
              "the failure names the tag, the reason and the backend");
    }
    {
        const auto r = decide("0.45.0", true, false, "", "", "network down");
        check(r.pin.empty() && r.error.find("cannot resolve") != std::string::npos,
              "nothing installed and no registry is a hard failure");
    }
}

void test_pin_tag() {
    check(lemon::container_pin_tag("0.44.0@sha256:abc") == "0.44.0", "tag is split before the @");
    check(lemon::container_pin_tag("0.44.0") == "0.44.0", "a bare tag has no digest to split");
}

}  // namespace

int main() {
    test_default_and_flag_off();
    test_path_selection();
    test_live_resolution();
    test_installed_fallback();
    test_pin_tag();

    if (failures == 0) {
        std::printf("\nAll container version policy checks passed.\n");
        return 0;
    }
    std::printf("\n%d container version policy check(s) failed.\n", failures);
    return 1;
}
