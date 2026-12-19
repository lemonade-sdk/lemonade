// Standalone contract test for the rules that follow a failed model load.
// Compile manually with:
//   g++ -std=c++17 -I src/cpp/include test/cpp/test_load_recovery.cpp -o test_load_recovery

#include "lemon/load_recovery.h"

#include <cstdio>

using lemon::ResidentModel;
using lemon::is_permanent_start_failure;
using lemon::load_recovery_victims;

static int failures = 0;

static void check(const char* name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++failures;
}

int main() {
    using Names = std::vector<std::string>;

    check("idle, unpinned models may be unloaded",
          load_recovery_victims({{"a", false, false}, {"b", false, false}}) == Names({"a", "b"}));
    check("a pinned model stays",
          load_recovery_victims({{"pinned", true, false}, {"b", false, false}}) == Names({"b"}));
    check("a model that answers a request stays",
          load_recovery_victims({{"a", false, true}, {"b", false, false}}) == Names({"b"}));
    check("only pinned and busy models leaves nothing to unload",
          load_recovery_victims({{"a", true, false}, {"b", false, true}, {"c", true, true}}).empty());
    check("no resident models leaves nothing to unload", load_recovery_victims({}).empty());

#ifdef _WIN32
    check("illegal instruction is permanent", is_permanent_start_failure(static_cast<int>(0xC000001Du)));
    check("missing DLL is permanent", is_permanent_start_failure(static_cast<int>(0xC0000135u)));
    check("access violation may be memory", !is_permanent_start_failure(static_cast<int>(0xC0000005u)));
#else
    check("illegal instruction is permanent", is_permanent_start_failure(132));
    check("missing program or library is permanent", is_permanent_start_failure(127));
    check("program that cannot be executed is permanent", is_permanent_start_failure(126));
    check("abort may be memory", !is_permanent_start_failure(134));
    check("segmentation fault may be memory", !is_permanent_start_failure(139));
    check("killed may be memory", !is_permanent_start_failure(137));
#endif
    check("ordinary failure may be memory", !is_permanent_start_failure(1));
    check("unknown exit code may be memory", !is_permanent_start_failure(-1));

    if (failures == 0) {
        std::printf("\nAll load_recovery tests passed\n");
        return 0;
    }
    std::printf("\n%d load_recovery test(s) FAILED\n", failures);
    return 1;
}
