/**
 * @file micro_ppa_rank_sort.cpp
 * @brief Cost comparison: existing quicksort, existing radixsort, vs. the experimental PPA +
 * Boolean-to-arithmetic rank sort (ppa_rank_sort.h), under ASTRA.
 *
 * ppa_rank_sort is O(n^2) comparisons, so unlike micro_sorting.cpp (which defaults to
 * 2^20 rows) this defaults to a small n -- override with -r for a different size, but keep
 * it modest.
 *
 * Each algorithm is measured on its own: the byte counters are reset after its input has been
 * shared, and its wall clock ([=SW]), online/offline split ([=PROFILE], printed by P1 under
 * ASTRA) and bytes sent are printed right after it, so `-a all` reports every algorithm alone.
 */
#include "orq.h"

using namespace orq::debug;
using namespace orq::service;
using namespace COMPILED_MPC_PROTOCOL_NAMESPACE;

#ifdef MPC_PROTOCOL_ASTRA_3PC
#include "core/operators/ppa_rank_sort.h"
#endif

/**
 * @brief Measure one sort whose input is already shared.
 */
template <typename F>
void measure(const std::string& name, F&& run) {
    runTime->reset_communicator_bytes();
    runTime->mark_statistics();
    stopwatch::profile_init();
    stopwatch::timepoint("Start");
    run();
    stopwatch::timepoint(name);
    stopwatch::profile_done();
    stopwatch::done();
    runTime->print_statistics();
    runTime->print_communicator_statistics();
}

int main(int argc, char** argv) {
    orq_init(argc, argv);
    auto test_size = runTime->getArg<size_t>("test-size", "r", 1 << 6);
    // Which algorithm to run: "quicksort" | "radixsort" | "ppa" | "all" (all three in one
    // process, each measured on its own).
    auto algo = runTime->getArg<std::string>("algorithm", "a", "all");

    orq::Vector<int64_t> v(test_size);
    for (size_t i = 0; i < test_size; i++) {
        v[i] = (int64_t)(test_size - i);
    }

    single_cout("n = " << test_size << ", algorithm = " << algo);

    if (algo == "quicksort" || algo == "all") {
        BSharedVector<int64_t> b = secret_share_b(v, 0);
        measure("Quicksort", [&] { orq::operators::quicksort(b); });
    }

    if (algo == "radixsort" || algo == "all") {
        BSharedVector<int64_t> b = secret_share_b(v, 0);
        measure("Radixsort", [&] { orq::operators::radix_sort(b); });
    }

#ifdef MPC_PROTOCOL_ASTRA_3PC
    if (algo == "ppa" || algo == "all") {
        ASharedVector<int64_t> a = secret_share_a(v, 0);
        measure("PPA rank sort", [&] { orq::operators::ppa_rank_sort(a); });
    }
#else
    if (algo == "ppa") single_cout("ppa_rank_sort is ASTRA-only; skipping under this protocol.");
#endif

    return 0;
}
