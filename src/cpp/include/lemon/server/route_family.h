#pragma once

#include <array>
#include <optional>
#include <string_view>

namespace lemon {
namespace nexus_access {

/// Route families of the lemond route catalog. The Nexus SDK enforces them at the mesh
/// ingress with the `svc:<family>` permissions of the calling peer; see
/// docs/dev/nexus-integration.md, "Route policy". `kFamilies` holds every value in the
/// order the administrator preset lists them.
enum class RouteFamily { Inference, Mcp, ModelsManage, Backends, Jobs, Internal, System, Management };
inline constexpr std::array<RouteFamily, 8> kFamilies = {RouteFamily::Inference, RouteFamily::Mcp,
    RouteFamily::ModelsManage, RouteFamily::Backends, RouteFamily::Jobs, RouteFamily::Internal, RouteFamily::System,
    RouteFamily::Management};

/// The family's name in the route catalog, the `svc:<family>` permission and the logs.
constexpr std::string_view name(RouteFamily family) {
    switch (family) {
    case RouteFamily::Inference: return "inference";
    case RouteFamily::Mcp: return "mcp";
    case RouteFamily::ModelsManage: return "models_manage";
    case RouteFamily::Backends: return "backends";
    case RouteFamily::Jobs: return "jobs";
    case RouteFamily::Internal: return "internal";
    case RouteFamily::System: return "system";
    case RouteFamily::Management: return "management";
    }
    return {};
}

/// The family whose name is exactly `text`, or nothing for any other text.
constexpr std::optional<RouteFamily> parse_family(std::string_view text) {
    for (const auto family : kFamilies) {
        if (name(family) == text) return family;
    }
    return std::nullopt;
}

}  // namespace nexus_access

using nexus_access::RouteFamily;

}  // namespace lemon
