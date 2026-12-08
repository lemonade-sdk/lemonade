// Tests for removing old TheRock runtimes, exercised through BackendUtils::cleanup_old_therock_versions().

// Each runtime is several GB, so cleanup has to reclaim every unpinned version in both install
// trees, and it must never touch the pinned runtime or a version another Lemonade process still
// holds its runtime lock on.

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include <lemon/backends/backend_utils.h>
#include <lemon/utils/json_utils.h>
#include <lemon/utils/path_utils.h>

namespace fs = std::filesystem;
using lemon::backends::BackendUtils;

namespace {

int g_failures = 0;

void expect(bool cond, const std::string& what) {
    if (cond) {
        std::cout << "[ok] " << what << std::endl;
    } else {
        std::cerr << "[FAIL] " << what << std::endl;
        ++g_failures;
    }
}

bool make_runtime(const fs::path& dir) {
    std::error_code ec;
    fs::create_directories(dir / "bin", ec);
    if (ec) {
        return false;
    }
    std::ofstream(dir / "bin" / "amdhip64.dll") << "x";
    std::ofstream(dir / "version.txt") << dir.filename().string();
    return fs::exists(dir / "version.txt");
}

// Stands in for another running lemond: the same shared lock it takes on its pinned version.
class OtherServerLock {
public:
    explicit OtherServerLock(const fs::path& file) {
#ifdef _WIN32
        handle_ = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        OVERLAPPED ov = {};
        held_ = handle_ != INVALID_HANDLE_VALUE && LockFileEx(handle_, LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov);
#else
        fd_ = open(file.c_str(), O_RDONLY | O_CREAT | O_CLOEXEC, 0644);
        held_ = fd_ >= 0 && flock(fd_, LOCK_SH | LOCK_NB) == 0;
#endif
    }
    ~OtherServerLock() {
#ifdef _WIN32
        if (handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
#else
        if (fd_ >= 0) {
            close(fd_);
        }
#endif
    }
    OtherServerLock(const OtherServerLock&) = delete;
    OtherServerLock& operator=(const OtherServerLock&) = delete;
    bool held() const { return held_; }

private:
#ifdef _WIN32
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
    int fd_ = -1;
#endif
    bool held_ = false;
};

}  // namespace

int main() {
    std::error_code ec;
    const fs::path base = fs::temp_directory_path(ec) / "lemon_therock_cleanup";
    fs::remove_all(base, ec);
    const fs::path cache = base / "cache";
    fs::create_directories(cache, ec);

    // Must come before any BackendUtils call: the runtime pin is taken once per process.
    lemon::utils::set_cache_dir(cache.string());

    const auto config = lemon::utils::JsonUtils::load_from_file(
        lemon::utils::get_resource_path("resources/backend_versions.json"));
    if (!config.contains("therock") || !config["therock"].contains("version")) {
        std::cerr << "[SKIP] backend_versions.json has no therock.version" << std::endl;
        return 0;
    }
    const std::string pin = config["therock"]["version"].get<std::string>();

    const fs::path bin = lemon::utils::path_from_utf8(lemon::utils::get_downloaded_bin_dir());
    const fs::path tarball = bin / "therock";
    const fs::path wheels = bin / "therock-wheels";

    const fs::path pinned_tarball = tarball / ("gfx1151-" + pin);
    const fs::path pinned_wheels = wheels / ("gfx1201-" + pin);
    const fs::path old_tarball = tarball / "gfx1151-0.0.1";
    const fs::path old_other_arch = tarball / "gfx1036-0.0.1";
    const fs::path old_wheels = wheels / "gfx1151-0.0.2";
    const fs::path leftover = tarball / "gfx1151-0.0.3.deleting";
    const fs::path held_by_other = tarball / "gfx1151-0.0.4";
    const fs::path no_dash = tarball / "custom";

    for (const auto& dir : {pinned_tarball, pinned_wheels, old_tarball, old_other_arch, old_wheels,
                            leftover, held_by_other, no_dash}) {
        if (!make_runtime(dir)) {
            std::cerr << "[SKIP] could not build fixture " << dir << std::endl;
            return 0;
        }
    }

    expect(BackendUtils::ensure_runtime_pin() == BackendUtils::RuntimePin::Held,
           "this process holds the lock on its pinned runtime");

    fs::create_directories(bin / "therock-locks", ec);
    {
        OtherServerLock other(bin / "therock-locks" / "0.0.4.lock");
        expect(other.held(), "fixture holds a shared lock like another running server");

        BackendUtils::cleanup_old_therock_versions();

        expect(fs::exists(pinned_tarball / "version.txt"), "pinned tarball runtime is kept");
        expect(fs::exists(pinned_wheels / "version.txt"), "pinned wheel runtime is kept");
        expect(!fs::exists(old_tarball), "old tarball runtime is removed");
        expect(!fs::exists(old_other_arch), "old runtime for another arch is removed");
        expect(!fs::exists(old_wheels), "old wheel runtime is removed");
        expect(!fs::exists(leftover), "leftover .deleting directory is removed");
        expect(!fs::exists(tarball / "gfx1151-0.0.1.deleting"), "no .deleting directory is left behind");
        expect(fs::exists(no_dash / "version.txt"), "directory without a version suffix is untouched");
        expect(fs::exists(held_by_other / "version.txt"),
               "runtime locked by another server is kept intact");
    }

    BackendUtils::cleanup_old_therock_versions();
    expect(!fs::exists(held_by_other), "runtime is removed once no server holds its lock");
    expect(fs::exists(pinned_tarball / "version.txt"), "pinned runtime survives a second cleanup");

    fs::remove_all(base, ec);

    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed" << std::endl;
        return 1;
    }
    std::cout << "All TheRock cleanup tests passed" << std::endl;
    return 0;
}
