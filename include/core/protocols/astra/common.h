#pragma once

/**
 * @file common.h
 * @brief Definitions shared by ASTRA's dealing code (P0) and evaluation code (P1, P2).
 *
 * Share layout (share ids L1 = 0, L2 = 1, m = 2):
 *   P0 holds (lambda_1, lambda_2), P1 holds (m, lambda_1), P2 holds (m, lambda_2),
 * with x = m - lambda_1 - lambda_2 (arithmetic) or x = m ^ lambda_1 ^ lambda_2 (Boolean).
 */

#include <bit>
#include <cstdint>
#include <vector>

#include "preproc/frame.h"
#include "preproc/lane.h"
#include "preproc/session.h"

namespace orq::astra {

/**
 * @brief Inputs of one multi-input AND gate (Pi_k-mult_v1), `-astra-and-arity` (default 4).
 */
inline size_t multi_and_arity() { return static_cast<size_t>(Session::get().config().and_arity); }

/**
 * @brief The mask subsets a k-input AND gate preprocesses: every subset of the inputs with at
 * least two members, as bitmasks in increasing order.
 */
inline std::vector<uint32_t> multi_and_subsets(size_t k) {
    std::vector<uint32_t> subsets;
    for (uint32_t mask = 0; mask < (1u << k); mask++) {
        if (std::popcount(mask) >= 2) {
            subsets.push_back(mask);
        }
    }
    return subsets;
}

/**
 * @brief Bytes of the narrowest frame element type (1, 2, 4, 8 or 16 bytes) holding `bits` bits.
 */
constexpr uint8_t bytes_for_bits(size_t bits) {
    return bits <= 8 ? 1 : bits <= 16 ? 2 : bits <= 32 ? 4 : bits <= 64 ? 8 : 16;
}

/**
 * @brief Floor division of every element by c > 0: v = c * q + r with r in [0, c).
 *
 * C++ division rounds towards zero, so q is one too high exactly when the remainder is negative.
 * (Testing the sign of v instead would also lower exact negative multiples, leaving r = c.)
 * Used by P0 on the mask and by P1 and P2 on m, so both halves of a division agree.
 */
template <typename Data, typename Vector>
void floor_divmod(const Vector& v, const Data& c, Vector& q, Vector& r) {
    q = v / c;
    r = v % c;
    auto r_neg = r < 0;
    q -= r_neg;
    r += r_neg * c;
}

/**
 * @brief The frame of the current operation on lane `L` (online parties).
 */
inline Frame take(Lane& L, Kind kind) { return Session::get().take(L, kind); }

/**
 * @brief The lane main-thread operators use.
 */
inline Lane& main_lane() { return Session::get().lane(0); }

}  // namespace orq::astra
