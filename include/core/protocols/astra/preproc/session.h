#pragma once

/**
 * @file session.h
 * @brief Schedules ASTRA's offline and online phases.
 *
 * P0 runs the program as the dealer: every gate writes one frame per online party to its lane's
 * stream, and P0 never waits for P1 or P2 (except to receive opened outputs). P1 and P2 run the
 * program online; every gate takes its frame from the lane's store.
 *
 * Preprocessing travels in windows. P0 ends a window at an operation boundary once it holds about
 * `--astra-window-mb` MB for one online party, by writing an END marker on every lane. When an online
 * party reaches the first operation of a window it has not loaded, it loads the whole window on
 * all lanes in parallel, synchronizes with the other online party, and only then continues. So
 * - a load is the online parties' offline phase: no online message is sent during it, and
 * - between loads the online parties only compute and exchange with each other.
 * With an unbounded window there is exactly one load, before the first operation: a fully
 * separate offline phase followed by a fully separate online phase.
 *
 * Operation ids come from `service::op_sequence`, which the runtime increments for every dispatched
 * operation. Operators that run outside the runtime's task system (on the main thread) call
 * `begin_main_op()`, and replayable regions (quicksort iterations) use `OpSection`, so the dealer
 * and the online parties number their operations identically.
 */

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#include "backend/common/task.h"
#include "core/protocols/protocol_factory.h"
#include "core/random/manager.h"
#include "lane.h"
#include "loader.h"
#include "profiling/comm_wait.h"
#include "profiling/stopwatch.h"

namespace orq::astra {

constexpr uint64_t LAST_WINDOW = UINT64_MAX;

/**
 * @brief True on threads that are currently loading preprocessing (offline work of P1/P2).
 */
inline thread_local bool t_loader_thread = false;

class Session {
   public:
    /**
     * @brief The process-wide session. Never destroyed: the runtime's destructor, which runs during
     * static destruction, still needs it.
     */
    static Session& get() {
        static Session* s = new Session();
        return *s;
    }

    // ------------------------------------------------------------------ setup

    /**
     * @brief Set up lane `wc.worker_id`. Called by every ASTRA protocol instance; the first call
     * for a worker does the work.
     */
    void init_lane(const WorkerConfig& wc, int pid, Communicator* comm,
                   random::RandomnessManager* rand) {
        std::lock_guard<std::mutex> lk(mu_);
        if (lanes_.empty()) {
            first_init(wc.num_workers, pid);
        }
        Lane& L = *lanes_.at(wc.worker_id);
        if (L.comm != nullptr) {
            return;
        }
        L.id = wc.worker_id;
        L.comm = comm;
        derive_keys(L, rand);
        if (pid == 0) {
            L.to1 = std::make_unique<StreamWriter>(comm, +1);
            L.to2 = std::make_unique<StreamWriter>(comm, +2);
        } else {
            L.from0 = std::make_unique<StreamReader>(comm, -pid);
            const std::string tag = "p" + std::to_string(pid) + "-l" + std::to_string(L.id);
            L.store.configure(cfg_.store, cfg_.dir, tag);
            L.pending.configure(StoreKind::RAM, cfg_.dir, tag + "-pf");
        }
    }

    int pid() const { return pid_; }
    int num_lanes() const { return static_cast<int>(lanes_.size()); }
    Lane& lane(int i) { return *lanes_.at(i); }
    const Config& config() const { return cfg_; }

    // ------------------------------------------------------------------ runtime hooks

    /**
     * @brief The runtime is about to dispatch operation `op` (main thread, workers idle).
     */
    void on_op_boundary(uint64_t op) {
        if (!phase_default_set_) {
            // Communicator waits outside any load are online waits on P1/P2, offline on P0. Set at
            // the first operation, so the runtime's setup (seed agreement) is in neither phase.
            phase_default_set_ = true;
            instrumentation::comm_wait::default_phase.store(
                pid_ == 0 ? instrumentation::comm_wait::OFFLINE : instrumentation::comm_wait::ONLINE);
        }
        if (pid_ == 0) {
            if (open_next_) {
                // The next window starts after the open, so the online parties do not wait for
                // preprocessing while P0 waits for them.
                open_next_ = false;
                emit_end(op + 1);
            } else if (frames_in_window_ > 0 &&
                       std::max(win_bytes_[1].load(), win_bytes_[2].load()) >= cfg_.window_bytes()) {
                emit_end(op);
            }
        } else {
            load_through(op);
        }
    }

    /**
     * @brief Shares are about to be opened. P0 will wait for P1, so it first hands over
     * everything it has dealt.
     */
    void on_before_open() {
        if (pid_ == 0) {
            open_next_ = true;
        }
    }

    void on_shutdown() {
        std::lock_guard<std::mutex> lk(shutdown_mu_);
        if (shut_down_ || lanes_.empty()) {
            return;
        }
        shut_down_ = true;
        // This runs from the runtime's destructor, usually during static destruction, when the
        // main thread's thread-local state (used by communicator instrumentation) is already gone.
        // Do the communication on a fresh thread.
        std::exception_ptr error;
        std::thread([&] {
            try {
                finish();
            } catch (...) {
                error = std::current_exception();
            }
        }).join();
        print_report();
        if (error) {
            try {
                std::rethrow_exception(error);
            } catch (const std::exception& e) {
                std::cerr << "ASTRA shutdown: " << e.what() << "\n";
            }
        }
    }

    /**
     * @brief Attribute every byte to a phase before the runtime prints its statistics: P0 only
     * ever deals (offline); P1 and P2 send in the offline phase only during loads.
     */
    void on_before_statistics() {
        if (!service::runTime) {
            return;
        }
        for (auto& w : service::runTime->workers) {
            auto* c = w.getCommunicator();
            if (c == nullptr) continue;
            const size_t total = c->getBytesSent();
            if (pid_ == 0) {
                w.phase_comm_sent_bytes["Offline"] = total;
                w.phase_comm_sent_bytes.erase("Online");
            } else {
                const size_t off = w.phase_comm_sent_bytes["Offline"];
                w.phase_comm_sent_bytes["Online"] = total >= off ? total - off : 0;
            }
        }
    }

    // ------------------------------------------------------------------ dealer accounting

    uint64_t next_nonce(Lane& L) { return L.next_nonce++; }

    /**
     * @brief Bytes P0 sent for one frame of kind `k`, per online party (for the report).
     */
    void note_sent(Kind k, size_t bytes_p1, size_t bytes_p2) {
        const auto i = static_cast<size_t>(k);
        sent_by_kind_[i][0] += bytes_p1;
        sent_by_kind_[i][1] += bytes_p2;
    }

    void note_dealt(size_t bytes_p1, size_t bytes_p2) {
        win_bytes_[1] += bytes_p1;
        win_bytes_[2] += bytes_p2;
        total_bytes_[1] += bytes_p1;
        total_bytes_[2] += bytes_p2;
        frames_in_window_++;
        frames_total_++;
    }

    // ------------------------------------------------------------------ online

    /**
     * @brief The frame of the current operation on lane `L` (online parties).
     */
    Frame take(Lane& L, Kind kind) {
        frames_taken_++;
        return L.store.take(service::op_sequence.load(), kind, L.id);
    }

    /**
     * @brief True while the online parties load preprocessing (their offline phase), on the
     * thread that does it. Always true on P0, which only deals.
     */
    bool offline_now() const { return pid_ == 0 || t_loader_thread || in_load_.load(); }

    /**
     * @brief Preprocessing bytes P0 has dealt so far, for both online parties together.
     */
    size_t dealt_bytes() const { return total_bytes_[1].load() + total_bytes_[2].load(); }

   private:
    Session() = default;

    void first_init(int n, int pid) {
        if (sodium_init() < 0) {
            throw std::runtime_error("ASTRA: libsodium initialization failed");
        }
        pid_ = pid;
        lanes_.clear();
        for (int i = 0; i < n; i++) {
            lanes_.push_back(std::make_unique<Lane>());
        }
        configure();

        service::protocol_hooks.op_boundary = [](uint64_t op) { get().on_op_boundary(op); };
        service::protocol_hooks.before_open = []() { get().on_before_open(); };
        service::protocol_hooks.before_statistics = []() { get().on_before_statistics(); };
        service::protocol_hooks.shutdown = [](const void* rt) {
            if (service::runTime && rt == service::runTime.get()) get().on_shutdown();
        };
    }

    /**
     * @brief A command-line option, written `-name value` like ORQ's other options (or
     * `--name value`).
     */
    template <typename T>
    static T option(const std::string& name, T fallback) {
        // cryptoTools' parser strips one leading dash, so `--name` is stored as `-name`.
        return service::runTime->getArg<T>(name, "-" + name, fallback);
    }

    void configure() {
        if (!service::runTime) {
            return;
        }
        auto store = option<std::string>("astra-store", "ram");
        if (store == "ram") {
            cfg_.store = StoreKind::RAM;
        } else if (store == "disk") {
            cfg_.store = StoreKind::DISK;
        } else {
            throw std::invalid_argument("--astra-store must be ram or disk, got " + store);
        }
        cfg_.window_mb = option<long>("astra-window-mb", cfg_.store == StoreKind::DISK ? -1 : 1024);
        cfg_.dir = option<std::string>("astra-store-dir", ".");
        cfg_.prefetch = option<int>("astra-prefetch", 0) != 0;
        cfg_.and_arity = option<int>("astra-and-arity", 4);
        if (cfg_.and_arity < 2 || cfg_.and_arity > 6) {
            throw std::invalid_argument("--astra-and-arity must be between 2 and 6, got " +
                                        std::to_string(cfg_.and_arity));
        }
#ifndef MPC_USE_NO_COPY_COMMUNICATOR
        if (cfg_.prefetch) {
            if (pid_ == 0) {
                std::cerr << "ASTRA: --astra-prefetch needs the NoCopy communicator; disabled\n";
            }
            cfg_.prefetch = false;
        }
#endif
        if (cfg_.prefetch && cfg_.store != StoreKind::RAM) {
            if (pid_ == 0) {
                std::cerr << "ASTRA: --astra-prefetch works with --astra-store ram only; disabled\n";
            }
            cfg_.prefetch = false;
        }
    }

    static void draw_key(Lane& L, std::shared_ptr<random::CommonPRG> prg, Group g) {
        auto& k = L.keys.key[static_cast<size_t>(g)];
        prg->getNext(std::span<unsigned char>(k.data(), k.size()));
        L.keys.have[static_cast<size_t>(g)] = true;
    }

    void derive_keys(Lane& L, random::RandomnessManager* rand) {
        auto& m = rand->commonPRGManager;
        const std::set<int> all{0, 1, 2};
        if (pid_ == 0) {
            draw_key(L, m->get(+1), Group::P01);
            draw_key(L, m->get(+2), Group::P02);
            draw_key(L, m->get(all), Group::P012);
        } else if (pid_ == 1) {
            draw_key(L, m->get(-1), Group::P01);
            draw_key(L, m->get(all), Group::P012);
            draw_key(L, m->get(+1), Group::P12);
        } else {
            draw_key(L, m->get(-2), Group::P02);
            draw_key(L, m->get(all), Group::P012);
            draw_key(L, m->get(-1), Group::P12);
        }
    }

    /**
     * @brief End of the program: P0 closes the last window; P1 and P2 read past whatever P0 sent
     * after the last window they loaded, so P0's last sends complete before either side closes its
     * connections.
     */
    void finish() {
        if (pid_ == 0) {
            emit_end(LAST_WINDOW);
            return;
        }
        join_prefetch();
        if (next_start_ != LAST_WINDOW) {
            run_on_lanes([&](Lane& L) {
                Store scratch;
                uint64_t next = L.pending_next;
                while (next != LAST_WINDOW) {
                    next = read_window(L, pid_, LAST_WINDOW, scratch);
                }
            });
        }
        for (auto& L : lanes_) {
            L->store.clear();
            L->pending.clear();
        }
    }

    // ---- dealer ----

    void emit_end(uint64_t next_start) {
        FrameHeader h{};
        h.magic = FRAME_MAGIC;
        h.kind = static_cast<uint16_t>(Kind::END);
        h.op = next_start;
        for (auto& L : lanes_) {
            L->to1->put_value(h);
            L->to2->put_value(h);
            L->to1->flush();
            L->to2->flush();
        }
        const size_t w = std::max(win_bytes_[1].load(), win_bytes_[2].load());
        largest_window_ = std::max(largest_window_, w);
        if (!cfg_.unbounded() && cfg_.window_mb > 0 && w > 2 * cfg_.window_bytes() &&
            !warned_oversize_) {
            warned_oversize_ = true;
            std::cerr << "ASTRA: a window holds " << (w >> 20) << " MB, more than twice "
                      << "--astra-window-mb, because a single operation needs that much "
                      << "preprocessing (op " << Store::op_string(next_start) << ")\n";
        }
        win_bytes_[1] = 0;
        win_bytes_[2] = 0;
        frames_in_window_ = 0;
        if (next_start != LAST_WINDOW || w > 0) {
            windows_++;
        }
    }

    // ---- online parties ----

    template <typename F>
    void run_on_lanes(F&& fn) {
        const int n = num_lanes();
        std::vector<std::exception_ptr> errors(n);
        std::vector<std::thread> threads;
        auto body = [&](int i) {
            t_loader_thread = true;
            instrumentation::comm_wait::enter_phase("Offline");
            try {
                fn(*lanes_[i]);
            } catch (...) {
                errors[i] = std::current_exception();
            }
            instrumentation::comm_wait::leave_phase();
            t_loader_thread = false;
        };
        for (int i = 1; i < n; i++) {
            threads.emplace_back(body, i);
        }
        body(0);
        for (auto& t : threads) {
            t.join();
        }
        for (auto& e : errors) {
            if (e) std::rethrow_exception(e);
        }
    }

    void load_through(uint64_t op) {
        if (op < next_start_) {
            return;
        }
        const auto t0 = std::chrono::steady_clock::now();
        orq::benchmarking::stopwatch::profile_start("Offline");
        in_load_ = true;

        // The previous operations have finished on every worker: their unused frames are dead.
        for (auto& L : lanes_) {
            L->store.drop_before(op);
        }

        // A prefetched window sits in `pending` until its load hooks have run; windows read after
        // it in this call go there too, to stay behind it.
        bool via_pending = false;
        std::vector<uint64_t> next(num_lanes(), 0);
        while (op >= next_start_) {
            if (prefetching_) {
                join_prefetch();
                via_pending = true;
                for (auto& L : lanes_) {
                    next[L->id] = L->pending_next;
                }
            } else {
                run_on_lanes([&](Lane& L) {
                    next[L.id] = read_window(L, pid_, op, via_pending ? L.pending : L.store);
                });
            }
            for (int i = 1; i < num_lanes(); i++) {
                if (next[i] != next[0]) {
                    throw std::runtime_error("ASTRA: lanes disagree on the end of a window");
                }
            }
            next_start_ = next[0];
            windows_++;
        }
        for (auto& L : lanes_) {
            L->pending_next = next_start_;
        }

        // Both parties have read the whole window, so P0's stream is no longer needed and the
        // load hooks can talk P1 <-> P2 (see `read_window`).
        ready_barrier();
        run_on_lanes([&](Lane& L) {
            run_load_hooks(L, pid_, via_pending ? L.pending : L.store);
            if (via_pending) {
                L.store.splice(L.pending);
            }
        });

        size_t held = 0;
        for (auto& L : lanes_) held += L->store.bytes();
        peak_store_ = std::max(peak_store_, held);

        in_load_ = false;
        orq::benchmarking::stopwatch::profile_end("Offline");
        load_seconds_ +=
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

        if (cfg_.prefetch && next_start_ != LAST_WINDOW) {
            start_prefetch();
        }
    }

    /**
     * @brief P1 and P2 confirm they loaded the same window and start the online segment together,
     * so neither one's online clock includes the other's loading time.
     */
    void ready_barrier() {
        Vector<int64_t> mine(1), theirs(1);
        mine[0] = static_cast<int64_t>(next_start_);
        lanes_[0]->comm->exchangeShares(mine, theirs, pid_);
        if (theirs[0] != mine[0]) {
            throw std::runtime_error("ASTRA: P1 and P2 loaded different preprocessing windows");
        }
    }

    /**
     * @brief Read the next window on every lane in the background, into `pending`.
     *
     * The online phase runs meanwhile, and code outside the protocol may receive a message of its
     * own from P0 on a lane's communicator (in practice lane 0, `runTime->comm0()`), e.g. a test
     * comparing an opened value with P0's. The prefetch reads in shared mode, so it leaves such a
     * message to its receiver instead of taking its bytes (see `StreamReader::set_shared`).
     */
    void start_prefetch() {
        prefetching_ = true;
        const uint64_t from = next_start_;
        prefetch_errors_.assign(num_lanes(), nullptr);
        for (int i = 0; i < num_lanes(); i++) {
            prefetch_threads_.emplace_back([this, i, from] {
                t_loader_thread = true;
                instrumentation::comm_wait::enter_phase("Offline");
                Lane& L = *lanes_[i];
                try {
                    L.from0->set_shared(true);
                    L.pending_next = read_window(L, pid_, from, L.pending);
                } catch (...) {
                    prefetch_errors_[i] = std::current_exception();
                }
                L.from0->set_shared(false);
                instrumentation::comm_wait::leave_phase();
            });
        }
    }

    void join_prefetch() {
        if (!prefetching_) {
            return;
        }
        for (auto& t : prefetch_threads_) {
            t.join();
        }
        prefetch_threads_.clear();
        prefetching_ = false;
        for (auto& e : prefetch_errors_) {
            if (e) std::rethrow_exception(e);
        }
    }

    // ---- report ----

    void print_report() {
        std::ostringstream r;
        const char* store = cfg_.store == StoreKind::RAM ? "ram" : "disk";
        std::string window =
            cfg_.unbounded() ? std::string("unbounded") : std::to_string(cfg_.window_mb) + " MB";
        r << "[=ASTRA] P" << pid_ << " store=" << store << " window=" << window
          << " prefetch=" << (cfg_.prefetch ? 1 : 0) << " lanes=" << num_lanes() << "\n";
        if (pid_ == 0) {
            r << "[=ASTRA] P0 dealt " << frames_total_ << " frames in " << windows_
              << " windows; preprocessing for P1 " << total_bytes_[1] << " B, for P2 "
              << total_bytes_[2] << " B; largest window " << largest_window_ << " B\n";
            r << "[=ASTRA] P0 sent by gate (to P1 / to P2, MB):";
            for (size_t k = 1; k < static_cast<size_t>(Kind::NUM_KINDS); k++) {
                const size_t a = sent_by_kind_[k][0], b = sent_by_kind_[k][1];
                if (a + b == 0) continue;
                r << " " << kind_name(static_cast<Kind>(k)) << " " << std::fixed
                  << std::setprecision(1) << a / 1048576.0 << "/" << b / 1048576.0;
            }
            r << "\n";
        } else {
            size_t received = 0;
            for (auto& L : lanes_) received += L->from0->bytes_received();
            r << "[=ASTRA] P" << pid_ << " loaded " << windows_ << " windows in " << std::fixed
              << std::setprecision(6) << load_seconds_ << " s; received " << received
              << " B from P0; peak store " << peak_store_ << " B; frames used " << frames_taken_
              << "\n";
        }
        std::cout << r.str() << std::flush;
    }

    std::mutex mu_;
    std::mutex shutdown_mu_;
    bool shut_down_ = false;
    int pid_ = -1;
    Config cfg_;
    std::vector<std::unique_ptr<Lane>> lanes_;

    // dealer
    bool open_next_ = false;
    bool phase_default_set_ = false;
    std::atomic<size_t> win_bytes_[3] = {0, 0, 0};
    std::atomic<size_t> total_bytes_[3] = {0, 0, 0};
    std::atomic<size_t> sent_by_kind_[static_cast<size_t>(Kind::NUM_KINDS)][2] = {};
    std::atomic<size_t> frames_in_window_{0};
    std::atomic<size_t> frames_total_{0};
    size_t largest_window_ = 0;
    bool warned_oversize_ = false;

    // online parties
    uint64_t next_start_ = 0;
    std::atomic<bool> in_load_{false};
    bool prefetching_ = false;
    std::vector<std::thread> prefetch_threads_;
    std::vector<std::exception_ptr> prefetch_errors_;
    std::atomic<size_t> frames_taken_{0};
    size_t peak_store_ = 0;

    // both
    size_t windows_ = 0;
    double load_seconds_ = 0;
};

/**
 * @brief Start an operation that runs on the main thread outside the runtime's task system
 * (operators that talk through `runTime->comm0()`). It gets its own operation id, like a
 * dispatched operation, and may start a window. Its frames use lane 0.
 */
inline uint64_t begin_main_op() {
    uint64_t op = service::op_sequence.fetch_add(1) + 1;
    if (service::protocol_hooks.op_boundary) {
        service::protocol_hooks.op_boundary(op);
    }
    return op;
}

/**
 * @brief A region of `slots` replayable steps with fixed operation ids.
 *
 * The dealer always runs every step; the online parties may stop early (quicksort finishes when
 * every element is a pivot). Step i's operations are numbered from `(base + i) << 32`, and after
 * the region the counter continues from `(base + slots) << 32` on every party, so the dealer and
 * the online parties agree on all later operation ids.
 */
class OpSection {
   public:
    explicit OpSection(size_t slots)
        : base_((service::op_sequence.load() >> 32) + 1), slots_(slots) {}
    OpSection(const OpSection&) = delete;
    OpSection& operator=(const OpSection&) = delete;

    void enter(size_t i) {
        if (i >= slots_) {
            throw std::logic_error("OpSection: step out of range");
        }
        service::op_sequence.store((base_ + i) << 32);
    }

    ~OpSection() { service::op_sequence.store((base_ + slots_) << 32); }

   private:
    uint64_t base_;
    size_t slots_;
};

}  // namespace orq::astra
