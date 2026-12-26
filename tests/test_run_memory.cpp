// What a study can share: the machine's free memory and the limits of control groups, read from
// made-up copies of the system's files, and the part of one run. And the limit on the memory of
// the program while its runs are on threads.
#include "program_limit.hpp"
#include "run_memory.hpp"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifdef __linux__
#include <sys/resource.h>
#endif

namespace {

namespace fs = std::filesystem;
using pineforge::hpo::RunMemoryPlan;
using pineforge::hpo::detail::free_memory;
using pineforge::hpo::detail::left_by_own_limit;
using pineforge::hpo::detail::short_of_memory;
using pineforge::hpo::detail::store_share;

constexpr std::uint64_t kMiB = 1024 * 1024;

void require(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

void write(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path) << text;
}

struct System {
    explicit System(const fs::path& directory) : root(directory) {
        fs::remove_all(root);
        write(root / "meminfo", "MemTotal:       65536 kB\nMemAvailable:   32768 kB\n");
        write(root / "self/cgroup", "0::/\n");
        write(root / "self/status", "Name:\tnative\nRssAnon:\t 4096 kB\nRssFile:\t 2048 kB\n");
    }
    std::optional<std::uint64_t> free() const {
        return free_memory(root / "groups", root / "self", root / "meminfo");
    }
    const fs::path root;
};

void test_free_memory(const fs::path& directory) {
    // The machine alone: 32 MiB less the 2 MiB of the program's and the bars' own file pages.
    const System system(directory);
    require(system.free() == 30 * kMiB, "free memory of a machine without a limit");

    // A container sees its own group as the root. Cached files don't count as used.
    write(system.root / "groups/memory.max", std::to_string(16 * kMiB) + "\n");
    write(system.root / "groups/memory.stat",
          "anon " + std::to_string(3 * kMiB) + "\nfile " + std::to_string(9 * kMiB) +
              "\nshmem " + std::to_string(kMiB) + "\n");
    require(system.free() == 10 * kMiB, "free memory of a container");
    write(system.root / "groups/memory.max", "max\n");
    require(system.free() == 30 * kMiB, "a group without a limit");
    write(system.root / "groups/memory.max", std::to_string(64 * 1024 * kMiB) + "\n");
    require(system.free() == 30 * kMiB, "a limit above the machine's memory");
    write(system.root / "groups/memory.max", std::to_string(2 * kMiB) + "\n");
    require(system.free() == 0U, "a container that is full");
}

void test_named_groups(const fs::path& directory) {
    // Outside a container the group has a name, and every group above it counts.
    const System system(directory);
    write(system.root / "self/cgroup", "0::/work.slice/study.scope\n");
    write(system.root / "groups/work.slice/memory.max", std::to_string(12 * kMiB) + "\n");
    write(system.root / "groups/work.slice/memory.stat", "anon 0\nshmem 0\n");
    write(system.root / "groups/work.slice/study.scope/memory.max", "max\n");
    require(system.free() == 10 * kMiB, "the limit of a group above");
    write(system.root / "groups/work.slice/study.scope/memory.max",
          std::to_string(8 * kMiB) + "\n");
    require(system.free() == 6 * kMiB, "the process's own group");
}

void test_older_groups(const fs::path& directory) {
    const System system(directory);
    write(system.root / "self/cgroup", "5:cpu,cpuacct:/job\n4:memory:/job\n");
    write(system.root / "groups/memory/memory.limit_in_bytes", "9223372036854771712\n");
    write(system.root / "groups/memory/job/memory.limit_in_bytes",
          std::to_string(10 * kMiB) + "\n");
    write(system.root / "groups/memory/job/memory.stat",
          "rss 5\ntotal_rss " + std::to_string(kMiB) + "\ntotal_shmem 0\n");
    require(system.free() == 7 * kMiB, "a limit of the older kind");
}

void test_own_limit(const fs::path& directory) {
    // ulimit -d counts the private memory that the process has asked for, ulimit -v all of it.
    const System system(directory);
    write(system.root / "self/status",
          "RssFile:\t 2048 kB\nVmSize:\t 9216 kB\nVmData:\t 4096 kB\n");
    const auto limits = [&](const std::string& data, const std::string& all) {
        write(system.root / "self/limits",
              "Limit                     Soft Limit           Hard Limit           Units\n"
              "Max data size             " + data + "             unlimited            bytes\n"
              "Max address space         " + all + "             unlimited            bytes\n");
    };
    limits("unlimited", "unlimited");
    require(!left_by_own_limit(system.root / "self"), "a process without a limit");
    require(system.free() == 30 * kMiB, "free memory without a limit of the process");
    limits(std::to_string(20 * kMiB), "unlimited");
    require(system.free() == 16 * kMiB, "a limit on private memory");
    limits(std::to_string(20 * kMiB), std::to_string(21 * kMiB));
    require(system.free() == 12 * kMiB, "a limit on all memory");
    limits(std::to_string(2 * kMiB), "unlimited");
    require(system.free() == 0U, "a process that has reached its limit");

    require(short_of_memory(8 * 1024 * kMiB - 1, 8), "less than 1 GiB for each of eight runs");
    require(!short_of_memory(8 * 1024 * kMiB, 8), "a limit with room for eight runs");
    require(!short_of_memory(std::nullopt, 8), "no limit");
}

void test_unknown_system(const fs::path& directory) {
    const System system(directory);
    write(system.root / "meminfo", "MemTotal: 65536 kB\n");
    require(!system.free(), "a system that does not say what is free");
}

void test_store_share() {
    RunMemoryPlan plan;
    plan.stores = 100 * kMiB;
    plan.outside = 10 * kMiB;
    // One sixteenth of the free memory stays free: 480 of these 512 MiB are for the runs.
    const auto free = 512 * kMiB;
    require(store_share(free, 8, plan) == 50 * kMiB, "the part of one of eight runs");
    require(!store_share(free, 4, plan), "four runs have room for the usual sizes");
    require(!store_share(free, 1, plan), "a run alone has all of it");
    require(store_share(64 * kMiB, 8, plan) == 0U, "no room beside what can't go to a file");
    require(store_share(0, 8, plan) == 0U, "nothing is free");
    // Orders, lots and lists take the most that the script can have, but no more than half.
    plan.most = 10 * kMiB;
    require(store_share(free, 8, plan) == 40 * kMiB, "short lists");
    plan.most = 1000 * kMiB;
    require(store_share(free, 8, plan) == 25 * kMiB, "long lists");
    plan.most = std::uint64_t{1} << 50U;
    require(!store_share(4 * free, 8, plan), "lists without an end beside much room");
}

#if defined(__linux__) && !defined(PFH_SANITIZER)
// Behind a user's `ulimit -d` a run on a thread takes all that it gets, as C code does that is
// refused without a word. Its result doesn't count then, and the program's own work beside it
// still finds memory, time and again.
void test_own_work_beside_a_full_run() {
    using pineforge::hpo::cli::ProgramLimit;
    using pineforge::hpo::cli::RunOnThisThread;
    struct rlimit before {};
    require(::getrlimit(RLIMIT_DATA, &before) == 0, "the limit of this process");
    auto own = before;
    own.rlim_cur =
        pineforge::hpo::detail::listed_number("/proc/self/status", "VmData:") * 1024 + 256 * kMiB;
    require(::setrlimit(RLIMIT_DATA, &own) == 0, "a limit as by ulimit -d");
    void* taken = nullptr;  // pieces of memory, in each the address of the one before
    std::string failed;
    {
        ProgramLimit limit;
        limit.set(std::uint64_t{1} << 40U);
        if (limit.refused())
            failed = "a run beside an empty memory doesn't count";
        for (int time = 1; time <= 4 && failed.empty(); ++time) {
            {
                const RunOnThisThread working;
                // Down to small pieces, so that nothing is left that the own work could do with.
                for (std::size_t size = kMiB; size >= 4096; size /= 2) {
                    while (void* const piece = std::malloc(size)) {
                        std::memcpy(piece, &taken, sizeof taken);
                        taken = piece;
                    }
                }
            }
            // The look above serves for a millisecond.
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            if (!limit.refused())
                failed = "a run that was refused memory counts";
            try {
                const std::vector<char> own_work(kMiB / 2, 'x');
                const volatile char* const seen = own_work.data();  // so that it is really made
                if (seen[0] != 'x')
                    failed = "the program's own work reads something else than it wrote";
            } catch (const std::bad_alloc&) {
                failed = "no memory for the program's own work, time " + std::to_string(time);
            }
        }
        while (void* const piece = taken) {
            std::memcpy(&taken, piece, sizeof taken);
            std::free(piece);
        }
    }
    require(::setrlimit(RLIMIT_DATA, &before) == 0, "the limit as it was");
    require(failed.empty(), failed);
}
#endif

}  // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "usage: test_run_memory DIRECTORY");
        const fs::path directory(argv[1]);
        test_free_memory(directory / "machine");
        test_named_groups(directory / "named");
        test_older_groups(directory / "older");
        test_own_limit(directory / "own");
        test_unknown_system(directory / "unknown");
        test_store_share();
#if defined(__linux__) && !defined(PFH_SANITIZER)
        test_own_work_beside_a_full_run();
#endif
    } catch (const std::exception& error) {
        std::cerr << "test_run_memory: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
