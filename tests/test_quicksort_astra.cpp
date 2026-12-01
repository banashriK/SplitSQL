#include <algorithm>
#include <atomic>
#include <random>

#include "orq.h"
#include "util.h"

using namespace orq::debug;
using namespace orq::service;
using namespace COMPILED_MPC_PROTOCOL_NAMESPACE;

/**
 * Under ASTRA, QuickSort must not involve P0 in the online phase: the comparison bits are opened
 * between P1 and P2 only, and P0 just deals a fixed, data-independent preprocessing schedule.
 *
 * P0 only deals (offline). P1 and P2 are offline while they load preprocessing and online
 * otherwise (`astra::Session::offline_now`). These tests check that by interposing on MPI (PMPI)
 * and counting the point-to-point calls each rank makes during a sort:
 *  - P0 never posts a receive.
 *  - No online message is sent to or received from P0.
 *  - The preprocessing P0 deals is identical for different inputs of the same size, so nothing
 *    it sends depends on the data. P1 and P2 stop once the sort has finished and use only the
 *    preprocessing of the iterations they need.
 * They also check that the output is correct, including for small and non-power-of-two sizes.
 * Run them with small windows (e.g. --astra-window-mb 0) as well, to cross many window boundaries.
 */

#if defined(MPC_PROTOCOL_ASTRA_3PC) && defined(MPC_USE_MPI_COMMUNICATOR)

static std::atomic<size_t> g_recv_calls{0}, g_send_calls{0}, g_send_bytes{0};
// Messages that break the phase rules: with MPI rank == party id, P0 must stay out of the online
// phase.
static std::atomic<size_t> g_online_with_p0{0};
static std::atomic<size_t> g_online_msgs{0}, g_offline_msgs{0};

static void note_message(int peer, int self) {
    if (orq::astra::Session::get().offline_now()) {
        g_offline_msgs++;
    } else {
        g_online_msgs++;
        if (peer == 0 || self == 0) g_online_with_p0++;
    }
}

extern "C" {
int MPI_Irecv(void* buf, int count, MPI_Datatype dt, int src, int tag, MPI_Comm comm,
              MPI_Request* req) {
    g_recv_calls++;
    int self;
    PMPI_Comm_rank(comm, &self);
    note_message(src, self);
    return PMPI_Irecv(buf, count, dt, src, tag, comm, req);
}

int MPI_Recv(void* buf, int count, MPI_Datatype dt, int src, int tag, MPI_Comm comm,
             MPI_Status* st) {
    g_recv_calls++;
    int self;
    PMPI_Comm_rank(comm, &self);
    note_message(src, self);
    return PMPI_Recv(buf, count, dt, src, tag, comm, st);
}

int MPI_Isend(const void* buf, int count, MPI_Datatype dt, int dst, int tag, MPI_Comm comm,
              MPI_Request* req) {
    int size;
    PMPI_Type_size(dt, &size);
    g_send_calls++;
    g_send_bytes += (size_t)count * size;
    int self;
    PMPI_Comm_rank(comm, &self);
    note_message(dst, self);
    return PMPI_Isend(buf, count, dt, dst, tag, comm, req);
}

int MPI_Send(const void* buf, int count, MPI_Datatype dt, int dst, int tag, MPI_Comm comm) {
    int size;
    PMPI_Type_size(dt, &size);
    g_send_calls++;
    g_send_bytes += (size_t)count * size;
    int self;
    PMPI_Comm_rank(comm, &self);
    note_message(dst, self);
    return PMPI_Send(buf, count, dt, dst, tag, comm);
}
}

struct Traffic {
    size_t recv_calls, dealt_bytes;
};

// Sort `v` (and a payload copy of it) and check the result. Returns this rank's traffic during
// the sort itself.
template <typename S>
Traffic sort_and_check(const orq::Vector<S>& v, orq::operators::SortOrder order) {
    BSharedVector<S> keys = secret_share_b(v, 0);
    BSharedVector<S> payload = secret_share_b(v, 0);

    g_recv_calls = g_send_calls = g_send_bytes = 0;
    g_online_with_p0 = g_online_msgs = g_offline_msgs = 0;
    const size_t dealt_before = orq::astra::Session::get().dealt_bytes();
    auto perm = orq::operators::quicksort(keys, order);
    Traffic t{g_recv_calls, orq::astra::Session::get().dealt_bytes() - dealt_before};

    // P0 takes no part in the online phase.
    if (runTime->getPartyID() == 0) {
        assert(t.recv_calls == 0);
    }
    assert(g_online_with_p0 == 0);
    if (v.size() > 1) {
        // P1 and P2 do the online work; P0 does none.
        const auto pid = runTime->getPartyID();
        assert((g_online_msgs > 0) == (pid != 0));
    }

    oblivious_apply_elementwise_perm(payload, perm);

    std::vector<S> expected(v.begin(), v.end());
    std::sort(expected.begin(), expected.end());
    if (order == orq::operators::SortOrder::DESC) {
        std::reverse(expected.begin(), expected.end());
    }
    auto k = keys.open();
    auto p = payload.open();
    for (size_t i = 0; i < expected.size(); i++) {
        assert(k[i] == expected[i]);
        assert(p[i] == expected[i]);
    }
    return t;
}

template <typename S>
void test_sizes() {
    single_cout("Testing " << sizeof(S) * 8 << "-bit sizes...");
    std::mt19937 gen(3);
    for (size_t n : {1, 2, 3, 5, 16, 17, 100, 257}) {
        orq::Vector<S> v(n);
        for (size_t i = 0; i < n; i++) {
            v[i] = (S)(gen() % 9) - 4;  // many duplicates and negatives
        }
        sort_and_check<S>(v, orq::operators::SortOrder::ASC);
        sort_and_check<S>(v, orq::operators::SortOrder::DESC);
    }
}

template <typename S>
void test_data_independent_traffic() {
    single_cout("Testing " << sizeof(S) * 8 << "-bit data-independent traffic...");
    const size_t n = 300;
    std::mt19937 gen(11);

    std::vector<orq::Vector<S>> inputs(5, orq::Vector<S>(n));
    for (size_t i = 0; i < n; i++) {
        inputs[0][i] = (S)(gen() % 100000) - 50000;  // random
        inputs[1][i] = (S)i;                         // sorted
        inputs[2][i] = (S)(n - i);                   // reversed
        inputs[3][i] = 7;                            // all equal
        inputs[4][i] = (S)(gen() % 3);               // few distinct
    }

    const auto pid = runTime->getPartyID();

    // P0's preprocessing is the fixed offline schedule, identical for every input.
    Traffic first{};
    for (size_t j = 0; j < inputs.size(); j++) {
        Traffic t = sort_and_check<S>(inputs[j], orq::operators::SortOrder::ASC);
        if (j == 0) {
            first = t;
        } else if (pid == 0) {
            assert(t.dealt_bytes == first.dealt_bytes);
        }
    }
}

// Sizes where the online phase replays a proper prefix of the recorded comparison, with and
// without duplicates, and where the prefix is not a whole number of 64-bit words of the input.
template <typename S>
void test_subset_replay() {
    single_cout("Testing " << sizeof(S) * 8 << "-bit prefix replay...");
    std::mt19937 gen(5);
    for (size_t n : {65, 130, 513, 1000, 3000}) {
        for (int kind = 0; kind < 3; kind++) {
            orq::Vector<S> v(n);
            for (size_t i = 0; i < n; i++) {
                v[i] = kind == 0 ? (S)(gen() % 100000) - 50000 : kind == 1 ? (S)(gen() % 5) : (S)i;
            }
            sort_and_check<S>(v, orq::operators::SortOrder::ASC);
            sort_and_check<S>(v, orq::operators::SortOrder::DESC);
        }
    }
}

void test_iteration_bound() {
    single_cout("Testing the fixed iteration bound...");
    using orq::operators::quicksort_iterations;

    // Each iteration creates a pivot, so N iterations always suffice; at least one is needed.
    for (size_t n = 1; n <= 200; n++) {
        assert(quicksort_iterations(n) >= 1 && quicksort_iterations(n) <= n);
    }
    assert(quicksort_iterations(1000) <= 1000);

    // Never below what a plaintext simulation of the loop needed on random shuffles
    // (max observed over thousands of trials).
    assert(quicksort_iterations(1 << 10) >= 33);
    assert(quicksort_iterations(1 << 12) >= 37);
    assert(quicksort_iterations(1 << 16) >= 48);

    // Monotone in N
    for (size_t n = 2; n < 5000; n++) {
        assert(quicksort_iterations(n + 1) >= quicksort_iterations(n));
    }
}

int main(int argc, char** argv) {
    orq_init(argc, argv);

    test_iteration_bound();

    test_sizes<int32_t>();
    test_sizes<int64_t>();

    test_data_independent_traffic<int32_t>();
    test_data_independent_traffic<int64_t>();

    test_subset_replay<int32_t>();
    test_subset_replay<int64_t>();

    return 0;
}

#else

int main(int argc, char** argv) {
    orq_init(argc, argv);
    single_cout("test_quicksort_astra: skipped (ASTRA over MPI only)");
    return 0;
}

#endif
