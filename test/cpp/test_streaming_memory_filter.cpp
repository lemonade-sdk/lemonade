// Coverage for the pure memory-fit helper used to size-filter models that
// declare min_resident_gb. Such a model is filtered on its
// resident working set against the device's largest memory pool, not the full
// model size against system RAM — because the model is read from disk on demand
// and can legitimately exceed memory.

#include "lemon/models/store_builder.h"

#include <cstdio>

using lemon::models::streaming_model_exceeds_pool;

static int g_failures = 0;

static void check(const std::string& name, bool ok) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", name.c_str());
    if (!ok) ++g_failures;
}

int main() {
    // fit decision against the device pool.
    check("working set within pool -> keep",
          streaming_model_exceeds_pool(16.0, 64.0) == false);
    check("working set equal to pool -> keep",
          streaming_model_exceeds_pool(64.0, 64.0) == false);
    check("working set above pool -> filter",
          streaming_model_exceeds_pool(96.0, 64.0) == true);

    // unknown pool (<=0) is missing data, not a reason to hide.
    check("unknown pool never filters",
          streaming_model_exceeds_pool(81.0, 0.0) == false);

    if (g_failures == 0) {
        std::printf("All streaming memory filter tests passed.\n");
    } else {
        std::printf("%d streaming memory filter test(s) failed.\n", g_failures);
    }
    return g_failures == 0 ? 0 : 1;
}
