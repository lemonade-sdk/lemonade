// read_file_inside() is handed the path to open with no earlier check, so a path
// that leaves the root through a symlink stands in for one swapped after a check.

#include <lemon/utils/long_path.h>
#include <lemon/utils/safe_fs.h>

#include "support/test_state_isolation.h"
#include "utils/safe_fs_detail.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <new>
#include <string>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using lemon::utils::read_file_inside;

static int g_failures = 0;

static void check(const char* name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++g_failures;
}

static void write_file(const fs::path& path, const std::string& bytes) {
    std::ofstream out(path, std::ios::binary);
    out << bytes;
}

int main() {
    const fs::path scratch = fs::canonical(lemon::test::make_scratch_dir("read-file-inside"));
    const fs::path root = scratch / "sandbox";
    const fs::path outside = scratch / "outside";
    fs::create_directories(root);
    fs::create_directories(outside);
    write_file(root / "inside.wav", "RIFF-inside");
    write_file(root / "at-cap.wav", std::string(16, 'a'));
    write_file(root / "over-cap.wav", std::string(17, 'a'));
    write_file(root / "empty.wav", "");
    write_file(outside / "secret.wav", "RIFF-secret");

    std::string contents;
    std::error_code ec = read_file_inside(root / "inside.wav", root, 16, contents);
    check("regular file inside the root is read", !ec && contents == "RIFF-inside");
    ec = read_file_inside(root / "at-cap.wav", root, 16, contents);
    check("file at the cap is read", !ec && contents.size() == 16);
    ec = read_file_inside(root / "over-cap.wav", root, 16, contents);
    check("file over the cap is too large",
          ec == std::errc::file_too_large && contents.empty());
    ec = read_file_inside(root / "empty.wav", root, 16, contents);
    check("empty file reads as empty", !ec && contents.empty());
    ec = read_file_inside(root / "missing.wav", root, 16, contents);
    check("missing file is refused", static_cast<bool>(ec));
    ec = read_file_inside(root, root, 16, contents);
    check("the root directory is refused", static_cast<bool>(ec));
    ec = read_file_inside(outside / "secret.wav", root, 16, contents);
    check("file outside the root is refused", ec && contents.empty());
    ec = read_file_inside(root / "inside.wav", scratch / "no-such-root", 16, contents);
    check("unresolvable root is refused", static_cast<bool>(ec));

    fs::path deep = root;
    for (char c = 'a'; c < 'm'; ++c) deep /= std::string(24, c);
    fs::create_directories(lemon::utils::long_path(deep));
    write_file(lemon::utils::long_path(deep / "deep.wav"), "RIFF-deep");
    ec = read_file_inside(deep / "deep.wav", root, 16, contents);
    check("file past MAX_PATH is read",
          deep.native().size() > 260 && !ec && contents == "RIFF-deep");

#ifdef _WIN32
    write_file(root / "being-written.wav", "RIFF-writing");
    HANDLE writer = CreateFileW((root / "being-written.wav").c_str(), GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    ec = read_file_inside(root / "being-written.wav", root, 16, contents);
    if (writer != INVALID_HANDLE_VALUE) CloseHandle(writer);
    check("file another process holds open for writing is read",
          writer != INVALID_HANDLE_VALUE && !ec && contents == "RIFF-writing");
#else
    fs::create_directory_symlink(outside, root / "linked-dir");
    ec = read_file_inside(root / "linked-dir" / "secret.wav", root, 16, contents);
    check("symlinked parent leading outside is refused",
          ec && ec != std::errc::file_too_large && contents.empty());

    fs::create_directory(root / "real-dir");
    write_file(root / "real-dir" / "nested.wav", "RIFF-nested");
    fs::create_directory_symlink(root / "real-dir", root / "linked-inside");
    ec = read_file_inside(root / "linked-inside" / "nested.wav", root, 16, contents);
    check("symlinked parent staying inside is read", !ec && contents == "RIFF-nested");

    fs::create_symlink(outside / "secret.wav", root / "link-out.wav");
    ec = read_file_inside(root / "link-out.wav", root, 16, contents);
    check("final symlink leading outside is refused", ec && contents.empty());
    fs::create_symlink(root / "inside.wav", root / "link-in.wav");
    ec = read_file_inside(root / "link-in.wav", root, 16, contents);
    check("final symlink staying inside is refused", ec && contents.empty());

    fs::create_hard_link(outside / "secret.wav", root / "hard-link.wav");
    ec = read_file_inside(root / "hard-link.wav", root, 16, contents);
    check("hard link to a file outside is refused", ec && contents.empty());

    write_file(outside / "secret-2.wav", "RIFF-secret");
    fs::create_hard_link(outside / "secret-2.wav", root / "clip.wav");
    const int clip = ::open((root / "clip.wav").c_str(), O_RDONLY | O_CLOEXEC);
    fs::remove(root / "clip.wav");
    ec = lemon::utils::detail::read_opened_file_inside(clip, root, 16, contents);
    ::close(clip);
    check("hard link unlinked between open and checks is refused", ec && contents.empty());

    ::mkfifo((root / "fifo.wav").c_str(), 0600);
    ec = read_file_inside(root / "fifo.wav", root, 16, contents);
    check("FIFO is refused without blocking", static_cast<bool>(ec));

    fs::create_directories(scratch / "swap-root");
    fs::create_directories(scratch / "swap-outside");
    write_file(scratch / "swap-root" / "clip.wav", "RIFF-inside");
    write_file(scratch / "swap-outside" / "clip.wav", "RIFF-secret");
    const fs::path swap_root = fs::canonical(scratch / "swap-root");
    fs::rename(swap_root, scratch / "swap-root-moved");
    fs::create_directory_symlink(scratch / "swap-outside", swap_root);
    ec = read_file_inside(swap_root / "clip.wav", swap_root, 16, contents);
    check("root swapped for an outside symlink after the caller resolved it is refused",
          ec && contents.empty());

    fs::create_directory_symlink(root, scratch / "linked-root");
    const fs::path linked_root = fs::canonical(scratch / "linked-root");
    ec = read_file_inside(linked_root / "inside.wav", linked_root, 16, contents);
    check("root reached through a symlink reads once the caller resolves it",
          !ec && contents == "RIFF-inside");
#endif

#ifdef __linux__
    // An address-space limit makes the read buffer's allocation throw after the open.
    { std::ofstream big(root / "big.wav", std::ios::binary); }
    fs::resize_file(root / "big.wav", std::uintmax_t{256} << 20);
    long pages = 0;
    std::ifstream("/proc/self/statm") >> pages;
    rlimit old_limit{};
    ::getrlimit(RLIMIT_AS, &old_limit);
    rlimit tight = old_limit;
    tight.rlim_cur = static_cast<rlim_t>(pages) * static_cast<rlim_t>(::sysconf(_SC_PAGESIZE)) +
                     (rlim_t{64} << 20);
    const auto fds_before = std::distance(fs::directory_iterator("/proc/self/fd"),
                                          fs::directory_iterator{});
    bool threw = false;
    ::setrlimit(RLIMIT_AS, &tight);
    try {
        read_file_inside(root / "big.wav", root, std::size_t{1} << 30, contents);
    } catch (const std::bad_alloc&) {
        threw = true;
    }
    ::setrlimit(RLIMIT_AS, &old_limit);
    const auto fds_after = std::distance(fs::directory_iterator("/proc/self/fd"),
                                         fs::directory_iterator{});
    check("a throwing read closes its descriptor", threw && fds_after == fds_before);
#endif

    return g_failures == 0 ? 0 : 1;
}
