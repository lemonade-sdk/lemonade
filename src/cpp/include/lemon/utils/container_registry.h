#pragma once

#include <lemon/utils/http_client.h>

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace lemon {
namespace utils {

// The host reads a registry client needs, defaulting to the real network so
// tests can fake every response. Mirrors the ContainerHost pattern.
struct RegistryHttp {
    // A GET with request headers; the response carries its headers, whose
    // names are lowercased. Throws on transport failure.
    std::function<HttpResponse(const std::string& url,
                               const std::map<std::string, std::string>& headers)> get;

    static RegistryHttp real();
};

// A container image's published versions. A container backend runs by digest,
// so when a person chooses a tag, that tag is resolved to the digest it points
// at before anything is pulled.
class ContainerRegistry {
public:
    explicit ContainerRegistry(RegistryHttp http = RegistryHttp::real());

    // A registry repository named by an image reference, whose host segment
    // gives the registry to talk to; "docker.io" names the Docker Hub registry
    // host. nullopt for a reference without both a host and a repository path.
    struct Image {
        std::string host;
        std::string path;
    };
    static std::optional<Image> parse_image(const std::string& reference);

    // The tags published for `image`, deduplicated and newest-first as
    // newest_tag orders them. Throws when the repository cannot be read.
    std::vector<std::string> list_tags(const Image& image) const;

    // The digest ("sha256:<hex>") `tag` currently points at, as the registry
    // answers for the manifests a pull of that tag would fetch. Throws when
    // the tag is missing or the answer is unusable.
    std::string digest(const Image& image, const std::string& tag) const;

    // The tag a "latest" request means: the one with the newest digit runs
    // ("0.45.0" beats "0.44.1"), since registries publish version tags and an
    // unparseable tag never beats a version tag. "latest" wins only when no
    // version tag was published; "" for no tags.
    static std::string newest_tag(const std::vector<std::string>& tags);

private:
    // A GET that answers Docker Registry's Bearer challenge by fetching an
    // access token and retrying once.
    HttpResponse get_authorized(const std::string& url,
                                const std::map<std::string, std::string>& headers) const;

    RegistryHttp http_;
};

}  // namespace utils
}  // namespace lemon
