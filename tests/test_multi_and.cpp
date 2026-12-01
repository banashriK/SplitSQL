#include "orq.h"

using namespace orq::debug;
using namespace orq::service;
using namespace COMPILED_MPC_PROTOCOL_NAMESPACE;

const int test_size = 1 << 12;

template <typename T>
void test_multi_and_k(size_t k) {
    single_cout_nonl("multi_and k=" << k << "... ");

    // Random plaintext operands, agreed via party 0.
    std::vector<orq::Vector<T>> plain;
    for (size_t j = 0; j < k; j++) {
        orq::Vector<T> v(test_size);
        if (runTime->getPartyID() == 0) {
            runTime->populateLocalRandom(v);
        }
        plain.push_back(v);
    }

    // Secret-share them.
    std::vector<std::unique_ptr<BSharedVector<T>>> shared;
    for (size_t j = 0; j < k; j++) {
        shared.push_back(std::make_unique<BSharedVector<T>>(secret_share_b(plain[j], 0)));
    }

    std::vector<const BSharedVector<T> *> operands;
    for (auto &s : shared) {
        operands.push_back(s.get());
    }

    // The gate under test.
    auto fused = BSharedVector<T>::multi_and(operands);
    auto fused_opened = fused->open();

    // Reference 1: the ordinary chained binary AND, as `a & b & c & ...` would produce.
    auto chained = std::make_unique<BSharedVector<T>>(*shared[0]);
    for (size_t j = 1; j < k; j++) {
        chained = *chained & *shared[j];
    }
    auto chained_opened = chained->open();

    // Reference 2: plaintext.
    orq::Vector<T> expected = plain[0];
    for (size_t j = 1; j < k; j++) {
        expected = expected & plain[j];
    }

    if (runTime->getPartyID() == 0) {
#ifdef MULTI_AND_DIAGNOSTIC
        size_t bad = 0;
        for (int i = 0; i < test_size; i++) {
            if (fused_opened[i] != expected[i]) bad++;
        }
        single_cout((bad == 0 ? "OK" : "MISMATCH") << " (" << bad << "/" << test_size << ")");
#else
        assert(fused_opened.same_as(chained_opened));
        assert(fused_opened.same_as(expected));
        single_cout("OK");
#endif
    }
}

int main(int argc, char **argv) {
    orq_init(argc, argv);

    for (size_t k = 1; k <= 9; k++) {
        test_multi_and_k<int32_t>(k);
    }

    // A couple of other widths, to be sure the gate is width-agnostic.
    test_multi_and_k<int8_t>(5);
    test_multi_and_k<int64_t>(5);

    runTime->malicious_check();
    runTime->print_statistics();

    return 0;
}
