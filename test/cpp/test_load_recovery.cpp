// Standalone contract test for the rules that follow a failed model load.
// Compile manually with:
//   g++ -std=c++17 -I src/cpp/include -I <json include dir> test/cpp/test_load_recovery.cpp -o test_load_recovery

#include "lemon/error_types.h"
#include "lemon/load_recovery.h"

#include <cstdio>
#include <string>

using lemon::BackendStartException;
using lemon::ResidentModel;
using lemon::is_permanent_start_failure;
using lemon::load_recovery_victims;
using lemon::rethrow_start_failure;
using lemon::spawn_failure_exit_code;

static int failures = 0;

static void check(const char* name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++failures;
}

int main() {
    using Positions = std::vector<std::size_t>;
    const ResidentModel idle{false, false}, pinned{true, false}, busy{false, true};

    check("idle, unpinned models may be unloaded", load_recovery_victims({idle, idle}) == Positions({0, 1}));
    check("a pinned model stays", load_recovery_victims({pinned, idle}) == Positions({1}));
    check("a model that answers a request stays", load_recovery_victims({busy, idle}) == Positions({1}));
    check("only pinned and busy models leaves nothing to unload",
          load_recovery_victims({pinned, busy, ResidentModel{true, true}}).empty());
    check("no resident models leaves nothing to unload", load_recovery_victims({}).empty());

    check("the message has the exit code",
          BackendStartException::describe("x-server", 127) == "x-server failed to start (exit code 127)");
    check("a negative crash code is shown",
          BackendStartException::describe("x-server", -1073741515) == "x-server failed to start (exit code -1073741515)");
    check("an unknown exit code is left out",
          BackendStartException::describe("x-server", BackendStartException::kUnknownExit) == "x-server failed to start");
    try {
        rethrow_start_failure(BackendStartException("x-server failed to start", 127), "with details");
    } catch (const BackendStartException& e) {
        check("an explained failure keeps its exit code", e.exit_code() == 127 && std::string(e.what()) == "with details");
    } catch (const std::exception&) {
        check("an explained failure keeps its exit code", false);
    }

#ifdef _WIN32
    const unsigned long missing = 2, not_a_program = 193, no_memory = 8;  // GetLastError() values
#else
    const unsigned long missing = ENOENT, not_a_program = ENOEXEC, no_memory = ENOMEM;
    check("a busy program file may pass", !is_permanent_start_failure(spawn_failure_exit_code(ETXTBSY)));
    check("too many open files may pass", !is_permanent_start_failure(spawn_failure_exit_code(EMFILE)));
#endif
    check("a missing program is permanent", is_permanent_start_failure(spawn_failure_exit_code(missing)));
    check("a file that is not a program is permanent", is_permanent_start_failure(spawn_failure_exit_code(not_a_program)));
    check("no memory to start it may pass", !is_permanent_start_failure(spawn_failure_exit_code(no_memory)));

#ifdef _WIN32
    check("illegal instruction is permanent", is_permanent_start_failure(static_cast<int>(0xC000001Du)));
    check("missing DLL is permanent", is_permanent_start_failure(static_cast<int>(0xC0000135u)));
    check("access violation may be memory", !is_permanent_start_failure(static_cast<int>(0xC0000005u)));
#else
    check("illegal instruction is permanent", is_permanent_start_failure(132));
    check("abort may be memory", !is_permanent_start_failure(134));
    check("segmentation fault may be memory", !is_permanent_start_failure(139));
    check("killed may be memory", !is_permanent_start_failure(137));
#endif
    check("missing program or library is permanent", is_permanent_start_failure(127));
    check("program that cannot be executed is permanent", is_permanent_start_failure(126));
    check("ordinary failure may be memory", !is_permanent_start_failure(1));
    check("unknown exit code may be memory", !is_permanent_start_failure(-1));

    if (failures == 0) {
        std::printf("\nAll load_recovery tests passed\n");
        return 0;
    }
    std::printf("\n%d load_recovery test(s) FAILED\n", failures);
    return 1;
}
