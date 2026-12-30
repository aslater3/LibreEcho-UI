// SPDX-License-Identifier: MIT
//
// Reads the clocks the players read, each between two readings of the host's
// CLOCK_MONOTONIC_RAW, and waits for a deadline. The host is asked by syscall,
// which clock_skew_shim.c does not replace. Prints nanoseconds; the caller
// judges them.
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>

#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

namespace {

int64_t to_ns(const timespec& t) { return int64_t{t.tv_sec} * 1000000000 + t.tv_nsec; }

int64_t host_ns() {
    timespec t{};
    syscall(SYS_clock_gettime, CLOCK_MONOTONIC_RAW, &t);
    return to_ns(t);
}

int64_t libc_ns(clockid_t clock) {
    timespec t{};
    clock_gettime(clock, &t);
    return to_ns(t);
}

// The narrowest of many samples: the scheduler interrupts some of them.
template <typename Read>
void print_sample(const char* name, Read read) {
    int64_t best[3] = {0, 0, INT64_MAX};
    for (int i = 0; i < 1000; ++i) {
        const int64_t before = host_ns();
        const int64_t player = read();
        const int64_t after = host_ns();
        if (after - before < best[2] - best[0]) {
            best[0] = before;
            best[1] = player;
            best[2] = after;
        }
    }
    std::printf("%s %lld %lld %lld\n", name, static_cast<long long>(best[0]),
                static_cast<long long>(best[1]), static_cast<long long>(best[2]));
}

}  // namespace

int main() {
    print_sample("monotonic", [] { return libc_ns(CLOCK_MONOTONIC); });
    print_sample("raw", [] { return libc_ns(CLOCK_MONOTONIC_RAW); });
    print_sample("steady", [] {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    });
    std::mutex mutex;
    std::condition_variable never;
    std::unique_lock<std::mutex> lock(mutex);
    const int64_t before = host_ns();
    never.wait_for(lock, std::chrono::milliseconds(50), [] { return false; });
    std::printf("waited %lld\n", static_cast<long long>(host_ns() - before));
    return 0;
}
