#pragma once

/**
 * @file lane.h
 * @brief Per-worker-thread state of the ASTRA preprocessing pipeline, and its configuration.
 *
 * Every worker thread has its own communicator, so it has its own preprocessing stream from P0:
 * a lane. Gates running on worker t deal into (P0) or take from (P1, P2) lane t. Operators that
 * run on the main thread use lane 0, whose worker is idle at that time.
 */

#include <array>
#include <cstdint>
#include <memory>
#include <string>

#include "core/communication/communicator.h"
#include "frame.h"
#include "prg.h"
#include "store.h"
#include "stream.h"

namespace orq::astra {

/**
 * @brief Command-line configuration (see `Session::configure`). Like ORQ's other options these
 * are written with one dash (`-astra-window-mb 64`); two dashes work too.
 *
 *  -astra-store      ram | disk          where online parties keep loaded preprocessing
 *  -astra-window-mb  N                   load preprocessing in windows of about N MB per online
 *                                        party; 0 = one window per operation; < 0 = a single
 *                                        window, i.e. the whole offline phase before the online
 *                                        phase (default 1024 for ram, -1 for disk)
 *  -astra-store-dir  PATH                directory for the disk store's segment files
 *  -astra-prefetch   0 | 1               load the next window while the current one runs online
 *                                        (NoCopy communicator only)
 *  -astra-and-arity  2 .. 6              inputs of one multi-input AND gate (default 4). A k-input
 *                                        gate needs 2^k - k - 1 correction vectors from P0 and
 *                                        replaces k - 1 binary ANDs; an AND tree over n inputs
 *                                        takes log_k(n) online rounds. Lower k: less offline
 *                                        traffic, more online rounds. Must match on all parties.
 */
struct Config {
    StoreKind store = StoreKind::RAM;
    long window_mb = 1024;
    std::string dir = ".";
    bool prefetch = false;
    int and_arity = 4;

    bool unbounded() const { return window_mb < 0; }
    size_t window_bytes() const {
        return unbounded() ? SIZE_MAX : static_cast<size_t>(window_mb) << 20;
    }
};

struct Lane {
    int id = 0;
    Communicator* comm = nullptr;
    GroupKeys keys;

    // ---- dealer (P0) ----
    std::unique_ptr<StreamWriter> to1, to2;
    uint64_t next_nonce = 0;

    // ---- online parties ----
    std::unique_ptr<StreamReader> from0;
    Store store;
    // Filled by a prefetch while the current window runs online.
    Store pending;
    uint64_t pending_next = 0;
};

/**
 * @brief Work an online party does on a frame while loading it, beyond expanding and receiving its
 * items: local computation and P1-P2 exchanges that are input independent (e.g. the ASTRA shuffle
 * re-masks P0's correction with a permutation P0 does not know). Runs in the offline phase, in the
 * order the frames were dealt, identically on P1 and P2.
 */
using LoadHook = void (*)(Frame& f, Lane& lane, int pid);

inline std::array<LoadHook, static_cast<size_t>(Kind::NUM_KINDS)>& load_hooks() {
    static std::array<LoadHook, static_cast<size_t>(Kind::NUM_KINDS)> hooks{};
    return hooks;
}

inline bool register_load_hook(Kind k, LoadHook h) {
    load_hooks()[static_cast<size_t>(k)] = h;
    return true;
}

}  // namespace orq::astra
