// Requests R11 in docs/dev/adapter-plane.md.
#include "adapter_spec.h"
#include "check.h"

using namespace lemon::backends::adapter::specs;

static bool is(const DeviceValues& v, const std::string& d, const std::string& u) { return v.device == d && v.gpu_uuids == u; }

static int body() {
    // no card list: the old rule, unchecked
    CHECK(is(device_values("", "", {}), "0", "0"));
    CHECK(is(device_values("", "2", {}), "2", "2"));
    CHECK(is(device_values("1", "2", {}), "1", "1"));
    CHECK(is(device_values("GPU-x", "", {}), "GPU-x", "GPU-x"));
    // a card list: choose_device decides
    const std::vector<Gpu> inv = {{0, "GPU-aaaa0000"}, {1, "GPU-bbbb1111"}, {3, ""}};
    CHECK(is(device_values("1", "", inv), "1", "GPU-bbbb1111"));
    CHECK(is(device_values("gpu-bbbb1111", "", inv), "1", "GPU-bbbb1111"));
    CHECK(is(device_values("", "", inv), "0", "GPU-aaaa0000"));
    CHECK(is(device_values("", "3", inv), "3", "3"));     // a card without a uuid
    // an explicit "auto" means no request
    CHECK(is(device_values("auto", "1", inv), "1", "GPU-bbbb1111"));
    CHECK(is(device_values("auto", "", inv), "0", "GPU-aaaa0000"));
    CHECK(is(device_values("auto", "2", {}), "2", "2"));
    THROWS(device_values("2", "", inv), "2");
    THROWS(device_values("GPU-nope", "", inv), "GPU-nope");
    return report("device_values");
}

int main() {
    try {
        return body();
    } catch (const std::exception& e) {
        std::cerr << "device_values: uncaught exception (a check above did not run): " << e.what() << "\n";
        report("device_values");
        return 2;
    }
}
