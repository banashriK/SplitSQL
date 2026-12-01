#pragma once

/**
 * @file comm_wait.h
 * @brief Diagnostic accounting of how long worker threads spend blocked in communicator calls.
 *
 * Only active when built with `-DPRINT_COMMUNICATOR_STATISTICS`; otherwise every hook compiles to
 * nothing. Each communicator call is timed with a steady clock and credited to a bucket
 * (kind, peer, phase):
 *   - kind: send / recv / exchange / multi (several peers in one call)
 *   - peer: absolute party ID of the other side (3 = more than one peer)
 *   - phase: the innermost "Offline" / "Online" profiling block the calling thread is in, or
 *     "none" if it is in neither (see `profile_start` / `profile_end` in stopwatch.h).
 * The numbers are thread-seconds summed over all worker threads.
 */

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

namespace orq::instrumentation::comm_wait {

enum Kind { SEND = 0, RECV = 1, EXCHANGE = 2, MULTI = 3, NUM_KINDS = 4 };
enum Phase { OFFLINE = 0, ONLINE = 1, NONE = 2, NUM_PHASES = 3 };
constexpr int NUM_PEERS = 4;  // parties 0..2, plus 3 = several peers

struct Bucket {
    std::atomic<uint64_t> ns{0};
    std::atomic<uint64_t> calls{0};
};

inline Bucket buckets[NUM_KINDS][NUM_PEERS][NUM_PHASES];

// Per-thread stack of the Offline/Online blocks the thread is inside.
inline thread_local std::vector<int> phase_stack;

// Phase of threads that are in no Offline/Online block. A protocol with a phase per party sets
// it (ASTRA: P0 always offline, P1/P2 online outside their preprocessing loads).
inline std::atomic<int> default_phase{NONE};

inline int current_phase() { return phase_stack.empty() ? default_phase.load() : phase_stack.back(); }

inline void enter_phase(const std::string& label) {
#ifdef PRINT_COMMUNICATOR_STATISTICS
    phase_stack.push_back(label == "Offline" ? OFFLINE : ONLINE);
#endif
}

inline void leave_phase() {
#ifdef PRINT_COMMUNICATOR_STATISTICS
    if (!phase_stack.empty()) {
        phase_stack.pop_back();
    }
#endif
}

/**
 * @brief RAII timer: credits the time between construction and destruction to a bucket.
 */
class Timer {
#ifdef PRINT_COMMUNICATOR_STATISTICS
    int kind_, peer_, phase_;
    std::chrono::steady_clock::time_point start_;

   public:
    Timer(int kind, int peer)
        : kind_(kind),
          peer_(peer < 0 || peer >= 3 ? 3 : peer),
          phase_(current_phase()),
          start_(std::chrono::steady_clock::now()) {}

    ~Timer() {
        auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now() - start_)
                      .count();
        auto& b = buckets[kind_][peer_][phase_];
        b.ns.fetch_add(static_cast<uint64_t>(ns), std::memory_order_relaxed);
        b.calls.fetch_add(1, std::memory_order_relaxed);
    }
#else
   public:
    Timer(int, int) {}
#endif
};

/**
 * @brief Print every non-empty bucket for this party, one line each.
 */
inline void print(int partyID) {
#ifdef PRINT_COMMUNICATOR_STATISTICS
    static const char* kinds[] = {"send", "recv", "exchange", "multi"};
    static const char* phases[] = {"Offline", "Online", "none"};
    for (int p = 0; p < NUM_PHASES; p++) {
        for (int k = 0; k < NUM_KINDS; k++) {
            for (int q = 0; q < NUM_PEERS; q++) {
                const auto& b = buckets[k][q][p];
                uint64_t calls = b.calls.load();
                if (calls == 0) {
                    continue;
                }
                std::cout << "[=WAIT] P" << partyID << " phase=" << phases[p]
                          << " kind=" << kinds[k] << " peer=" << (q == 3 ? "many" : "P" + std::to_string(q))
                          << " thread_sec=" << std::fixed << std::setprecision(3)
                          << b.ns.load() / 1e9 << " calls=" << calls << "\n";
            }
        }
    }
    std::cout << std::flush;
#endif
}

}  // namespace orq::instrumentation::comm_wait
