/**
 * @file test_fixed_point_ops.cpp
 * @brief Fixed-point values through truncation, division, sorting, permutations and min/max/sum
 * aggregation helpers.
 */
#include "orq.h"

using namespace orq::debug;
using namespace orq::service;
using namespace COMPILED_MPC_PROTOCOL_NAMESPACE;
using namespace orq::operators;

static const int P = 16;

/**
 * Integer-valued fixed-point numbers squared: the exact product is a multiple of 2^P, so
 * truncation has nothing to round. ASTRA's truncation is then exact (it is floor(x / 2^P) or one
 * more, and one more only when there is a remainder); the other protocols' truncation may come
 * out one unit low.
 */
void test_truncation(int n) {
    Vector<int64_t> x(n);
    for (int i = 0; i < n; i++) {
        x[i] = (int64_t)((i % 17) - 8) << P;
    }
    ASharedVector<int64_t> a = secret_share_a(x, 0, P);
    auto sq = a * a;
    assert(sq->getPrecision() == P);
    auto o = sq->open();
    for (int i = 0; i < n; i++) {
        int64_t k = (i % 17) - 8;
        int64_t expect = (k * k) << P;
#ifdef MPC_PROTOCOL_ASTRA_3PC
        assert(o[i] == expect);
#else
        assert(o[i] >= expect - 1 && o[i] <= expect + 1);
#endif
    }

    // Products with a fraction: floor(x / 2^P) or one more under ASTRA, within 2 units otherwise.
    Vector<int64_t> y(n);
    for (int i = 0; i < n; i++) {
        y[i] = (int64_t)((i % 23) - 11) * 40503 + 7;
    }
    ASharedVector<int64_t> b = secret_share_a(y, 0, P);
    auto prod = *(a * b);
    auto po = prod.open();
    for (int i = 0; i < n; i++) {
        const __int128_t exact = (__int128_t)x[i] * y[i];
        int64_t floor_q = (int64_t)(exact >> P);
#ifdef MPC_PROTOCOL_ASTRA_3PC
        assert(po[i] == floor_q || po[i] == floor_q + 1);
#else
        assert(po[i] >= floor_q - 2 && po[i] <= floor_q + 2);
#endif
    }
}

/**
 * Public division with error correction, including negative exact multiples.
 */
void test_division(int n) {
    Vector<int64_t> x(n);
    for (int i = 0; i < n; i++) {
        x[i] = (i % 2 == 0) ? -4 * (int64_t)(i % 50) - 4 : (int64_t)(i * 7919 % 1000) - 500;
    }
    ASharedVector<int64_t> a = secret_share_a(x, 0);
    for (int64_t c : {(int64_t)4, (int64_t)7, (int64_t)100}) {
        auto q = a / c;
        auto o = q->open();
        for (int i = 0; i < n; i++) {
            // floor division
            int64_t f = x[i] / c - ((x[i] % c) < 0 ? 1 : 0);
            assert(o[i] == f);
        }
    }
}

/**
 * Sort a fixed-point Boolean-shared key, apply the permutation to copies, and check values and
 * precision.
 */
void test_sort(int n, orq::SortingProtocol protocol, SortOrder order) {
    Vector<int64_t> v(n);
    for (int i = 0; i < n; i++) {
        v[i] = (int64_t)(((i * 37) % n) - n / 2) << P;
    }
    BSharedVector<int64_t> key = secret_share_b(v, 0, P);
    BSharedVector<int64_t> b = secret_share_b(v, 0, P);
    ASharedVector<int64_t> a = secret_share_a(v, 0, P);

    auto perm = protocol == orq::SortingProtocol::RADIXSORT ? radix_sort(key, order)
                                                       : quicksort(key, order);
    oblivious_apply_elementwise_perm(b, perm);
    oblivious_apply_elementwise_perm(a, perm);

    assert(key.getPrecision() == P);
    assert(b.getPrecision() == P);
    assert(a.getPrecision() == P);

    auto ok = key.open();
    auto ob = b.open();
    auto oa = a.open();
    std::sort(v.begin(), v.end());
    if (order == SortOrder::DESC) {
        std::reverse(v.begin(), v.end());
    }
    for (int i = 0; i < n; i++) {
        assert(ok[i] == v[i]);
        assert(ob[i] == v[i]);
        assert(oa[i] == v[i]);
    }
}

/**
 * min / max / sum aggregation helpers with an unscaled selector and fixed-point values.
 */
void test_aggregators(int n) {
    Vector<int64_t> x(n), y(n), sel(n);
    for (int i = 0; i < n; i++) {
        x[i] = (int64_t)(i - n / 2) << P;
        y[i] = ((int64_t)(n / 3 - i) << P) + 12345;
        sel[i] = i % 3 == 0 ? 0 : 1;
    }
    ASharedVector<int64_t> g = secret_share_a(sel, 0);

    for (int which = 0; which < 3; which++) {
        ASharedVector<int64_t> a = secret_share_a(x, 0, P);
        ASharedVector<int64_t> b = secret_share_a(y, 0, P);
        if (which == 0) {
            orq::aggregators::max(g, a, b);
        } else if (which == 1) {
            orq::aggregators::min(g, a, b);
        } else {
            orq::aggregators::sum(g, a, b);
        }
        assert(a.getPrecision() == P);
        auto o = a.open();
        for (int i = 0; i < n; i++) {
            int64_t e;
            if (which == 0) {
                e = sel[i] ? std::max(x[i], y[i]) : x[i];
            } else if (which == 1) {
                e = sel[i] ? std::min(x[i], y[i]) : x[i];
            } else {
                e = sel[i] ? x[i] + y[i] : x[i];
            }
            assert(o[i] == e);
        }
    }
}

int main(int argc, char** argv) {
    orq_init(argc, argv);
    const int n = runTime->getArg<int>("test-size", "r", 1000);

    test_truncation(n);
    single_cout("Fixed-point truncation... OK");

    test_division(n);
    single_cout("Public division with correction... OK");

    for (auto order : {SortOrder::ASC, SortOrder::DESC}) {
        test_sort(n, orq::SortingProtocol::RADIXSORT, order);
        test_sort(n, orq::SortingProtocol::QUICKSORT, order);
    }
    single_cout("Fixed-point sorting and permutation... OK");

    test_aggregators(n);
    single_cout("Fixed-point min/max/sum aggregators... OK");

    return 0;
}
