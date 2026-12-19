#include <lemon/process_memory.h>

#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using lemon::sample_process_memory_bytes;

namespace {

int failures = 0;

void expect(bool ok, const std::string& what) {
    std::cout << (ok ? "PASS: " : "FAIL: ") << what << std::endl;
    if (!ok) ++failures;
}

constexpr uint64_t KiB = 1024;
constexpr uint64_t MiB = 1024 * KiB;
constexpr uint64_t GiB = 1024 * MiB;

std::string mib(std::optional<uint64_t> bytes) {
    if (!bytes) return "null";
    std::ostringstream out;
    out << static_cast<double>(*bytes) / MiB << " MiB";
    return out.str();
}

// ---------------------------------------------------------------------------
// A directory laid out like /proc

struct TempDir {
    fs::path path;
    TempDir() {
        std::string pattern = (fs::temp_directory_path() / "lemon-procmem-XXXXXX").string();
        if (!mkdtemp(pattern.data())) {
            std::perror("mkdtemp");
            std::exit(2);
        }
        path = pattern;
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void write_file(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path) << text;
}

struct FakeProc {
    TempDir dir;

    std::string root() const { return dir.path.string(); }

    fs::path pid_dir(int pid) const { return dir.path / std::to_string(pid); }

    // ram_kib empty: the status of a zombie, which has no memory lines.
    void process(int pid, std::optional<uint64_t> vm_rss_kib, std::optional<uint64_t> rss_anon_kib) {
        std::string status = "Name:\tfake\nPid:\t" + std::to_string(pid) + "\n";
        status += vm_rss_kib || rss_anon_kib ? "State:\tS (sleeping)\n" : "State:\tZ (zombie)\n";
        if (vm_rss_kib) status += "VmRSS:\t" + std::to_string(*vm_rss_kib) + " kB\n";
        if (rss_anon_kib) status += "RssAnon:\t" + std::to_string(*rss_anon_kib) + " kB\n";
        write_file(pid_dir(pid) / "status", status);
        fs::create_directories(pid_dir(pid) / "fd");
        fs::create_directories(pid_dir(pid) / "fdinfo");
        fs::create_directories(pid_dir(pid) / "task" / std::to_string(pid));
    }

    void children(int pid, int tid, const std::vector<int>& kids) {
        std::string text;
        for (int kid : kids) text += std::to_string(kid) + " ";
        write_file(pid_dir(pid) / "task" / std::to_string(tid) / "children", text);
    }

    void fd(int pid, int fd, const std::string& target, const std::string& fdinfo = "") {
        fs::create_symlink(target, pid_dir(pid) / "fd" / std::to_string(fd));
        write_file(pid_dir(pid) / "fdinfo" / std::to_string(fd), "pos:\t0\nflags:\t02100002\n" + fdinfo);
    }

    void drm_client(int pid, int fd_number, int client_id, uint64_t gtt_kib, uint64_t vram_kib,
                    const std::string& driver = "amdgpu") {
        fd(pid, fd_number, "/dev/dri/renderD128",
           "drm-driver:\t" + driver + "\ndrm-pdev:\t0000:c3:00.0\ndrm-client-id:\t" +
               std::to_string(client_id) + "\ndrm-resident-gtt:\t" + std::to_string(gtt_kib) +
               " KiB\ndrm-resident-vram:\t" + std::to_string(vram_kib) + " KiB\n");
    }
};

void test_fake_proc() {
    {
        FakeProc proc;
        proc.process(100, 2048, 1024);
        proc.drm_client(100, 5, 7, 1024 * 1024, 512);
        proc.fd(100, 6, "/dev/kfd");
        expect(sample_process_memory_bytes(100, proc.root()) == 2048 * KiB + GiB + 512 * KiB,
               "a single process counts its VmRSS and its DRM client, as before");
    }
    {
        FakeProc proc;
        proc.process(100, 2048, 1024);
        proc.drm_client(100, 5, 7, 1024 * 1024, 0);
        proc.children(100, 100, {200});
        proc.process(200, 4096, 512);
        proc.drm_client(200, 9, 7, 1024 * 1024, 0);
        proc.fd(200, 10, "/dev/kfd");
        expect(sample_process_memory_bytes(100, proc.root()) == 2048 * KiB + GiB + 512 * KiB,
               "a GPU handle the child shares with its parent counts once, its RAM as RssAnon");
    }
    {
        FakeProc proc;
        proc.process(100, 2048, 1024);
        proc.drm_client(100, 5, 7, 1024, 0);
        proc.drm_client(100, 6, 7, 1024, 0);
        proc.children(100, 100, {200});
        proc.process(200, 4096, 512);
        proc.drm_client(200, 9, 8, 3 * 1024 * 1024, 0);
        proc.drm_client(200, 10, 8, 3 * 1024 * 1024, 0);
        expect(sample_process_memory_bytes(100, proc.root()) ==
                   2048 * KiB + 1024 * KiB + 512 * KiB + 3 * GiB,
               "a child's own DRM client is added once, however many fds it has");
    }
    {
        FakeProc proc;
        proc.process(100, 1000, 500);
        proc.children(100, 101, {200});
        proc.children(100, 100, {});
        proc.process(200, 900, 300);
        proc.children(200, 200, {300, 200, 100});
        proc.process(300, 800, 100);
        expect(sample_process_memory_bytes(100, proc.root()) == (1000 + 300 + 100) * KiB,
               "children another thread started and grandchildren are counted, each once");
    }
    {
        FakeProc proc;
        proc.process(100, 1000, 500);
        proc.children(100, 100, {200, 300, 400});
        proc.process(200, std::nullopt, std::nullopt);
        proc.process(400, 900, 300);
        expect(sample_process_memory_bytes(100, proc.root()) == (1000 + 300) * KiB,
               "a zombie child and a child that exited before it was read count nothing");
    }
    {
        FakeProc proc;
        proc.process(100, 1000, 500);
        proc.children(100, 100, {200, 300});
        proc.process(200, std::nullopt, std::nullopt);
        proc.drm_client(200, 9, 7, 1024 * 1024, 0);
        proc.process(300, 900, 300);
        proc.drm_client(300, 11, 7, 1024 * 1024, 0);
        expect(sample_process_memory_bytes(100, proc.root()) == (1000 + 300) * KiB + GiB,
               "a GPU handle shared with a child that exited mid-sample still counts once");
    }
    {
        FakeProc proc;
        proc.process(100, 1000, 500);
        proc.children(100, 100, {200});
        proc.process(200, 900, 300);
        proc.fd(200, 4, "/dev/kfd");
        expect(!sample_process_memory_bytes(100, proc.root()),
               "a child with ROCm memory but no render-node client makes the sample unknown");
    }
    {
        FakeProc proc;
        proc.process(100, 1000, 500);
        proc.children(100, 100, {200});
        proc.process(200, 900, 300);
        proc.drm_client(200, 4, 3, 1024, 0, "i915");
        expect(!sample_process_memory_bytes(100, proc.root()),
               "a child on an unsupported GPU driver makes the sample unknown");
    }
    {
        FakeProc proc;
        proc.process(100, std::nullopt, std::nullopt);
        expect(!sample_process_memory_bytes(100, proc.root()), "a zombie backend reads as gone");
        expect(!sample_process_memory_bytes(555, proc.root()), "a backend that exited reads as gone");
        expect(!sample_process_memory_bytes(0, proc.root()), "pid 0 is never sampled");
    }
}

// ---------------------------------------------------------------------------
// Real process trees: the test binary runs itself as root and worker processes

constexpr size_t kSharedBytes = 64 * MiB;
constexpr size_t kPrivateBytes = 32 * MiB;

std::string self_exe() {
    return fs::read_symlink("/proc/self/exe").string();
}

void announce(int ready_fd, const std::string& role) {
    const std::string line = role + " " + std::to_string(getpid()) + "\n";
    if (write(ready_fd, line.data(), line.size()) != static_cast<ssize_t>(line.size())) _exit(3);
}

void wait_for_eof(int ctl_fd) {
    char byte;
    while (read(ctl_fd, &byte, 1) > 0) {
    }
}

// Maps the shared memfd and file and reads every page, so both are resident
// in this process too.
void map_shared(int memfd, const std::string& file) {
    const int file_fd = open(file.c_str(), O_RDONLY | O_CLOEXEC);
    if (file_fd < 0) _exit(4);
    for (int fd : {memfd, file_fd}) {
        auto* p = static_cast<volatile char*>(
            mmap(nullptr, kSharedBytes, PROT_READ, MAP_SHARED, fd, 0));
        if (p == MAP_FAILED) _exit(5);
        char sum = 0;
        for (size_t i = 0; i < kSharedBytes; i += 4096) sum += p[i];
        (void)sum;
    }
    close(file_fd);
}

void touch_private() {
    auto* p = static_cast<char*>(
        mmap(nullptr, kPrivateBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (p == MAP_FAILED) _exit(6);
    std::memset(p, 1, kPrivateBytes);
}

pid_t spawn_worker(const std::string& role, int depth, const std::vector<std::string>& fds) {
    const pid_t pid = fork();
    if (pid != 0) return pid;
    std::vector<std::string> args{self_exe(), "worker", role, std::to_string(depth)};
    args.insert(args.end(), fds.begin(), fds.end());
    std::vector<char*> argv;
    for (auto& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);
    execv(argv[0], argv.data());
    _exit(7);
}

// argv: worker <role> <depth> <memfd> <file> <ready_fd> <ctl_fd>
int run_worker(char** argv) {
    const std::string role = argv[2];
    const int depth = std::atoi(argv[3]);
    const int memfd = std::atoi(argv[4]);
    const std::string file = argv[5];
    const int ready_fd = std::atoi(argv[6]);
    const int ctl_fd = std::atoi(argv[7]);
    const std::vector<std::string> fds{argv[4], argv[5], argv[6], argv[7]};
    map_shared(memfd, file);
    touch_private();
    std::vector<pid_t> kids;
    if (depth > 0) kids.push_back(spawn_worker(role + ".child", depth - 1, fds));
    announce(ready_fd, role);
    wait_for_eof(ctl_fd);
    for (pid_t kid : kids) waitpid(kid, nullptr, 0);
    return 0;
}

// argv: root <memfd> <file> <ready_fd> <ctl_fd>
int run_root(char** argv) {
    const int memfd = std::atoi(argv[2]);
    const std::string file = argv[3];
    const int ready_fd = std::atoi(argv[4]);
    const int ctl_fd = std::atoi(argv[5]);
    const std::vector<std::string> fds{argv[2], argv[3], argv[4], argv[5]};
    map_shared(memfd, file);
    std::vector<pid_t> kids;
    kids.push_back(spawn_worker("main", 1, fds));
    // The thread stays alive while the test samples: a child is listed only in
    // the children file of the thread that started it.
    std::atomic<pid_t> from_thread{0};
    std::thread spawner([&] {
        from_thread = spawn_worker("thread", 0, fds);
        announce(ready_fd, "spawner");
        wait_for_eof(ctl_fd);
    });
    const pid_t zombie = fork();
    if (zombie == 0) _exit(0);
    kids.push_back(zombie);
    announce(ready_fd, "root");
    wait_for_eof(ctl_fd);
    spawner.join();
    kids.push_back(from_thread);
    for (pid_t kid : kids) waitpid(kid, nullptr, 0);
    return 0;
}

std::optional<uint64_t> status_bytes(pid_t pid, const std::string& key) {
    std::ifstream in("/proc/" + std::to_string(pid) + "/status");
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind(key, 0) == 0) return std::stoull(line.substr(key.size())) * KiB;
    }
    return std::nullopt;
}

uint64_t pss_bytes(pid_t pid) {
    std::ifstream in("/proc/" + std::to_string(pid) + "/smaps_rollup");
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("Pss:", 0) == 0) return std::stoull(line.substr(4)) * KiB;
    }
    return 0;
}

char state(pid_t pid) {
    std::ifstream in("/proc/" + std::to_string(pid) + "/status");
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("State:", 0) != 0) continue;
        std::istringstream fields(line.substr(6));
        char code = '?';
        fields >> code;
        return code;
    }
    return '?';
}

uint64_t distance(uint64_t a, uint64_t b) {
    return a > b ? a - b : b - a;
}

struct Tree {
    pid_t root = 0;
    std::map<std::string, pid_t> pids;
    int ctl_write = -1;
    TempDir dir;

    Tree() {
        const int memfd = memfd_create("lemon-procmem", 0);
        if (memfd < 0 || ftruncate(memfd, kSharedBytes) != 0) std::exit(2);
        auto* shared = static_cast<char*>(
            mmap(nullptr, kSharedBytes, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0));
        std::memset(shared, 2, kSharedBytes);
        munmap(shared, kSharedBytes);
        const std::string file = (dir.path / "mapped").string();
        {
            std::ofstream out(file, std::ios::binary);
            const std::string block(MiB, '3');
            for (size_t i = 0; i < kSharedBytes / MiB; ++i) out << block;
        }
        int ready[2];
        int ctl[2];
        if (pipe(ready) != 0 || pipe2(ctl, O_CLOEXEC) != 0) std::exit(2);
        root = fork();
        if (root == 0) {
            const int ctl_read = dup(ctl[0]);
            std::vector<std::string> args{self_exe(), "root", std::to_string(memfd), file,
                                          std::to_string(ready[1]), std::to_string(ctl_read)};
            std::vector<char*> argv;
            for (auto& arg : args) argv.push_back(arg.data());
            argv.push_back(nullptr);
            close(ready[0]);
            execv(argv[0], argv.data());
            _exit(7);
        }
        close(memfd);
        close(ready[1]);
        close(ctl[0]);
        ctl_write = ctl[1];
        FILE* in = fdopen(ready[0], "r");
        char role[64];
        int pid = 0;
        while (pids.size() < 5 && std::fscanf(in, "%63s %d", role, &pid) == 2) pids[role] = pid;
        std::fclose(in);
        if (pids.size() < 5) {
            std::cerr << "the process tree did not start" << std::endl;
            std::exit(2);
        }
    }

    ~Tree() {
        close(ctl_write);
        waitpid(root, nullptr, 0);
    }

    std::vector<pid_t> workers() const {
        return {pids.at("main"), pids.at("main.child"), pids.at("thread")};
    }
};

void test_real_tree() {
    Tree tree;
    const pid_t root = tree.root;
    std::cout << "tree: root " << root << ", workers " << tree.pids.at("main") << " "
              << tree.pids.at("main.child") << " " << tree.pids.at("thread") << std::endl;

    const auto sample = sample_process_memory_bytes(root);
    const uint64_t root_rss = status_bytes(root, "VmRSS:").value_or(0);
    uint64_t workers_anon = 0;
    uint64_t sum_rss = root_rss;
    uint64_t sum_pss = pss_bytes(root);
    for (pid_t worker : tree.workers()) {
        workers_anon += status_bytes(worker, "RssAnon:").value_or(0);
        sum_rss += status_bytes(worker, "VmRSS:").value_or(0);
        sum_pss += pss_bytes(worker);
    }
    std::cout << "sample " << mib(sample) << ", root VmRSS " << mib(root_rss) << ", Pss sum "
              << mib(sum_pss) << ", VmRSS sum " << mib(sum_rss) << std::endl;

    expect(sample.has_value(), "a tree with a zombie child is still measured");
    if (!sample) return;
    expect(workers_anon >= 3 * kPrivateBytes && distance(*sample, root_rss + workers_anon) < 4 * MiB,
           "the private memory of every worker is counted: grandchild and thread-started child too");
    expect(distance(*sample, sum_pss) < 24 * MiB,
           "the sample matches the tree's proportional set size");
    expect(sum_rss > *sample + 3 * 2 * kSharedBytes - 24 * MiB,
           "the shared memfd and file mapping count once, not once per process");

    const pid_t gone = tree.pids.at("thread");
    const uint64_t gone_anon = status_bytes(gone, "RssAnon:").value_or(0);
    kill(gone, SIGKILL);
    for (int i = 0; i < 2000 && state(gone) != 'Z'; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto after = sample_process_memory_bytes(root);
    expect(state(gone) == 'Z' && after && distance(*sample - gone_anon, *after) < 4 * MiB,
           "a killed worker, now a zombie, drops out of the sample");

    using clock = std::chrono::steady_clock;
    constexpr int rounds = 200;
    const auto start = clock::now();
    for (int i = 0; i < rounds; ++i) (void)sample_process_memory_bytes(root);
    const auto each = std::chrono::duration_cast<std::chrono::microseconds>(clock::now() - start) / rounds;
    std::cout << "one sample of the tree takes " << each.count() << " us" << std::endl;
}

bool children_files_exist() {
    return fs::exists("/proc/self/task/" + std::to_string(getpid()) + "/children");
}

} // namespace

int main(int argc, char** argv) {
    if (argc >= 8 && std::string(argv[1]) == "worker") return run_worker(argv);
    if (argc >= 6 && std::string(argv[1]) == "root") return run_root(argv);

    test_fake_proc();
    if (children_files_exist()) {
        test_real_tree();
    } else {
        std::cout << "SKIP: this kernel lists no /proc/<pid>/task/<tid>/children (CONFIG_PROC_CHILDREN)"
                  << std::endl;
    }
    if (failures) {
        std::cout << failures << " process memory test(s) failed" << std::endl;
        return 1;
    }
    std::cout << "All process memory tests passed" << std::endl;
    return 0;
}
