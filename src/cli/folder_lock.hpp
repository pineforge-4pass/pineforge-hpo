#pragma once

#include <cerrno>

#include <sys/file.h>
#include <unistd.h>

namespace pineforge::hpo::detail {

// Locks an open folder for this program alone. Gives 0, or what the system says: EWOULDBLOCK where
// another program has the lock. It ends with the program, however that ends. But a process that
// the program has just split off for its runs has the lock too, until it gets a processor and
// closes the folder. So this asks for a second before it gives up.
inline int lock_folder(int folder) noexcept {
    for (int look = 0;; ++look) {
        if (::flock(folder, LOCK_EX | LOCK_NB) == 0)
            return 0;
        const int error = errno;
        if (error != EWOULDBLOCK || look == 100)
            return error;
        ::usleep(10'000);
    }
}

}  // namespace pineforge::hpo::detail
