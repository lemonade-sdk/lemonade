#include "lemon/utils/container_registry.h"

#include "lemon/utils/url_utils.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <limits>
#include <set>
#include <stdexcept>

namespace lemon {
namespace utils {
namespace {

using nlohmann::json;

constexpr int kRequestTimeoutSeconds = 30;
constexpr size_t kMaxBodyBytes = 1 << 20;
constexpr int kMaxTagPages = 100;

// The manifest document types a tag can name. A pull of a multi-architecture
// tag fetches the index, so the index digest is what a tag resolves to.
const char* const kManifestAccept =
    "application/vnd.oci.image.index.v1+json,"
    "application/vnd.oci.image.manifest.v1+json,"
    "application/vnd.docker.distribution.manifest.list.v2+json,"
    "application/vnd.docker.distribution.manifest.v2+json";

std::string to_lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool is_sha256_digest(const std::string& value) {
    const std::string prefix = "sha256:";
    if (value.size() != prefix.size() + 64 ||
        value.compare(0, prefix.size(), prefix) != 0) {
        return false;
    }
    return std::all_of(value.begin() + prefix.size(), value.end(), [](unsigned char c) {
        return std::isdigit(c) || (c >= 'a' && c <= 'f');
    });
}

// One parameter of a Bearer challenge's `key="value"` list; values are quoted
// and may contain commas. Returns nullopt when `key` is absent.
std::optional<std::string> challenge_param(const std::string& challenge,
                                           const std::string& key) {
    size_t pos = 0;
    while (pos < challenge.size()) {
        const size_t equals = challenge.find('=', pos);
        if (equals == std::string::npos) {
            return std::nullopt;
        }
        std::string name = challenge.substr(pos, equals - pos);
        name.erase(0, name.find_first_not_of(" \t"));
        name.erase(name.find_last_not_of(" \t") + 1);
        if (equals + 1 < challenge.size() && challenge[equals + 1] == '"') {
            const size_t end = challenge.find('"', equals + 2);
            if (end == std::string::npos) {
                return std::nullopt;
            }
            if (to_lower(name) == key) {
                return challenge.substr(equals + 2, end - equals - 2);
            }
            pos = end + 1;
            const size_t comma = challenge.find(',', pos);
            pos = comma == std::string::npos ? challenge.size() : comma + 1;
        } else {
            if (to_lower(name) == key) {
                size_t end = challenge.find(',', equals);
                end = end == std::string::npos ? challenge.size() : end;
                std::string value = challenge.substr(equals + 1, end - equals - 1);
                value.erase(0, value.find_first_not_of(" \t"));
                value.erase(value.find_last_not_of(" \t") + 1);
                return value;
            }
            const size_t comma = challenge.find(',', equals);
            pos = comma == std::string::npos ? challenge.size() : comma + 1;
        }
    }
    return std::nullopt;
}

// The URL a Bearer challenge's realm fetches a token from, carrying the
// challenge's service and scope unless the realm already names them.
std::string token_url(const std::string& realm, const std::string& service,
                      const std::string& scope) {
    std::string url = realm;
    auto append = [&url](const std::string& name, const std::string& value) {
        if (value.empty() || url.find(name + "=") != std::string::npos) return;
        url += url.find('?') == std::string::npos ? '?' : '&';
        url += name + "=" + url_encode(value);
    };
    append("service", service);
    append("scope", scope);
    return url;
}

// The next-page URL of a registry Link header, empty when there is none.
std::string link_next(const std::string& link) {
    size_t pos = 0;
    while (pos < link.size()) {
        const size_t open = link.find('<', pos);
        if (open == std::string::npos) {
            break;
        }
        const size_t close = link.find('>', open);
        if (close == std::string::npos) {
            break;
        }
        const size_t entry_end = link.find('<', close);
        const std::string params = link.substr(close + 1,
            (entry_end == std::string::npos ? link.size() : entry_end) - close - 1);
        if (params.find("rel=\"next\"") != std::string::npos ||
            params.find("rel=next") != std::string::npos) {
            return link.substr(open + 1, close - open - 1);
        }
        pos = entry_end == std::string::npos ? link.size() : entry_end;
    }
    return "";
}

// Digit runs as a version ranking, so "0.45.0" beats "0.44.1" and
// "master-1117-5519d71" ranks by the digits it holds. Hex-only tags have no
// digit runs and rank below every tag that does. Tags may run to 128
// characters, so a digit run saturates rather than overflowing.
std::vector<long long> digit_runs(const std::string& tag) {
    std::vector<long long> out;
    long long cur = 0;
    bool in_num = false;
    for (char c : tag) {
        if (std::isdigit(static_cast<unsigned char>(c))) {
            if (!in_num) {
                cur = c - '0';
                in_num = true;
            } else if (cur <= (std::numeric_limits<long long>::max() - 9) / 10) {
                cur = cur * 10 + (c - '0');
            }
        } else if (in_num) {
            out.push_back(cur);
            cur = 0;
            in_num = false;
        }
    }
    if (in_num) out.push_back(cur);
    return out;
}

bool tag_newer(const std::string& a, const std::string& b) {
    const std::vector<long long> da = digit_runs(a);
    const std::vector<long long> db = digit_runs(b);
    if (da.empty() != db.empty()) return !da.empty();
    if (da.empty()) return a > b;
    const size_t n = std::max(da.size(), db.size());
    for (size_t i = 0; i < n; ++i) {
        const long long va = i < da.size() ? da[i] : 0;
        const long long vb = i < db.size() ? db[i] : 0;
        if (va != vb) return va > vb;
    }
    return a > b;
}

}  // namespace

RegistryHttp RegistryHttp::real() {
    RegistryHttp http;
    http.get = [](const std::string& url,
                  const std::map<std::string, std::string>& headers) {
        return HttpClient::get(url, headers, kRequestTimeoutSeconds,
                               HttpSecurityPolicy::ExternalHttpsOnly, kMaxBodyBytes);
    };
    return http;
}

ContainerRegistry::ContainerRegistry(RegistryHttp http) : http_(std::move(http)) {}

std::optional<ContainerRegistry::Image> ContainerRegistry::parse_image(
    const std::string& reference) {
    if (reference.find('@') != std::string::npos) {
        return std::nullopt;  // Already pinned by digest; the tag is unknown.
    }
    const size_t slash = reference.find('/');
    if (slash == std::string::npos || slash + 1 >= reference.size()) {
        return std::nullopt;
    }
    std::string host = reference.substr(0, slash);
    // A registry host holds a dot or a colon (or is localhost); a bare first
    // segment would be a Docker Hub shorthand this code never produces.
    if (host.find('.') == std::string::npos && host.find(':') == std::string::npos &&
        host != "localhost") {
        return std::nullopt;
    }
    if (host == "docker.io") {
        host = "registry-1.docker.io";
    }
    return Image{host, reference.substr(slash + 1)};
}

std::vector<std::string> ContainerRegistry::list_tags(const Image& image) const {
    const std::string base = "https://" + image.host + "/v2/" + image.path + "/tags/list";
    std::vector<std::string> tags;
    std::set<std::string> seen;
    std::string url = base;
    for (int page = 0; page < kMaxTagPages && !url.empty(); ++page) {
        const HttpResponse resp = get_authorized(url, {{"Accept", "application/json"}});
        if (resp.status_code < 200 || resp.status_code >= 300) {
            throw std::runtime_error("registry answered HTTP " +
                                     std::to_string(resp.status_code) + " for the tags of " +
                                     image.path);
        }
        const json body = json::parse(resp.body, nullptr, /*allow_exceptions=*/false);
        if (!body.is_object() || !body.contains("tags") || !body["tags"].is_array()) {
            throw std::runtime_error("registry returned no tag list for " + image.path);
        }
        for (const auto& tag : body["tags"]) {
            if (tag.is_string() && seen.insert(tag.get<std::string>()).second) {
                tags.push_back(tag.get<std::string>());
            }
        }
        url = link_next(resp.headers.count("link") ? resp.headers.at("link") : "");
        if (!url.empty() && url.front() == '/') {
            url = "https://" + image.host + url;
        }
        // A trailing Link header on the last page is a registry quirk some
        // hosts have; the seen set stops a cycle from spinning.
        if (!url.empty() && url.rfind(base, 0) != 0) {
            url.clear();
        }
    }
    std::sort(tags.begin(), tags.end(), tag_newer);
    return tags;
}

std::string ContainerRegistry::digest(const Image& image, const std::string& tag) const {
    const HttpResponse resp = get_authorized(
        "https://" + image.host + "/v2/" + image.path + "/manifests/" + tag,
        {{"Accept", kManifestAccept}});
    if (resp.status_code < 200 || resp.status_code >= 300) {
        throw std::runtime_error("registry answered HTTP " + std::to_string(resp.status_code) +
                                 " for " + image.path + ":" + tag);
    }
    const auto found = resp.headers.find("docker-content-digest");
    if (found == resp.headers.end() || !is_sha256_digest(found->second)) {
        throw std::runtime_error("registry gave no usable digest for " + image.path + ":" + tag);
    }
    return found->second;
}

std::string ContainerRegistry::newest_tag(const std::vector<std::string>& tags) {
    std::string best;
    for (const auto& tag : tags) {
        if (best.empty() || tag_newer(tag, best)) best = tag;
    }
    if (!best.empty() && digit_runs(best).empty() &&
        std::find(tags.begin(), tags.end(), "latest") != tags.end()) {
        return "latest";
    }
    return best;
}

HttpResponse ContainerRegistry::get_authorized(
    const std::string& url, const std::map<std::string, std::string>& headers) const {
    std::map<std::string, std::string> request_headers = headers;
    request_headers["User-Agent"] = "lemonade";
    HttpResponse resp = http_.get(url, request_headers);
    if (resp.status_code != 401) {
        return resp;
    }
    const auto challenge = resp.headers.find("www-authenticate");
    if (challenge == resp.headers.end()) {
        return resp;
    }
    const std::string scheme = "bearer ";
    std::string value = challenge->second;
    if (to_lower(value.substr(0, scheme.size())) != scheme) {
        return resp;
    }
    value.erase(0, scheme.size());
    const std::string realm = challenge_param(value, "realm").value_or("");
    if (realm.empty()) {
        return resp;
    }
    const std::string service = challenge_param(value, "service").value_or("");
    const std::string scope = challenge_param(value, "scope").value_or("");
    const HttpResponse token_resp = http_.get(token_url(realm, service, scope),
                                              {{"Accept", "application/json"},
                                               {"User-Agent", "lemonade"}});
    if (token_resp.status_code < 200 || token_resp.status_code >= 300) {
        throw std::runtime_error("the registry token service answered HTTP " +
                                 std::to_string(token_resp.status_code));
    }
    const json token = json::parse(token_resp.body, nullptr, /*allow_exceptions=*/false);
    std::string bearer;
    if (token.is_object()) {
        if (token.contains("token") && token["token"].is_string()) {
            bearer = token["token"].get<std::string>();
        } else if (token.contains("access_token") && token["access_token"].is_string()) {
            bearer = token["access_token"].get<std::string>();
        }
    }
    if (bearer.empty()) {
        throw std::runtime_error("the registry token service returned no token");
    }
    request_headers["Authorization"] = "Bearer " + bearer;
    return http_.get(url, request_headers);
}

}  // namespace utils
}  // namespace lemon
