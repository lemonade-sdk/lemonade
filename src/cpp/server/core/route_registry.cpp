#include "lemon/server/route_registry.h"

#include <algorithm>
#include <map>
#include <regex>
#include <stdexcept>

namespace lemon {

using json = nlohmann::json;

namespace {

const char* const kQuadPrefixes[] = {"/api/v0/", "/api/v1/", "/v0/", "/v1/"};

}  // namespace

std::vector<std::string> prefixed_paths(Prefixes prefixes, const std::string& path) {
    switch (prefixes) {
        case Prefixes::Quad: {
            std::vector<std::string> urls;
            for (const char* prefix : kQuadPrefixes) {
                urls.push_back(prefix + path);
            }
            return urls;
        }
        case Prefixes::Internal:
            return {"/internal/" + path};
        case Prefixes::Root:
            return {path};
    }
    return {};
}

namespace {

std::vector<std::string> path_parameters(const std::string& path) {
    std::vector<std::string> names;
    for (size_t open = path.find('{'); open != std::string::npos; open = path.find('{', open + 1)) {
        names.push_back(path.substr(open + 1, path.find('}', open) - open - 1));
    }
    return names;
}

// httplib matches a route by regex, so each {name} in a path becomes a capture group.
// A Path arg's schema picks the group: its "pattern", digits for an integer, or one
// path segment otherwise.
std::string to_pattern(const RouteSpec& spec, const std::string& path) {
    std::string pattern;
    size_t pos = 0;
    while (true) {
        const size_t open = path.find('{', pos);
        if (open == std::string::npos) {
            pattern += path.substr(pos);
            return pattern;
        }
        const size_t close = path.find('}', open);
        if (close == std::string::npos) {
            throw std::logic_error(spec.id + ": unterminated parameter in path " + path);
        }
        pattern += path.substr(pos, open - pos);
        const std::string name = path.substr(open + 1, close - open - 1);
        const RouteArg* arg = nullptr;
        for (const auto& candidate : spec.args) {
            if (candidate.in == ArgIn::Path && candidate.name == name) {
                arg = &candidate;
            }
        }
        if (!arg) {
            throw std::logic_error(spec.id + ": path parameter {" + name +
                                   "} has no ArgIn::Path argument");
        }
        if (arg->schema.contains("pattern")) {
            const std::string group = arg->schema["pattern"].get<std::string>();
            if (group.find('(') != std::string::npos) {
                // RouteRequest numbers path parameters by their capture group.
                throw std::logic_error(spec.id + ": path parameter {" + name +
                                       "} has a pattern with its own group");
            }
            pattern += "(" + group + ")";
        } else if (arg->schema.value("type", std::string()) == "integer") {
            pattern += "(\\d+)";
        } else {
            pattern += "([^/]+)";
        }
        pos = close + 1;
    }
}

void method_not_allowed(const httplib::Request&, httplib::Response& res) {
    res.status = 405;
    res.set_content("{\"error\": \"Method Not Allowed. Use POST for this endpoint\"}",
                    "application/json");
}

} // namespace

bool valid_route_family(const std::string& name) {
    if (name.empty() || name.size() > 63) return false;
    const auto lower_or_digit = [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); };
    if (!lower_or_digit(name.front())) return false;
    for (const char c : name) {
        if (!lower_or_digit(c) && c != '_' && c != '.' && c != '-') return false;
    }
    return true;
}

void RouteRegistry::add(std::unique_ptr<ApiRoute> route, RouteFamily family) {
    auto entry = std::make_shared<Entry>();
    entry->spec = route->spec();
    entry->spec.family = family;
    const RouteSpec& spec = entry->spec;

    if (spec.id.empty() || spec.methods.empty() || spec.paths.empty()) {
        throw std::logic_error("Route '" + spec.id + "' needs an id, a method and a path");
    }
    for (const auto& existing : entries_) {
        if (existing->spec.id == spec.id) {
            throw std::logic_error("Route id '" + spec.id + "' is registered twice");
        }
    }
    if (dynamic_cast<ModelRoute*>(route.get()) && spec.request_format == RequestFormat::Raw) {
        // ModelRoute reads the model from the parsed body.
        throw std::logic_error("ModelRoute '" + spec.id + "' cannot use RequestFormat::Raw");
    }

    for (const auto& path : spec.paths) {
        if (path_parameters(path) != path_parameters(spec.paths.front())) {
            // RouteRequest numbers path parameters by their order in the first path.
            throw std::logic_error(spec.id + ": path " + path +
                                   " has different parameters from " + spec.paths.front());
        }
        const std::string pattern = to_pattern(spec, path);
        for (const auto& url : prefixed_paths(spec.prefixes, pattern)) {
            entry->patterns.push_back(url);
        }
        if (spec.quiet_log) {
            for (const auto& url : prefixed_paths(spec.prefixes, path)) {
                quiet_paths_.insert(url);
            }
        }
    }

    entry->route = std::move(route);
    entries_.push_back(std::move(entry));
}

void RouteRegistry::apply(httplib::Server& server) const {
    apply(server, /*include_internal=*/true);
}

void RouteRegistry::apply_without_internal(httplib::Server& server) const {
    apply(server, /*include_internal=*/false);
}

void RouteRegistry::apply(httplib::Server& server, bool include_internal) const {
    // A Quad path whose only method is POST also answers GET with 405, so a client that
    // forgot the method learns why instead of getting a 404.
    std::map<std::string, std::set<std::string>> methods_by_pattern;
    for (const auto& entry : entries_) {
        if (entry->spec.prefixes != Prefixes::Quad) continue;
        for (const auto& pattern : entry->patterns) {
            for (const auto& method : entry->spec.methods) {
                methods_by_pattern[pattern].insert(method);
            }
        }
    }

    for (const auto& entry : entries_) {
        if (!include_internal && entry->spec.prefixes == Prefixes::Internal) continue;
        std::shared_ptr<Entry> shared = entry;
        auto handler = [shared](const httplib::Request& req, httplib::Response& res) {
            shared->route->serve(shared->spec, req, res);
        };
        for (const auto& pattern : entry->patterns) {
            for (const auto& method : entry->spec.methods) {
                if (method == "GET") server.Get(pattern, handler);
                else if (method == "POST") server.Post(pattern, handler);
                else if (method == "DELETE") server.Delete(pattern, handler);
                else if (method == "PUT") server.Put(pattern, handler);
                else throw std::logic_error("Unsupported method " + method);
            }
            if (entry->spec.prefixes == Prefixes::Quad &&
                methods_by_pattern[pattern] == std::set<std::string>{"POST"}) {
                server.Get(pattern, method_not_allowed);
            }
        }
    }
}

nlohmann::ordered_json RouteRegistry::list() const {
    auto routes = nlohmann::ordered_json::array();
    for (const auto& entry : entries_) {
        routes.push_back(route_spec_to_json(entry->spec));
    }
    return routes;
}

bool RouteRegistry::is_quiet(const std::string& path) const {
    return quiet_paths_.count(path) > 0;
}

std::string RouteRegistry::unrouted_pattern(const std::string& method) const {
    std::string routed;
    for (const auto& entry : entries_) {
        const auto& methods = entry->spec.methods;
        if (std::find(methods.begin(), methods.end(), method) == methods.end()) continue;
        for (const auto& pattern : entry->patterns) {
            routed += (routed.empty() ? "(?:" : "|(?:") + pattern + ")";
        }
    }
    // [\s\S] rather than . so a path with a percent-encoded line break still matches.
    if (routed.empty()) return "[\\s\\S]*";
    return "(?!(?:" + routed + ")$)[\\s\\S]*";
}

bool RouteRegistry::dispatch(const httplib::Request& req, httplib::Response& res) const {
    for (const auto& entry : entries_) {
        bool method_matches = false;
        for (const auto& method : entry->spec.methods) {
            method_matches = method_matches || method == req.method;
        }
        if (!method_matches) continue;
        for (const auto& pattern : entry->patterns) {
            httplib::Request matched = req;
            if (std::regex_match(matched.path, matched.matches, std::regex(pattern))) {
                entry->route->serve(entry->spec, matched, res);
                return true;
            }
        }
    }
    return false;
}

std::optional<RouteFamily> RouteRegistry::family_for(const std::string& method, const std::string& path) const {
    for (const auto& entry : entries_) {
        bool method_matches = false;
        for (const auto& m : entry->spec.methods) {
            if (m == method) {
                method_matches = true;
                break;
            }
        }
        if (!method_matches) continue;
        for (const auto& pattern : entry->patterns) {
            if (std::regex_match(path, std::regex(pattern))) {
                return entry->spec.family;
            }
        }
    }
    return std::nullopt;
}

} // namespace lemon
