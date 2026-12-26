#pragma once

#include <pineforge/hpo/error.hpp>

#include "run_memory.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#ifdef __linux__
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace pineforge::hpo::detail {

// A row of the engine's report, which goes as it lies in memory.
template <class T>
inline constexpr bool is_c_struct = std::is_aggregate_v<T> && std::is_trivially_copyable_v<T>;

// The fields of a message between two processes of one program, one behind the other. The writer
// and the reader are called with the same fields in the same order.
class MessageWriter final {
public:
    template <class... Fields>
    void operator()(const Fields&... fields) {
        (put(fields), ...);
    }
    std::string take() { return std::move(bytes_); }

private:
    template <class T, std::enable_if_t<std::is_arithmetic_v<T> || std::is_enum_v<T>, int> = 0>
    void put(T value) {
        bytes_.append(reinterpret_cast<const char*>(&value), sizeof value);
    }
    void put(const std::string& text) {
        put(static_cast<std::uint64_t>(text.size()));
        bytes_ += text;
    }
    template <class T>
    void put(const std::optional<T>& value) {
        put(value.has_value());
        if (value)
            put(*value);
    }
    template <class T>
    void put(const std::vector<T>& values) {
        put(static_cast<std::uint64_t>(values.size()));
        if constexpr (is_c_struct<T>)
            bytes_.append(reinterpret_cast<const char*>(values.data()), values.size() * sizeof(T));
        else
            for (const auto& value : values)
                put(value);
    }
    template <class K, class V>
    void put(const std::map<K, V>& values) {
        put(static_cast<std::uint64_t>(values.size()));
        for (const auto& [key, value] : values) {
            put(key);
            put(value);
        }
    }
    template <class... T>
    void put(const std::variant<T...>& value) {
        put(static_cast<std::uint64_t>(value.index()));
        std::visit([this](const auto& one) { put(one); }, value);
    }

    std::string bytes_;
};

class MessageReader final {
public:
    explicit MessageReader(std::string_view bytes) : bytes_(bytes) {}
    template <class... Fields>
    void operator()(Fields&... fields) {
        (get(fields), ...);
    }

private:
    template <class T, std::enable_if_t<std::is_arithmetic_v<T> || std::is_enum_v<T>, int> = 0>
    void get(T& value) {
        std::memcpy(&value, cut(sizeof value).data(), sizeof value);
    }
    void get(std::string& text) { text = cut(size()); }
    template <class T>
    void get(std::optional<T>& value) {
        bool there = false;
        get(there);
        if (there)
            get(value.emplace());
        else
            value.reset();
    }
    template <class T>
    void get(std::vector<T>& values) {
        values.assign(static_cast<std::size_t>(size()), T{});
        if constexpr (is_c_struct<T>) {
            const auto rows = cut(values.size() * sizeof(T));
            if (!rows.empty())
                std::memcpy(values.data(), rows.data(), rows.size());
        } else {
            for (auto& value : values)
                get(value);
        }
    }
    template <class K, class V>
    void get(std::map<K, V>& values) {
        values.clear();
        for (auto left = size(); left != 0; --left) {
            K key{};
            get(key);
            get(values[std::move(key)]);
        }
    }
    template <class... T>
    void get(std::variant<T...>& value) {
        const auto index = size();
        std::uint64_t number = 0;
        ((number++ == index ? get(value.template emplace<T>()) : void()), ...);
    }

    std::uint64_t size() {
        std::uint64_t count = 0;
        get(count);
        return count;
    }
    std::string_view cut(std::uint64_t count) {
        if (count > bytes_.size())
            throw TypedHpoError<std::logic_error>("hpo_invariant", {},
                                                  "a worker's message ends early");
        const auto part = bytes_.substr(0, static_cast<std::size_t>(count));
        bytes_.remove_prefix(part.size());
        return part;
    }

    std::string_view bytes_;
};

// Workers in processes of their own. Each has what this process had when they were made possible:
// the bars, the strategy library, the expressions. What a run does to its memory or to its process
// stays with that run, and what a run may take can be limited.
class WorkerProcesses final {
public:
    // Works in the worker's process: the answer to a request.
    using Serve = std::function<std::string(std::string_view)>;

    struct Answer {
        // Nothing when the worker has ended instead; `status` says how then, as waitpid() does.
        std::optional<std::string> text;
        int status = 0;
        // The most memory that this worker has asked for so far, beyond what it began with.
        std::uint64_t peak = 0;
        // No process was to be had. The request went nowhere.
        bool no_worker = false;
        // The worker has ended before it had read the request: nothing has run.
        bool unread = false;
    };

    // A worker that finds no room for its answer ends with the first, and one that can't go on for
    // any other reason with the second.
    static constexpr int kNoRoom = 75;
    static constexpr int kFault = 70;

#ifdef __linux__
    // Splits off the keeper, which makes the workers. Nothing where this process has threads
    // already or the system refuses a process. The files `only_here` stay with this process.
    static std::unique_ptr<WorkerProcesses> start(const Serve& serve,
                                                  const std::vector<int>& only_here = {}) {
        // A thread that has just been joined can stand in the list for a moment more, and for a
        // longer one where other programs keep the processors busy. A command that runs several
        // studies had one thread before the first of them, so there the others are such.
        static bool alone_before = false;
        struct stat threads {};
        for (int look = 0;; ++look) {
            if (::stat("/proc/self/task", &threads) != 0)
                return nullptr;
            if (threads.st_nlink == 3)
                break;
            if (look == (alone_before ? 2000 : 20)) {
                alone_before = false;  // one of them lasts: nobody waits so long for it again
                return nullptr;
            }
            ::usleep(500);
        }
        alone_before = true;
        int ends[2];
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) != 0)
            return nullptr;
        const auto keeper = ::fork();
        if (keeper == 0) {
            ::close(ends[0]);
            for (const int file : only_here)
                ::close(file);
            keep(ends[1], serve);
        }
        ::close(ends[1]);
        if (keeper < 0) {
            ::close(ends[0]);
            return nullptr;
        }
        return std::unique_ptr<WorkerProcesses>(new WorkerProcesses(ends[0], keeper));
    }

    WorkerProcesses(const WorkerProcesses&) = delete;
    WorkerProcesses& operator=(const WorkerProcesses&) = delete;
    ~WorkerProcesses() {
        for (const auto& worker : idle_)
            ::close(worker.socket);
        ::close(control_);  // the keeper ends then, and every worker with it
        while (::waitpid(keeper_, nullptr, 0) < 0 && errno == EINTR) {
        }
    }

    // For a program that ends in the middle of its runs: ends every worker first. What a thread
    // was told that waits for one of them doesn't count any more, so it waits on. The program does
    // not wait for long: the system can hold a process that waits for a disk.
    void end_all() noexcept {
        for (int wait = 0; wait < 1000 && !mutex_.try_lock(); ++wait)
            ::usleep(1000);
        ::shutdown(control_, SHUT_RDWR);
        for (int wait = 0; wait < 1000 && ::waitpid(keeper_, nullptr, WNOHANG) == 0; ++wait)
            ::usleep(1000);
    }

    // On any thread: gives the request to a worker that has nothing to do, or to a new one, and
    // waits for its answer. The worker may take `room` bytes beyond what it began with; where the
    // engine can, it puts what is more into files, and else the run fails.
    Answer ask(const std::string& request, std::uint64_t room) {
        // Where memory is short the system ends workers first, also one that only waits. Then the
        // next one gets the request.
        while (const auto worker = idle_one()) {
            auto answer = ask(*worker, request, room);
            if (!answer.unread)
                return answer;
        }
        if (const auto worker = new_one())
            return ask(*worker, request, room);
        Answer nothing;
        nothing.no_worker = true;
        return nothing;
    }

    // Ends the workers that have nothing to do, and gives their memory back. The next request
    // gets a new one.
    void dismiss() {
        const std::lock_guard<std::mutex> lock(mutex_);
        for (const auto process : end_idle())
            wait_for(process);
    }

    // The same without waiting for their end. A new worker begins behind it.
    void let_go() {
        const std::lock_guard<std::mutex> lock(mutex_);
        for (const auto process : end_idle()) {
            const ::pid_t order = -process;
            all(::send, control_, &order, sizeof order);
        }
    }

private:
    struct Worker {
        int socket;
        ::pid_t process;
    };
    struct Head {
        std::uint64_t size;
        std::uint64_t memory;  // there: what the run may take; back: what it took at its most
    };

    WorkerProcesses(int control, ::pid_t keeper) : control_(control), keeper_(keeper) {}

    // ---- in this process ----

    Answer ask(const Worker& worker, const std::string& request, std::uint64_t room) {
        Answer answer;
        Head head{request.size(), room};
        std::string text;
        errno = 0;
        if (!send(worker.socket, head, request) || !receive(worker.socket, head, text)) {
            // The system resets the socket when the other end goes with something unread in it.
            answer.unread = errno == EPIPE || errno == ECONNRESET;
            answer.status = end_of(worker);
            return answer;
        }
        answer.text = std::move(text);
        answer.peak = head.memory;
        const std::lock_guard<std::mutex> lock(mutex_);
        idle_.push_back(worker);
        return answer;
    }

    std::optional<Worker> idle_one() {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (idle_.empty())
            return std::nullopt;
        const auto worker = idle_.back();
        idle_.pop_back();
        return worker;
    }

    std::optional<Worker> new_one() {
        const std::lock_guard<std::mutex> lock(mutex_);
        const ::pid_t order = 0;
        Worker worker{-1, 0};
        if (!all(::send, control_, &order, sizeof order) || !receive_worker(control_, worker))
            return std::nullopt;
        return worker;
    }

    // How that worker ended.
    int end_of(const Worker& worker) {
        ::close(worker.socket);
        const std::lock_guard<std::mutex> lock(mutex_);
        return wait_for(worker.process);
    }

    std::vector<::pid_t> end_idle() {
        std::vector<::pid_t> processes;
        for (const auto& worker : std::exchange(idle_, {})) {
            ::close(worker.socket);
            processes.push_back(worker.process);
        }
        return processes;
    }

    int wait_for(::pid_t process) {
        int status = 0;
        if (!all(::send, control_, &process, sizeof process) ||
            !all(::recv, control_, &status, sizeof status))
            return SIGKILL;  // the keeper is gone, and its workers with it
        return status;
    }

    // ---- in the keeper: one thread as long as it lives, so that it can always split ----

    [[noreturn]] static void keep(int control, const Serve& serve) noexcept {
        // Ctrl-C reaches the whole group of the terminal, and there the study decides when a run
        // ends.
        ::signal(SIGINT, SIG_IGN);
        ::signal(SIGTERM, SIG_IGN);
        ::signal(SIGCHLD, SIG_DFL);  // a program that ignores it hands that on
        std::vector<::pid_t> workers;
        try {
            follow_orders(control, serve, workers);
        } catch (...) {  // no room for one number more
        }
        // The study has ended, or its process has. Whoever waits for this one is told what the
        // runs have cost, and nobody finds a worker that has ended and was never asked for.
        for (const auto worker : workers)
            ::kill(worker, SIGKILL);
        for (const auto worker : workers)
            wait_until_ended(worker);
        ::_exit(0);
    }

    static int wait_until_ended(::pid_t worker) noexcept {
        int status = 0;
        while (::waitpid(worker, &status, 0) < 0 && errno == EINTR) {
        }
        return status;
    }

    // Each order is a number: 0 for a new worker, or one to wait for. Below 0 nobody asks how that
    // one ended. `workers` are those that nobody has waited for.
    static void follow_orders(int control, const Serve& serve, std::vector<::pid_t>& workers) {
        ::pid_t order = 0;
        while (all(::recv, control, &order, sizeof order)) {
            if (order != 0) {
                const auto worker = std::abs(order);
                const int status = wait_until_ended(worker);
                workers.erase(std::remove(workers.begin(), workers.end(), worker), workers.end());
                if (order > 0 && !all(::send, control, &status, sizeof status))
                    return;
                continue;
            }
            workers.reserve(workers.size() + 1);
            Worker worker{-1, -1};
            int ends[2] = {-1, -1};
            if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) == 0) {
                const auto keeper = ::getpid();
                worker = {ends[0], ::fork()};
                if (worker.process == 0) {
                    ::close(control);
                    ::close(ends[0]);
                    work(ends[1], keeper, serve);
                }
                ::close(ends[1]);
                if (worker.process > 0)
                    workers.push_back(worker.process);
            }
            const bool sent = send_worker(control, worker);
            ::close(ends[0]);
            if (!sent)
                return;
        }
    }

    // ---- in a worker ----

    // Nothing leaves this but the process itself: behind it lies a copy of the whole program.
    [[noreturn]] static void work(int socket, ::pid_t keeper, const Serve& serve) noexcept {
        // It ends with the keeper, however that ends.
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (::getppid() != keeper)
            ::_exit(0);
        try {
            answer_requests(socket, serve);
        } catch (const std::bad_alloc&) {
            ::_exit(kNoRoom);
        } catch (...) {
            ::_exit(kFault);
        }
        ::_exit(0);
    }

    static void answer_requests(int socket, const Serve& serve) {
        // When the whole machine runs out of memory, the system ends one of these, not the study.
        std::ofstream("/proc/self/oom_score_adj") << 1000;
        struct rlimit first {};
        const bool can_limit = ::getrlimit(RLIMIT_DATA, &first) == 0;
        const auto data = own_size("VmData:"), size = own_size("VmSize:");
        Head head{};
        std::string text;
        while (receive(socket, head, text)) {
            if (can_limit) {
                auto now = first;
                now.rlim_cur =
                    std::min<rlim_t>({data + head.memory, first.rlim_cur, first.rlim_max});
                ::setrlimit(RLIMIT_DATA, &now);
            }
            text = serve(text);
            head = {text.size(), std::max(own_size("VmPeak:"), size) - size};
            if (!send(socket, head, text))
                return;
        }
    }

    static std::uint64_t own_size(const char* name) {
        return listed_number("/proc/self/status", name) * 1024;
    }

    // ---- between them ----

    // Every byte, or false.
    template <class Move, class Data>
    static bool all(Move move, int socket, Data* data, std::size_t size) {
        using Byte = std::conditional_t<std::is_const_v<Data>, const char, char>;
        auto* bytes = reinterpret_cast<Byte*>(data);
        while (size != 0) {
            const auto count = move(socket, bytes, size, MSG_NOSIGNAL);
            if (count > 0) {
                bytes += count;
                size -= static_cast<std::size_t>(count);
            } else if (count == 0 || errno != EINTR) {
                return false;
            }
        }
        return true;
    }
    static bool send(int socket, const Head& head, const std::string& text) {
        return all(::send, socket, &head, sizeof head) &&
               all(::send, socket, text.data(), text.size());
    }
    static bool receive(int socket, Head& head, std::string& text) {
        if (!all(::recv, socket, &head, sizeof head))
            return false;
        text.resize(static_cast<std::size_t>(head.size));
        return all(::recv, socket, text.data(), text.size());
    }

    // The number of a new worker, below 0 if there is none, and this process's end of its socket.
    static bool send_worker(int control, const Worker& worker) {
        struct iovec bytes {const_cast<::pid_t*>(&worker.process), sizeof worker.process};
        alignas(struct cmsghdr) char space[CMSG_SPACE(sizeof(int))] = {};
        struct msghdr message {};
        message.msg_iov = &bytes;
        message.msg_iovlen = 1;
        if (worker.process > 0) {
            message.msg_control = space;
            message.msg_controllen = sizeof space;
            auto* const part = CMSG_FIRSTHDR(&message);
            part->cmsg_level = SOL_SOCKET;
            part->cmsg_type = SCM_RIGHTS;
            part->cmsg_len = CMSG_LEN(sizeof(int));
            std::memcpy(CMSG_DATA(part), &worker.socket, sizeof(int));
        }
        ::ssize_t sent;
        do {
            sent = ::sendmsg(control, &message, MSG_NOSIGNAL);
        } while (sent < 0 && errno == EINTR);
        return sent == static_cast<::ssize_t>(sizeof worker.process);
    }
    static bool receive_worker(int control, Worker& worker) {
        struct iovec bytes {&worker.process, sizeof worker.process};
        alignas(struct cmsghdr) char space[CMSG_SPACE(sizeof(int))] = {};
        struct msghdr message {};
        message.msg_iov = &bytes;
        message.msg_iovlen = 1;
        message.msg_control = space;
        message.msg_controllen = sizeof space;
        ::ssize_t got;
        do {
            got = ::recvmsg(control, &message, MSG_CMSG_CLOEXEC);
        } while (got < 0 && errno == EINTR);
        const auto* const part = CMSG_FIRSTHDR(&message);
        if (got != static_cast<::ssize_t>(sizeof worker.process) || worker.process <= 0 || !part ||
            part->cmsg_type != SCM_RIGHTS)
            return false;
        std::memcpy(&worker.socket, CMSG_DATA(part), sizeof(int));
        return true;
    }

    const int control_;
    const ::pid_t keeper_;
    std::mutex mutex_;  // for the keeper and the list
    std::vector<Worker> idle_;
#else
    static std::unique_ptr<WorkerProcesses> start(const Serve&, const std::vector<int>& = {}) {
        return nullptr;
    }
    Answer ask(const std::string&, std::uint64_t) { return {}; }
    void dismiss() {}
    void let_go() {}
    void end_all() noexcept {}
#endif
};

}  // namespace pineforge::hpo::detail
