/**
 * @file micro_sort_compare.cpp
 * @brief Isolated quicksort / radix sort benchmark for RSS (PROTOCOL=3) and ASTRA (PROTOCOL=5).
 *
 * Run one algorithm per process (-a quicksort | radixsort) so the communicator byte counters
 * (cumulative since process start) and the timings describe that algorithm alone. Input is one
 * int64 key vector, reversed order, secret-shared Boolean, sorted ascending.
 *
 * Output: the [=SW] Overall line from party 0 (RSS total), the [=PROFILE] Online/Offline split
 * (printed by P1 under ASTRA), and per-party / per-phase byte counts.
 */
#include "orq.h"

using namespace orq::debug;
using namespace orq::service;
using namespace COMPILED_MPC_PROTOCOL_NAMESPACE;

int main(int argc, char** argv) {
    orq_init(argc, argv);
    auto n = runTime->getArg<size_t>("test-size", "r", 1 << 10);
    auto algo = runTime->getArg<std::string>("algorithm", "a", "quicksort");

    orq::Vector<int64_t> v(n);
    for (size_t i = 0; i < n; i++) {
        v[i] = (int64_t)(n - i);
    }

    single_cout("n = " << n << ", algorithm = " << algo);

    BSharedVector<int64_t> b = secret_share_b(v, 0);

    runTime->mark_statistics();
    stopwatch::profile_init();
    stopwatch::timepoint("Start");
    if (algo == "quicksort") {
        orq::operators::quicksort(b);
    } else if (algo == "radixsort") {
        orq::operators::radix_sort(b);
    } else {
        single_cout("unknown algorithm " << algo);
        return 1;
    }
    stopwatch::timepoint("Sort");
    stopwatch::profile_done();
    stopwatch::done();

    runTime->print_communicator_statistics();
    return 0;
}
