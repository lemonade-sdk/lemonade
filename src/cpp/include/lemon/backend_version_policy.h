#pragma once

#include <string>

// Pure decision logic for resolving a user's "latest" *_bin config pin into a
// concrete release tag. Kept free of I/O (no network, no filesystem, no global
// config) so the policy can be unit-tested in isolation; callers gather the
// inputs (live GitHub lookup result + installed version.txt) and apply the
// result. See resolve_user_version() in backend_manager.cpp.
namespace lemon {

inline bool can_reuse_pinned_backend(const std::string& configured_version,
                                     const std::string& pinned_version,
                                     const std::string& installed_version) {
    return !pinned_version.empty() && installed_version == pinned_version &&
        (configured_version.empty() || configured_version == "builtin" ||
         configured_version == pinned_version);
}

struct LatestPinResolution {
    // Concrete release tag to use. Empty only when resolution failed, in which
    // case `error` explains why.
    std::string version;
    // Human-readable reason the pin could not be resolved; empty on success.
    std::string error;
    // True when `version` came from the installed binary rather than a live
    // GitHub lookup (so the caller can log a "falling back" warning).
    bool used_installed_fallback = false;
};

// Resolve a "latest" pin.
//
//   offline           — true when the caller is in offline mode and so did not
//                        attempt the live lookup; when true the GitHub result
//                        is ignored. Every other reason the live tag is absent
//                        (HTTP 504, network error, no_fetch_executables, etc.)
//                        is conveyed by an empty `fetched_latest`, not this flag.
//   fetched_latest     — tag returned by the live GitHub lookup; empty when the
//                        lookup failed (e.g. HTTP 504, network error) or was
//                        skipped.
//   installed_version  — contents of the installed version.txt for this
//                        (recipe, backend); empty when nothing is installed.
//
// Policy: prefer a freshly-fetched tag; otherwise fall back to the binary
// already installed so a transient GitHub failure (or offline mode) does not
// block loading a model that is otherwise ready. Only when neither is available
// does resolution fail.
inline LatestPinResolution resolve_latest_pin(const std::string& recipe,
                                              const std::string& backend,
                                              bool offline,
                                              const std::string& fetched_latest,
                                              const std::string& installed_version) {
    if (!offline && !fetched_latest.empty()) {
        return {fetched_latest, "", false};
    }
    if (!installed_version.empty()) {
        return {installed_version, "", true};
    }
    const std::string why = offline
        ? "offline mode and no installed version found"
        : "GitHub lookup failed and no installed version found";
    return {"", "Cannot resolve 'latest' for " + recipe + ":" + backend + ": " + why, false};
}

struct ContainerPinResolution {
    // The "<tag>@<digest>" pin in effect. Empty only when resolution failed, in
    // which case `error` explains why.
    std::string pin;
    // Human-readable reason a custom pin could not be resolved; empty on success.
    std::string error;
    // True when `pin` came from the installed image rather than a live registry
    // lookup (so the caller can log a "falling back" warning).
    bool used_installed_fallback = false;
};

// The tag half of a "<tag>@<digest>" pin, for comparing an installed pin to the
// tag a person asked for when the digests differ.
inline std::string container_pin_tag(const std::string& pin) {
    const auto at = pin.find('@');
    return at == std::string::npos ? pin : pin.substr(0, at);
}

// Decide the container pin in effect, given inputs the caller gathered. Kept
// free of I/O so the policy is testable in isolation; the caller reads the
// flag, the user's *_bin value, backend_versions.json, version.txt, and the
// registry, then applies the result. See BackendUtils::get_effective_container_pin().
//
//   custom_allowed    — the custom_backend_versions flag; when false the built-in
//                        pin is used whatever `selection` says.
//   selection         — the user's *_bin value: "", "builtin", "latest", a
//                        published image tag, or a path (invalid for containers).
//   is_path           — `selection` names a local filesystem path.
//   builtin_pin       — the "<tag>@<digest>" pin in backend_versions.json.
//   installed_pin     — the container version.txt, "" when nothing is installed.
//   resolved_pin      — the "<tag>@<digest>" the registry gives for the requested
//                        tag, empty when the registry could not be consulted.
//   resolution_error  — why `resolved_pin` is empty (offline, network, missing tag).
//
// Policy: with custom versions off, or a selection of ""/"builtin", use the
// built-in pin. Otherwise prefer the freshly-resolved digest; fall back to the
// installed image when it names the same tag so an unreachable registry (or
// offline mode) does not block a running backend. Only when neither is
// available does resolution fail.
inline ContainerPinResolution resolve_container_pin(
    const std::string& recipe, const std::string& backend, bool custom_allowed,
    const std::string& selection, bool is_path, const std::string& builtin_pin,
    const std::string& installed_pin, const std::string& resolved_pin,
    const std::string& resolution_error) {
    if (!custom_allowed || selection.empty() || selection == "builtin") {
        return {builtin_pin, "", false};
    }
    const std::string what = recipe + ":" + backend;
    if (is_path) {
        return {"", what + " is a container backend: its *_bin names a published "
                  "image tag, not a path", false};
    }
    if (!resolved_pin.empty()) {
        return {resolved_pin, "", false};
    }
    // The registry could not be consulted. An installed image naming the same
    // tag already proved its digest, so keep running on it; "latest" is satisfied
    // by whatever version is installed.
    if (!installed_pin.empty() &&
        (selection == "latest" || container_pin_tag(installed_pin) == selection)) {
        return {installed_pin, "", true};
    }
    return {"", "cannot resolve " + what + " version '" + selection + "': " + resolution_error,
            false};
}

} // namespace lemon
