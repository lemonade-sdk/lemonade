// Requests R11 in docs/dev/adapter-plane.md.
#include "adapter_spec.h"
#include "check.h"

using namespace lemon::backends::adapter::specs;

static bool is(const DeviceChoice& d, int index, const std::string& uuid) { return d.index == index && d.uuid == uuid; }

static int body() {
    const std::vector<Gpu> inv = {{0, "GPU-aaaa0000-0001"}, {1, "GPU-bbbb1111-0002"}, {2, "GPU-cccc2222"}};

    CHECK(is(choose_device("1", "", inv), 1, "GPU-bbbb1111-0002"));
    CHECK(is(choose_device("", "2", inv), 2, "GPU-cccc2222"));   // spec default
    CHECK(is(choose_device("", "", inv), 0, "GPU-aaaa0000-0001"));           // else 0
    CHECK(is(choose_device("0", "2", inv), 0, "GPU-aaaa0000-0001"));         // requested wins
    CHECK(is(choose_device("GPU-bbbb1111-0002", "0", inv), 1, "GPU-bbbb1111-0002"));
    CHECK(is(choose_device("gpu-BBBB1111-0002", "", inv), 1, "GPU-bbbb1111-0002"));  // case-insensitive, inventory spelling out
    CHECK(is(choose_device("  1 ", "", inv), 1, "GPU-bbbb1111-0002"));
    CHECK(is(choose_device("GPU-cccc2222", "", inv), 2, "GPU-cccc2222"));

    THROWS(choose_device("3", "", inv), "3");
    THROWS(choose_device("GPU-ffffffff", "", inv), "GPU-ffffffff");
    THROWS(choose_device("-1", "", inv), "-1");
    THROWS(choose_device("1.5", "", inv), "1.5");
    THROWS(choose_device("GPU-bbbb1111", "", inv), "GPU-bbbb1111");  // a prefix is not a match
    THROWS(choose_device("0", "", {}), "0");                          // no cards

    // an index names Gpu::index, not a position: sparse and unordered inventories
    const std::vector<Gpu> sparse = {{1, "GPU-one"}, {3, "GPU-three"}};
    CHECK(is(choose_device("3", "", sparse), 3, "GPU-three"));
    CHECK(is(choose_device("1", "", sparse), 1, "GPU-one"));
    THROWS(choose_device("2", "", sparse), "2");
    THROWS(choose_device("", "", sparse), "0");                       // the default 0 is not there
    const std::vector<Gpu> unordered = {{2, "GPU-x"}, {0, "GPU-y"}};
    CHECK(is(choose_device("0", "", unordered), 0, "GPU-y"));
    CHECK(is(choose_device("2", "", unordered), 2, "GPU-x"));
    // a number too large for int is a SpecError, not std::out_of_range
    THROWS(choose_device("99999999999999999999", "", inv), "99999999999999999999");
    return report("choose_device");
}

int main() {
    try {
        return body();
    } catch (const std::exception& e) {
        std::cerr << "choose_device: uncaught exception (a check above did not run): " << e.what() << "\n";
        report("choose_device");
        return 2;
    }
}
