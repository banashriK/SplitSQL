#include "orq.h"

using namespace orq::debug;
using namespace orq::service;
using namespace COMPILED_MPC_PROTOCOL_NAMESPACE;

#ifdef MPC_PROTOCOL_ASTRA_3PC
#include "core/operators/ppa_rank_sort.h"

template <typename T>
void check_ppa_rank_sort(orq::Vector<T> plain) {
    const size_t n = plain.size();

    ASharedVector<T> sv = secret_share_a(plain, 0);
    orq::operators::ppa_rank_sort(sv);
    auto sorted = sv.open();

    orq::Vector<T> expected = plain;
    std::sort(expected.begin(), expected.end());

    assert(sorted.size() == n);
    for (size_t i = 0; i < n; i++) {
        assert(sorted[i] == expected[i]);
    }
}

template <typename T>
void test_ppa_rank_sort() {
    auto L = std::numeric_limits<std::make_unsigned_t<T>>::digits;
    single_cout_nonl(L << "-bit PPA rank sort... ");

    // All distinct, already sorted.
    {
        const size_t n = 12;
        orq::Vector<T> v(n);
        for (size_t i = 0; i < n; i++) v[i] = (T)i;
        check_ppa_rank_sort<T>(v);
    }

    // All distinct, reverse order.
    {
        const size_t n = 12;
        orq::Vector<T> v(n);
        for (size_t i = 0; i < n; i++) v[i] = (T)(n - 1 - i);
        check_ppa_rank_sort<T>(v);
    }

    // All equal -- every pair ties, so this is entirely a test of the index tie-break.
    {
        const size_t n = 10;
        orq::Vector<T> v(n, (T)7);
        check_ppa_rank_sort<T>(v);
    }

    // Mix of duplicates and unique values.
    {
        orq::Vector<T> v = {5, -3, 5, 0, -3, 42, 5, -100, 0, 1};
        check_ppa_rank_sort<T>(v);
    }

    // Extremes, plus duplicates of them.
    {
        T max = std::numeric_limits<T>::max();
        T min = std::numeric_limits<T>::min();
        orq::Vector<T> v = {max, min, (T)0, max, min, (T)1, (T)-1};
        check_ppa_rank_sort<T>(v);
    }

    single_cout("OK");
}
#endif

int main(int argc, char** argv) {
    orq_init(argc, argv);

#ifdef MPC_PROTOCOL_ASTRA_3PC
    test_ppa_rank_sort<int32_t>();
    test_ppa_rank_sort<int64_t>();
#else
    single_cout("ppa_rank_sort is ASTRA-only; skipping under this protocol.");
#endif

    return 0;
}
