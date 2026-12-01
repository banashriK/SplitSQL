#pragma once

#include <chrono>
#include <fstream>
#include <iomanip>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "debug/orq_debug.h"

#define LABEL_WIDTH 16
#define STOPWATCH_PREC 6

#include "profiling/comm_wait.h"
#include "profiling/output.h"
#include "backend/common/runtime.h"

namespace orq::service {
void comm_phase_start_if_present(const std::string &label);
void comm_phase_end_if_present(const std::string &label);
}

namespace orq::benchmarking::stopwatch {

using sec = std::chrono::duration<float, std::chrono::seconds::period>;

int partyID = 0;

std::chrono::steady_clock::time_point _tp_first;

// profiling
static std::map<std::string, double> stopwatch_times;
static std::map<std::string, double> profile_times;
static std::map<std::string, double> preproc_times;
static std::map<std::string, double> comm_times;
static std::map<std::string, double> profile_blocks;

static std::chrono::steady_clock::time_point profile_last;
static std::chrono::steady_clock::time_point preproc_last;

static std::map<std::string, std::chrono::steady_clock::time_point> profile_starts;

static std::mutex profile_mutex;

/**
 * Online/Offline accounting. Only the Offline blocks are timed; Online is whatever is left of the
 * total. It is measured on a single party: under ASTRA that must be an online party, because P0
 * does no online work and its clock says nothing about the online runtime.
 */
#ifdef MPC_PROTOCOL_ASTRA_3PC
constexpr int phase_party = 1;
#else
constexpr int phase_party = 0;
#endif

static std::vector<std::string> phase_stack;
static std::chrono::steady_clock::time_point phase_last;
static double offline_time = 0.0;
static bool phase_seen = false;

static inline bool is_phase_label(const std::string& label) {
    return label == "Online" || label == "Offline";
}

/**
 * Credit the time since the last transition to Offline if Offline is the innermost block (so an
 * Online block nested inside an Offline one is not counted as offline). Caller holds the lock.
 */
static void phase_transition_locked() {
    auto now = std::chrono::steady_clock::now();
    if (!phase_stack.empty() && phase_stack.back() == "Offline") {
        offline_time += std::chrono::duration<double>(now - phase_last).count();
    }
    phase_last = now;
}

/**
 * @brief Validate that labels do not contain quotation marks (single and double).
 *
 * @param label The string label to validate.
 */
static inline void _validate_label_no_quotes(const std::string& label) {
    if ((label.find('"') != std::string::npos) || (label.find("'") != std::string::npos)) {
        throw std::invalid_argument(
            "Stopwatch label contains a double quote (\") which is not allowed.");
    }
}

/**
 * @brief Mark a timepoint with the given label and output the elapsed time on
 * Party 0. If this is the first time `timepoint` has been called, just print
 * the label, and start the clock. Otherwise, outut the time since the last
 * timepoint.
 *
 * @param label
 */
void timepoint(std::string label) {
    _validate_label_no_quotes(label);
    static std::chrono::steady_clock::time_point then, now;
    static bool first_time = true;

    if (partyID != 0) {
        // The online/offline split is printed by `phase_party` (P1 under ASTRA) from _tp_first:
        // start its clock at the first timepoint as party 0 does, so that the split covers the
        // same region (and is defined even without `profile_init`).
        if (first_time && partyID == phase_party) {
            _tp_first = std::chrono::steady_clock::now();
        }
        first_time = false;
        return;
    }

    if (first_time) {
        _tp_first = then = now = std::chrono::steady_clock::now();
        std::cout << "[=SW]  " << std::setw(LABEL_WIDTH) << label << "\n";
        first_time = false;
        return;
    }

    now = std::chrono::steady_clock::now();
    auto elapsed = std::chrono::duration_cast<sec>(now - then).count();
    std::cout << "[ SW]  " << std::setw(LABEL_WIDTH) << std::right << label << " "
              << std::setprecision(STOPWATCH_PREC) << std::setw(STOPWATCH_PREC + 4) << std::left
              << elapsed << " sec\n";
    stopwatch_times[label] = elapsed;
    then = now;
};

/**
 * @brief Get the elapsed time without printing. Still registers intervals in
 * the manner of `timepoint`. This means that interleaved calls to `timepoint`
 * and `get_elapsed` will return the time elapsed since either was last called.
 *
 * @return float
 */
double get_elapsed() {
    static std::chrono::steady_clock::time_point then, now;
    static bool first_time = true;

    if (partyID != 0) {
        // See `timepoint`.
        if (first_time && partyID == phase_party) {
            _tp_first = std::chrono::steady_clock::now();
        }
        first_time = false;
        return 0;
    }

    if (first_time) {
        _tp_first = then = now = std::chrono::steady_clock::now();
        first_time = false;
        return 0.0f;
    }

    now = std::chrono::steady_clock::now();
    auto elapsed = std::chrono::duration_cast<sec>(now - then).count();
    then = now;
    return elapsed;
};

/**
 * @brief Write aggregated profile results to `.experiment.json`.
 * Includes both stopwatch timing results and general benchmark outputs.
 */
void to_json() {
    if (partyID != 0) {
        return;
    }

    std::ofstream out(".experiment.json", std::ios::out | std::ios::trunc);
    if (!out.good()) {
        throw std::runtime_error("Failed to open .experiment.json to write stopwatch results.");
    }

    out << "{";
    bool first = true;

    // Write stopwatch times
    for (const auto& kv : stopwatch_times) {
        if (!first) out << ",";
        first = false;
        out << "\"" << kv.first << "\":" << std::fixed << std::setprecision(STOPWATCH_PREC)
            << kv.second;
    }

    // Write general outputs (from output.cpp)
    orq::benchmarking::write_outputs_to_json(out, first);

    out << "}";
    out.close();  // Explicitly close to ensure data is flushed
}

/**
 * @brief Output the time elapsed since the _first_ call to `timepoint` or
 * `get_elapsed`. This is useful to call at the end of a program to see how long
 * the entire execution takes.
 *
 * `done` can be called multiple times; it will always output the elapsed time
 * since the same initial timepoint.
 *
 */
void done() {
    if (partyID != 0) {
        return;
    }

    auto now = std::chrono::steady_clock::now();
    auto elapsed = std::chrono::duration_cast<sec>(now - _tp_first).count();
    std::cout << "[=SW]  " << std::setw(LABEL_WIDTH) << std::right << "Overall" << " "
              << std::setprecision(STOPWATCH_PREC) << std::setw(STOPWATCH_PREC + 4) << std::left
              << elapsed << " sec\n";

    // Add Overall time to stopwatch_times for JSON output
    stopwatch_times["Overall"] = elapsed;

    to_json();
}

/**
 * @brief Initialized the profiler.
 *
 * ORQ provides a primitive profiling utility based on the stopwatch which
 * simply aggregates elapsed times registered under each label. The profiler
 * should not be used when high-accuracy measurements are needed, but it is
 * sufficient for simple tests and benchmarks.
 */
void profile_init() {
    std::lock_guard<std::mutex> lock(profile_mutex);
    profile_times.clear();
    preproc_times.clear();
    comm_times.clear();
    profile_blocks.clear();
    profile_last = std::chrono::steady_clock::now();
    preproc_last = std::chrono::steady_clock::now();
    profile_starts.clear();
    phase_stack.clear();
    offline_time = 0.0;
    phase_seen = false;
    _tp_first = std::chrono::steady_clock::now();
}

/**
 * @brief Register a profile timepoint under `label`. Semantics are similar to
 * `timepoint`, but nothing is printed.
 *
 * @param label
 */
void profile_timepoint(std::string label) {
    _validate_label_no_quotes(label);
    auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(profile_mutex);
    auto elapsed = std::chrono::duration_cast<sec>(now - profile_last).count();
    profile_times[label] += elapsed;
    profile_last = now;
}

/**
 * @brief Register a preprocessing timepoint with an optional label. If no label
 * is provided, update the last timepoint but do not measure the elapsed time.
 * If a label is provided, measure the elapsed time for both this label and the
 * special `PREPROCESSING` symbol.
 *
 * @param label
 */
void profile_preprocessing(std::optional<std::string> label = {}) {
    auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(profile_mutex);
    auto elapsed = std::chrono::duration_cast<sec>(now - preproc_last).count();

    if (label) {
        _validate_label_no_quotes(*label);
        // for convenient bookkeeping.
        profile_times["PREPROCESSING"] += elapsed;
        preproc_times[*label] += elapsed;
    }

    preproc_last = now;
}

/**
 * @brief Begin timing a labeled block. Call `profile_end(label)` to record
 * the elapsed time under the same `label` in `profile_times`.
 */
void profile_start(const std::string &label) {
    orq::service::comm_phase_start_if_present(label);
    if (is_phase_label(label)) {
        orq::instrumentation::comm_wait::enter_phase(label);
        if (partyID != phase_party) return;
        std::lock_guard<std::mutex> lock(profile_mutex);
        phase_transition_locked();
        phase_stack.push_back(label);
        phase_seen = true;
        return;
    }
    if (partyID != 0) return;
    std::lock_guard<std::mutex> lock(profile_mutex);
    profile_starts[label] = std::chrono::steady_clock::now();
}

/**
 * @brief End timing a previously started block and accumulate its duration
 * under `label` in `profile_blocks` (separate from `profile_times`).
 */
void profile_end(const std::string &label) {
    orq::service::comm_phase_end_if_present(label);
    if (is_phase_label(label)) {
        orq::instrumentation::comm_wait::leave_phase();
        if (partyID != phase_party) return;
        std::lock_guard<std::mutex> lock(profile_mutex);
        if (!phase_stack.empty() && phase_stack.back() == label) {
            phase_transition_locked();
            phase_stack.pop_back();
        }
        return;
    }
    if (partyID != 0) return;
    std::lock_guard<std::mutex> lock(profile_mutex);
    auto it = profile_starts.find(label);
    if (it == profile_starts.end()) return;
    auto now = std::chrono::steady_clock::now();
    auto elapsed = std::chrono::duration_cast<sec>(now - it->second).count();
    profile_blocks[label] += elapsed;
    profile_starts.erase(it);
}

/**
 * @brief Register a given interval for the given communication category. This
 * function behaves differently due to architectural differences in measuring
 * compute versus communication, but (TODO) should probably be updated.
 *
 * @param label
 * @param t time in seconds
 */
void profile_comm(std::string label, double t) {
    std::lock_guard<std::mutex> lock(profile_mutex);
    comm_times[label] += t;
}

/**
 * @brief Print the online/offline split. Offline is the time spent in Offline blocks; Online is the
 * total time since profiling started minus Offline. Printed by `phase_party` only.
 */
void print_phase_times() {
    // Under ASTRA the split is always printed: when every window was loaded before profiling
    // started, no Offline block falls in the profiled region and all of it is online time.
    if (partyID != phase_party || (!phase_seen && phase_party == 0)) {
        return;
    }
    double offline, total;
    {
        std::lock_guard<std::mutex> lock(profile_mutex);
        phase_transition_locked();
        offline = offline_time;
        total = std::chrono::duration<double>(phase_last - _tp_first).count();
    }
    for (auto& [label, time] : {std::pair<const char*, double>{"Online", total - offline},
                                std::pair<const char*, double>{"Offline", offline}}) {
        std::cout << "[=PROFILE] " << std::setw(LABEL_WIDTH) << std::right << label << " "
                  << std::setprecision(STOPWATCH_PREC) << std::setw(STOPWATCH_PREC + 4) << std::left
                  << time << " sec\n";
    }
}

/**
 * @brief Complete profiling and output a profiling report. Prints each category
 * of aggregated times and separates out preprocessing. Also prints out a
 * breakdown of offline versus online time.
 *
 */
void profile_done() {
    orq::instrumentation::comm_wait::print(partyID);
    if (phase_party != 0) {
        print_phase_times();
    }
    if (partyID != 0) {
        return;
    }

    double total = 0.0;

    bool print_online = false;

    for (auto& [label, time] : preproc_times) {
        std::cout << "[=PREPROC] " << std::setw(LABEL_WIDTH) << std::right << label << " "
                  << std::setprecision(STOPWATCH_PREC) << std::setw(STOPWATCH_PREC + 4) << std::left
                  << time << " sec\n";
    }

    for (auto& [label, time] : profile_times) {
        if (label == "PREPROCESSING") {
            print_online = true;
            continue;
        }
        std::cout << "[=PROFILE] " << std::setw(LABEL_WIDTH) << std::right << label << " "
                  << std::setprecision(STOPWATCH_PREC) << std::setw(STOPWATCH_PREC + 4) << std::left
                  << time << " sec\n";
        total += time;
    }

    // Print block times from profile_start/profile_end
    for (auto& [label, time] : profile_blocks) {
        std::cout << "[=PROFILE] " << std::setw(LABEL_WIDTH) << std::right << label << " "
                  << std::setprecision(STOPWATCH_PREC) << std::setw(STOPWATCH_PREC + 4) << std::left
                  << time << " sec\n";
    }

    if (phase_party == 0) {
        print_phase_times();
    }

    if (print_online) {
        // Print the total online time
        std::cout << "[=PROFILE] " << std::setw(LABEL_WIDTH) << std::right << "TotalOnline "
                  << std::setprecision(STOPWATCH_PREC) << std::setw(STOPWATCH_PREC + 4) << std::left
                  << total - profile_times["PREPROCESSING"] << " sec\n";
    }

    for (auto& [label, time] : comm_times) {
        std::cout << "[=COMM] " << std::setw(LABEL_WIDTH) << std::right << label << " "
                  << std::setprecision(STOPWATCH_PREC) << std::setw(STOPWATCH_PREC + 4) << std::left
                  << time << " sec\n";
    }
}
}  // namespace orq::benchmarking::stopwatch
