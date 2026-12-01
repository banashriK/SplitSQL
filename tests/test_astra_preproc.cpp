#include <algorithm>

#include "orq.h"

using namespace orq::debug;
using namespace orq::service;
using namespace COMPILED_MPC_PROTOCOL_NAMESPACE;

/**
 * Tests of the ASTRA preprocessing pipeline (core/protocols/astra/preproc). Run them with several
 * window sizes and thread counts, e.g.
 *
 *     startmpc -n 3 ./test_astra_preproc -t 4 -astra-window-mb 0
 *     startmpc -n 3 ./test_astra_preproc -t 4 -astra-window-mb 1
 *     startmpc -n 3 ./test_astra_preproc -t 1 -astra-window-mb -1
 *     startmpc -n 3 ./test_astra_preproc -t 4 -astra-store disk -astra-window-mb 1
 *     startmpc -n 3 ./test_astra_preproc -t 4 -astra-prefetch 1 -astra-window-mb 1
 *
 * - A frame with a load hook (the shuffle) followed by much more preprocessing than the socket
 *   buffers hold. This used to deadlock: the online party that reached the hooked frame first
 *   stopped reading P0's stream to wait for the other one, whose copy of the frame was still queued
 *   behind P0's blocked sends.
 * - P1 and P2 hold no preprocessing of an operation once it has run: every frame is freed once
 *   consumed, including the frames of workers that had nothing to do in an operation.
 * - Results of arithmetic and Boolean gates after a table shuffle match the plaintext.
 */

#ifdef MPC_PROTOCOL_ASTRA_3PC

static const size_t N = 1 << 18;

/**
 * @brief Once an operation has run, P1 and P2 hold no preprocessing of it or of any earlier
 * operation: every frame is freed when consumed. (Frames of later operations may already be
 * stored: a window extends over the following operations that need no preprocessing, and larger
 * windows hold many operations.)
 */
static void check_freed(const char *after) {
    if (runTime->getPartyID() == 0) {
        return;
    }
    auto &s = orq::astra::Session::get();
    const uint64_t done = orq::service::op_sequence.load();
    for (int i = 0; i < s.num_lanes(); i++) {
        const uint64_t next = s.lane(i).store.next_op();
        if (next <= done) {
            std::cerr << "P" << runTime->getPartyID() << " lane " << i << ": preprocessing of op "
                      << orq::astra::Store::op_string(next) << " still held after " << after
                      << " (last op " << orq::astra::Store::op_string(done) << ")" << std::endl;
        }
        assert(next > done);
    }
}

void test_shuffle_then_deal() {
    single_cout_nonl("Shuffle, then " << (N * 8 * 24 >> 20) << " MB of AND preprocessing... ");

    // a: random (P0's is the input); b = 3a + 1 row by row, so a shuffle that moved the columns differently would
    // break the relation.
    orq::Vector<int64_t> a(N), b(N);
    runTime->populateLocalRandom(a);
    for (size_t i = 0; i < N; i++) {
        b[i] = 3 * a[i] + 1;
    }
    ASharedVector<int64_t> sa = secret_share_a(a, 0);
    BSharedVector<int64_t> sb = secret_share_b(b, 0);

    std::vector<ASharedVector<int64_t> *> cols_a{&sa};
    std::vector<BSharedVector<int64_t> *> cols_b{&sb};
    orq::operators::shuffle(cols_a, cols_b, N);
    check_freed("the table shuffle");

    // Much more preprocessing for P2 than the sockets buffer, after the hooked frame.
    auto acc = std::make_unique<BSharedVector<int64_t>>(sb);
    for (int r = 0; r < 24; r++) {
        acc = *acc & sb;
    }
    check_freed("the ANDs");

    auto oa = sa.open();
    auto ob = sb.open();
    auto oacc = acc->open();

    for (size_t i = 0; i < N; i++) {
        assert(ob[i] == 3 * oa[i] + 1);
        assert(oacc[i] == ob[i]);
    }
    // The shuffle is a permutation of the input (P0's plaintext; the others drew their own).
    if (runTime->getPartyID() == 0) {
        std::vector<int64_t> x(a.begin(), a.end()), y(oa.begin(), oa.end());
        std::sort(x.begin(), x.end());
        std::sort(y.begin(), y.end());
        assert(x == y);
    }
    single_cout("OK");
}

void test_gates_after_shuffle() {
    single_cout_nonl("Gates after a shuffle... ");
    const size_t n = 10000;  // not a multiple of the thread count or of 64

    orq::Vector<int32_t> a(n), b(n);
    runTime->populateLocalRandom(a);
    runTime->populateLocalRandom(b);
    ASharedVector<int32_t> sa = secret_share_a(a, 0);
    ASharedVector<int32_t> sb = secret_share_a(b, 0);
    std::vector<ASharedVector<int32_t> *> cols_a{&sa, &sb};
    std::vector<BSharedVector<int32_t> *> cols_b;
    orq::operators::shuffle(cols_a, cols_b, n);
    check_freed("the shuffle");

    auto prod = sa * sb;
    check_freed("the multiplication");
    auto ba = sa.a2b();
    auto bb = sb.a2b();
    auto lt = *ba < *bb;
    check_freed("the comparison");
    auto eq = *ba == *ba;
    check_freed("the equality");

    auto oa = sa.open();
    auto ob = sb.open();
    auto oprod = prod->open();
    auto olt = lt->open();
    auto oeq = eq->open();
    for (size_t i = 0; i < n; i++) {
        assert(oprod[i] == (int32_t)((uint32_t)oa[i] * (uint32_t)ob[i]));
        assert(olt[i] == (oa[i] < ob[i] ? 1 : 0));
        assert(oeq[i] == 1);
    }
    single_cout("OK");
}

int main(int argc, char **argv) {
    orq_init(argc, argv);

    test_shuffle_then_deal();
    test_gates_after_shuffle();

    runTime->print_statistics();
    return 0;
}

#else

int main(int argc, char **argv) {
    orq_init(argc, argv);
    single_cout("test_astra_preproc: ASTRA only, skipped");
    return 0;
}

#endif
