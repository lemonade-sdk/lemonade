// Build with: cmake --build --preset default --target test_mesh_device
// Run with: ctest --test-dir build -R '^MeshDeviceTest$' --output-on-failure

#include "lemon_cli/mesh_device.h"

#include <lemon/nexus_wire.h>

#include <nlohmann/json.hpp>

#include <cstdio>
#include <string>

using lemon_cli::HostForm;
using lemon_cli::HostResolution;
using lemon_cli::MeshLookup;
using nlohmann::json;

namespace {

namespace field = lemon::nexus_access::field;

constexpr const char* kGroupDomain = ".g1.lo.example.io";
constexpr const char* kSelfId = "self0001";
constexpr const char* kLaptop = "Laptop";
constexpr const char* kLaptopUrl = "https://laptop.g1.lo.example.io:13306";
constexpr const char* kGamingPcId = "gpu00001";
constexpr const char* kGamingPc = "Gaming PC";
constexpr const char* kGamingPcHost = "gaming-pc.g1.lo.example.io";
constexpr const char* kGamingPcUrl = "https://gaming-pc.g1.lo.example.io:13306";
constexpr const char* kGamingPcPlainUrl = "http://gaming-pc.g1.lo.example.io:13306";
constexpr const char* kTwinId = "gpu00002";
constexpr const char* kTwinUrl = "https://gaming-pc-2.g1.lo.example.io:13306";
constexpr const char* kDecoyId = "mini0002";
constexpr const char* kDecoyUrl = "https://gpu00001.g1.lo.example.io:13306";
constexpr const char* kMacMiniId = "mini0001";
constexpr const char* kMacMini = "Mac mini";
constexpr const char* kPhoneId = "phone001";
constexpr const char* kPhone = "Phone";
constexpr const char* kLoopbackMeshPortUrl = "http://127.0.0.1:13306";
const lemon_cli::ServerTarget kLocal{"127.0.0.1", lemon::nexus_access::kMeshServicePort, false};

int failures = 0;

void check(const std::string& what, bool ok) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++failures;
}

json member(const char* node_id, const char* device_name, bool online, bool inference) {
    return {{field::node_id, node_id}, {field::device_name, device_name}, {field::is_online, online},
            {field::is_inference, inference}};
}

json mesh_url(const char* node_id, const char* device_name, const char* url, bool self) {
    return {{field::node_id, node_id}, {field::device_name, device_name}, {field::url, url}, {field::self, self}};
}

json status_with_port(bool running) {
    return json{
        {field::enabled, true},
        {field::node_id, kSelfId},
        {field::members, json::array({
            member(kSelfId, kLaptop, true, true),
            member(kGamingPcId, kGamingPc, true, true),
            member(kMacMiniId, kMacMini, false, true),
            member(kPhoneId, kPhone, true, false),
        })},
        {field::mesh_port, {
            {field::running, running},
            {field::port, lemon::nexus_access::kMeshPort},
            {field::local_domain, kGroupDomain},
            {field::urls, json::array({
                mesh_url(kSelfId, kLaptop, kLaptopUrl, true),
                mesh_url(kGamingPcId, kGamingPc, kGamingPcUrl, false),
            })},
        }},
    };
}

json& mesh_urls(json& status) { return status[field::mesh_port][field::urls]; }

void test_device_lookup() {
    const auto status = status_with_port(true);
    lemon_cli::MeshDevice device;
    std::string error;

    const auto listed = lemon_cli::mesh_devices(status);
    check("the mesh port lists this device and every reachable Lemonade server", listed.size() == 2);
    check("the mesh port URLs are kept as lemond gives them",
          listed.size() == 2 && listed[1].url == kGamingPcUrl && !listed[1].self && listed[0].self);

    check("a device is found by its name, whatever the case",
          lemon_cli::resolve_mesh_device(status, "gaming pc", device, error) == MeshLookup::Found && device.node_id == kGamingPcId);
    check("a device is found by its node id",
          lemon_cli::resolve_mesh_device(status, "GPU00001", device, error) == MeshLookup::Found && device.device_name == kGamingPc);
    check("a device is found by the host label of its mesh port URL",
          lemon_cli::resolve_mesh_device(status, "gaming-pc", device, error) == MeshLookup::Found &&
              device.url == kGamingPcUrl);
    check("this server is found and marked as itself",
          lemon_cli::resolve_mesh_device(status, kLaptop, device, error) == MeshLookup::Found && device.self);

    auto twins = status_with_port(true);
    mesh_urls(twins).push_back(mesh_url(kTwinId, kGamingPc, kTwinUrl, false));
    error.clear();
    check("two devices with one name are refused and both node ids are listed",
          lemon_cli::resolve_mesh_device(twins, "gaming pc", device, error) == MeshLookup::Ambiguous &&
              error.find("More than one device is named gaming pc") == 0 &&
              error.find("Gaming PC (gpu00001)") != std::string::npos && error.find("Gaming PC (gpu00002)") != std::string::npos &&
              error.find("node id") != std::string::npos);
    check("a node id picks one of the devices that share a name",
          lemon_cli::resolve_mesh_device(twins, kTwinId, device, error) == MeshLookup::Found && device.url == kTwinUrl);
    check("a unique name still resolves next to the shared one",
          lemon_cli::resolve_mesh_device(twins, kLaptop, device, error) == MeshLookup::Found && device.node_id == kSelfId);

    auto decoy = status_with_port(true);
    mesh_urls(decoy).push_back(mesh_url(kDecoyId, kGamingPcId, kDecoyUrl, false));
    check("an exact node id beats a device named like it",
          lemon_cli::resolve_mesh_device(decoy, kGamingPcId, device, error) == MeshLookup::Found && device.node_id == kGamingPcId &&
              device.device_name == kGamingPc);

    error.clear();
    check("an offline member is named as such, with the devices that are available",
          lemon_cli::resolve_mesh_device(status, kMacMini, device, error) == MeshLookup::NotReachable &&
              error.find(kMacMini) != std::string::npos && error.find("offline") != std::string::npos &&
              error.find("Gaming PC (gpu00001)") != std::string::npos && error.find(kLaptop) == std::string::npos);
    error.clear();
    check("a member that is not a Lemonade server is refused the same way",
          lemon_cli::resolve_mesh_device(status, kPhoneId, device, error) == MeshLookup::NotReachable &&
              error.find(kPhone) != std::string::npos);
    error.clear();
    check("an unknown name lists the devices that are available",
          lemon_cli::resolve_mesh_device(status, "Toaster", device, error) == MeshLookup::Unknown &&
              error.find("No device in your group is named Toaster") == 0 &&
              error.find("Gaming PC (gpu00001)") != std::string::npos);

    error.clear();
    check("a mesh port that is not running reaches no device",
          lemon_cli::resolve_mesh_device(status_with_port(false), kGamingPc, device, error) == MeshLookup::PortNotRunning &&
              error.find("mesh port is not running") != std::string::npos);
    error.clear();
    check("a mesh that is off says so",
          lemon_cli::resolve_mesh_device(json{{field::enabled, false}}, kGamingPc, device, error) == MeshLookup::MeshOff &&
              error.find("mesh is off") != std::string::npos);
    check("a status without a mesh port lists no device", lemon_cli::mesh_devices(json{{field::enabled, true}}).empty());

    auto alone = status_with_port(true);
    mesh_urls(alone) = json::array({mesh_urls(alone)[0]});
    error.clear();
    check("with no other device online the message says so",
          lemon_cli::resolve_mesh_device(alone, kGamingPc, device, error) == MeshLookup::NotReachable &&
              error.find("No other device is online") != std::string::npos);

    auto nameless = status_with_port(true);
    nameless[field::mesh_port][field::local_domain] = "";
    nameless[field::mesh_port][field::tls] = {{field::state, "unsupported_certificate"},
                                              {field::error, "The certificate is not a group wildcard"}};
    mesh_urls(nameless) = json::array({mesh_url(kSelfId, "", kLoopbackMeshPortUrl, true)});
    error.clear();
    check("a mesh port without a group domain says it cannot name devices and why",
          lemon_cli::resolve_mesh_device(nameless, kGamingPc, device, error) == MeshLookup::NoGroupDomain &&
              error.find("no group domain") != std::string::npos &&
              error.find("not a group wildcard") != std::string::npos &&
              error.find("selection") != std::string::npos);
}

void test_host_form() {
    check("an IPv4 literal is a plain host", lemon_cli::host_form("192.168.1.20") == HostForm::Address);
    check("an IPv6 literal is a plain host", lemon_cli::host_form("[::1]") == HostForm::Address);
    check("a dotted name is a plain host", lemon_cli::host_form("gaming-pc.example.com") == HostForm::Address);
    check("a host with a port is a plain host", lemon_cli::host_form("gaming-pc:13305") == HostForm::Address);
    check("a URL is a plain host", lemon_cli::host_form("https://gaming-pc") == HostForm::Address);
    check("localhost is a plain host", lemon_cli::host_form("LocalHost") == HostForm::Address);
    check("an empty host is a plain host", lemon_cli::host_form("") == HostForm::Address);
    check("a bare label may be a device", lemon_cli::host_form("gaming-pc") == HostForm::Name);
    check("a name with a space may be a device", lemon_cli::host_form(kGamingPc) == HostForm::Name);
    check("a node id may be a device", lemon_cli::host_form(kGamingPcId) == HostForm::Name);
}

void test_host_target() {
    const auto status = status_with_port(true);
    lemon_cli::ServerTarget target;
    std::string message;

    check("a device name resolves to its mesh port host, port and scheme",
          lemon_cli::resolve_host_target(status, kGamingPc, kLocal, target, message) == HostResolution::Resolved &&
              target.host == kGamingPcHost && target.port == lemon::nexus_access::kMeshPort && target.is_ssl &&
              message.find(kGamingPc) != std::string::npos && message.find(kGamingPcUrl) != std::string::npos);
    check("a node id resolves the same way",
          lemon_cli::resolve_host_target(status, kGamingPcId, kLocal, target, message) == HostResolution::Resolved &&
              target.host == kGamingPcHost && target.port == lemon::nexus_access::kMeshPort && target.is_ssl);

    auto plain_port = status_with_port(true);
    mesh_urls(plain_port)[1][field::url] = kGamingPcPlainUrl;
    check("an http mesh port URL resolves to http",
          lemon_cli::resolve_host_target(plain_port, "gaming-pc", kLocal, target, message) == HostResolution::Resolved &&
              target.host == kGamingPcHost && target.port == lemon::nexus_access::kMeshPort && !target.is_ssl);

    check("this device's own name resolves to the local server",
          lemon_cli::resolve_host_target(status, kLaptop, kLocal, target, message) == HostResolution::Resolved &&
              target.host == kLocal.host && target.port == kLocal.port && !target.is_ssl && message.find(kLaptop) != std::string::npos);

    check("an unknown name stays a plain host",
          lemon_cli::resolve_host_target(status, "build-box", kLocal, target, message) == HostResolution::PlainHost);
    check("an unreadable local server leaves the host alone",
          lemon_cli::resolve_host_target(json(nullptr), "gaming-pc", kLocal, target, message) == HostResolution::PlainHost);
    check("a mesh that is off leaves the host alone",
          lemon_cli::resolve_host_target(json{{field::enabled, false}}, "gaming-pc", kLocal, target, message) == HostResolution::PlainHost);
    check("a mesh port that is not running leaves the host alone",
          lemon_cli::resolve_host_target(status_with_port(false), "gaming-pc", kLocal, target, message) == HostResolution::PlainHost);

    auto twins = status_with_port(true);
    mesh_urls(twins).push_back(mesh_url(kTwinId, kGamingPc, kTwinUrl, false));
    message.clear();
    check("an ambiguous name fails with the listing",
          lemon_cli::resolve_host_target(twins, kGamingPc, kLocal, target, message) == HostResolution::Failed &&
              message.find("More than one device is named Gaming PC") == 0 && message.find(kTwinId) != std::string::npos);
    message.clear();
    check("an offline member fails instead of becoming a hostname",
          lemon_cli::resolve_host_target(status, kMacMini, kLocal, target, message) == HostResolution::Failed &&
              message.find("offline") != std::string::npos);

    auto shadowed = status_with_port(true);
    mesh_urls(shadowed).push_back(mesh_url(kTwinId, kMacMiniId, kTwinUrl, false));
    message.clear();
    check("an offline member's exact node id is not shadowed by another reachable device's name",
          lemon_cli::resolve_host_target(shadowed, kMacMiniId, kLocal, target, message) == HostResolution::Failed &&
              message.find("offline") != std::string::npos);
}

void test_nexus_hosts_report() {
    const auto report = lemon_cli::nexus_hosts_report(status_with_port(true), "");
    check("the report starts with the Nexus hosts header", report.find("Nexus hosts:\n") == 0);
    check("this device is listed as such with its URL",
          report.find("  - Laptop (self0001): this device, online, https://laptop.g1.lo.example.io:13306\n") != std::string::npos);
    check("a reachable server is listed online with its URL",
          report.find("  - Gaming PC (gpu00001): online, https://gaming-pc.g1.lo.example.io:13306\n") != std::string::npos);
    check("an offline server is listed offline without a URL",
          report.find("  - Mac mini (mini0001): offline\n") != std::string::npos);
    check("a client is not a Nexus host", report.find(kPhone) == std::string::npos);
    check("the report shows how to target a device",
          report.find("lemonade --host \"Gaming PC\" <command>") != std::string::npos);

    auto no_access = status_with_port(true);
    mesh_urls(no_access) = json::array({mesh_urls(no_access)[0]});
    const auto restricted = lemon_cli::nexus_hosts_report(no_access, "");
    check("an online server this device may not connect to says so",
          restricted.find("  - Gaming PC (gpu00001): online, not reachable from this device\n") != std::string::npos);
    check("no example is given when no other device is reachable", restricted.find("--host") == std::string::npos);

    const auto off = lemon_cli::nexus_hosts_report(json{{field::enabled, false}}, "");
    check("a mesh that is off says so and how to enable it",
          off.find("Nexus hosts:\n") == 0 && off.find("The mesh is off on this device") != std::string::npos &&
              off.find("Settings > Accounts") != std::string::npos);

    auto stopped = status_with_port(false);
    stopped[field::mesh_port][field::error] = "Another program already uses the mesh port";
    const auto not_running = lemon_cli::nexus_hosts_report(stopped, "");
    check("a stopped mesh port says so with the reason",
          not_running.find("mesh port is not running (Another program already uses the mesh port)") != std::string::npos);

    const auto unreachable = lemon_cli::nexus_hosts_report(json(nullptr), "Connection refused");
    check("an unreachable local server says so with the error",
          unreachable.find("Nexus hosts:\n") == 0 && unreachable.find("could not be read (Connection refused)") != std::string::npos);
}

}  // namespace

int main() {
    test_device_lookup();
    test_host_form();
    test_host_target();
    test_nexus_hosts_report();

    std::printf("\n%d mesh device check(s) failed.\n", failures);
    return failures == 0 ? 0 : 1;
}
