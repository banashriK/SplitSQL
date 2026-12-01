#pragma once

/**
 * @file quicksort.h
 * @brief ASTRA quicksort. Included by core/operators/quicksort.h.
 *
 * The dealer cannot know when the sort is done (that depends on the data), so it deals a fixed,
 * data-independent number of iterations. The online parties run iterations until every element is
 * a pivot and skip the rest: their preprocessing is dropped unread. Every iteration has fixed
 * operation ids (`OpSection`), so the dealer and the online parties agree on the ids of the
 * iterations they both run and of everything after the sort.
 *
 * Per iteration, the dealer deals the fresh masks of the two size-N operand vectors (a REMASK
 * frame) and the comparison gates for all N slots. The online parties gather the unfinished
 * elements and their pivots, re-share them under the first slots of those masks, compare (a prefix
 * replay of the dealt comparison), open the comparison bits between themselves, and partition
 * locally. A last REMASK gives all three parties a consistent sharing of the sorted vector.
 */

#include "core/protocols/astra/offline/frame_builder.h"

namespace orq::operators {

/**
 * @brief Failure probability of the fixed iteration schedule, as -log2. See
 * `quicksort_iterations`.
 */
constexpr int QUICKSORT_FAILURE_BITS = 40;

/**
 * @brief Number of iterations every party runs under ASTRA.
 *
 * Each iteration resolves one level of the recursion tree of a randomized quicksort (the input is
 * shuffled first), so the number of iterations needed is the depth of that tree. The expected
 * number of nodes at depth k is at most (2 ln N)^k / k!, hence Pr[depth > k] <= (2 ln N)^k / k! by
 * Markov's inequality. Return the smallest k for which that is below 2^-QUICKSORT_FAILURE_BITS,
 * plus slack for the root and the last pass. Every iteration creates at least one pivot, so N
 * iterations always suffice.
 *
 * If the sort has not finished by then, the online parties abort; the output is never wrong.
 */
inline size_t quicksort_iterations(const size_t N) {
    if (N <= 1) {
        return 1;
    }
    const double log_c = std::log(2.0 * std::log((double)N));
    const double target = -QUICKSORT_FAILURE_BITS * std::log(2.0);
    for (size_t k = 1; k < N; k++) {
        if (k * log_c - std::lgamma((double)k + 1) <= target) {
            return std::min(N, k + 2);
        }
    }
    return N;
}

/**
 * @brief Marks the vectors of the operations run during its lifetime as the first `prefix` rows of
 * ones that were dealt with `full` rows (see `service::PrefixReplay`).
 */
struct QuicksortPrefixScope {
    QuicksortPrefixScope(size_t prefix, size_t full) {
        auto &r = service::prefix_replay;
        r.active = prefix < full;
        r.prefix_n = prefix;
        r.full_n = full;
    }
    ~QuicksortPrefixScope() { service::prefix_replay.active = false; }
    QuicksortPrefixScope(const QuicksortPrefixScope &) = delete;
    QuicksortPrefixScope &operator=(const QuicksortPrefixScope &) = delete;
};

/**
 * @brief Dealer half of a re-masking: deal fresh masks for an `n`-element vector.
 * P1: [lambda_1], P2: [lambda_2]. Returns P0's sharing (the masks).
 */
template <typename T, typename E>
static BSharedVector<T, E> astra_remask_deal(const size_t n) {
    astra::Deal d(astra::main_lane(), astra::Kind::REMASK);
    E out(n);
    out(0) = d.template prg01<T>(n);
    out(1) = d.template prg02<T>(n);
    d.commit();
    return BSharedVector<T, E>(std::move(out));
}

/**
 * @brief Online half of a re-masking, for P1 and P2: gather `v[idx[i]]` for i < n and re-share it
 * under the dealt masks `delta` (this party's share).
 *
 * P1 and P2 hold the additive shares (lambda_1, lambda_2) of the mask of `v` themselves, so they
 * can reorder their components locally and re-mask in one P1<->P2 exchange. P0 never learns `idx`.
 */
template <typename T, typename E>
static BSharedVector<T, E> astra_remask_online(BSharedVector<T, E> &v,
                                               const std::vector<size_t> &idx,
                                               const Vector<T> &delta, const size_t n) {
    const auto pid = runTime->getPartyID();
    E out(n);
    // P1 contributes m ^ lambda_1 ^ delta_1, P2 contributes lambda_2 ^ delta_2.
    Vector<T> mine(n), theirs(n);
    for (size_t i = 0; i < n; i++) {
        mine[i] = v.vector(1)[idx[i]] ^ delta[i];
        if (pid == 1) {
            mine[i] ^= v.vector(0)[idx[i]];
        }
    }
    runTime->comm0()->exchangeShares(mine, theirs, pid);
    out(0) = mine ^ theirs;
    out(1) = delta;
    return BSharedVector<T, E>(std::move(out));
}

/**
 * @brief Open bit 0 of every element of a Boolean-shared vector towards P1 and P2 only.
 *
 * P1 and P2 both know m, so they only swap bit 0 of their mask shares, packed 64 per word: one
 * bit per element instead of a whole T. The result holds 0 or 1 per element.
 */
template <typename T, typename E>
static Vector<T> astra_open_lsb_p1p2(BSharedVector<T, E> &b) {
    const size_t n = b.size();
    const size_t words = (n + 63) / 64;
    const Vector<T> &m = b.vector(0);
    const Vector<T> &lambda = b.vector(1);
    Vector<int64_t> mine(words), theirs(words);
    for (size_t w = 0; w < words; w++) {
        uint64_t packed = 0;
        const size_t end = std::min(n, (w + 1) * 64);
        for (size_t s = w * 64; s < end; s++) {
            packed |= static_cast<uint64_t>(lambda[s] & 1) << (s % 64);
        }
        mine[w] = static_cast<int64_t>(packed);
    }
    runTime->comm0()->exchangeShares(mine, theirs, runTime->getPartyID());
    Vector<T> out(n);
    for (size_t s = 0; s < n; s++) {
        const T other = static_cast<T>((static_cast<uint64_t>(theirs[s / 64]) >> (s % 64)) & 1);
        out[s] = ((m[s] ^ lambda[s]) & 1) ^ other;
    }
    return out;
}

/**
 * @brief Core quicksort, ASTRA version.
 *
 * @param v Vector to sort (modified in place).
 */
template <typename T, typename EVector>
static void quicksort_body(BSharedVector<T, EVector> &v) {
    // N is public, so every party returns here (and deals or takes nothing).
    if (v.size() == 0) {
        return;
    }

    v.shuffle();

    v.vector.materialize_inplace();

    const size_t N = v.size();
    const size_t iterations = quicksort_iterations(N);

    // temp is for internal use by `_compare` (specifically storage for `eq`)
    BSharedVector<T, EVector> temp(N);
    BSharedVector<T, EVector> comparisons(N);

    // Slots 0 .. iterations-1: the iterations; slot `iterations`: the final re-masking.
    astra::OpSection section(iterations + 1);

    if (runTime->getPartyID() == 0) {
        for (size_t iter = 0; iter < iterations; iter++) {
            section.enter(iter);
            astra::begin_main_op();
            auto operands = astra_remask_deal<T, EVector>(2 * N);
            auto reduced_vec = operands.slice(0, N);
            auto pivot_vec = operands.slice(N, 2 * N);
            // pivot_vec <= reduced_vec
            reduced_vec._compare(pivot_vec, temp, comparisons);
        }
        section.enter(iterations);
        astra::begin_main_op();
        v = astra_remask_deal<T, EVector>(N);
        return;
    }

    Vector<long> pivots(N, -1);
    Vector<long> pivot_temp(N);
    pivots[0] = 0;
    Vector<T> exp_cmp_plaintext(N);
    size_t num_pivots = 1;

    for (size_t iter = 0; iter < iterations && num_pivots < N; iter++) {
        section.enter(iter);
        astra::begin_main_op();
        astra::Frame masks = astra::take(astra::main_lane(), astra::Kind::REMASK);
        const Vector<T> &dealt = masks.template vec<T>(0);  // 2N slots

        const size_t size = N - num_pivots;

        // pivot_temp[i] is the pivot of position i
        pivot_temp = pivots;
        pivot_temp.prefix_sum(std::max);

        std::vector<size_t> non_pivots;
        non_pivots.reserve(size);
        for (size_t i = 0; i < N; i++) {
            if (pivots[i] < 0) {
                non_pivots.push_back(i);
            }
        }

        // Only the unfinished elements are compared, in the first `len` of the N dealt slots.
        // len is a multiple of the bit width W of T (the comparison packs W values per word, and
        // the prefix replay then maps the packed sizes unambiguously), padded with copies of
        // element 0 whose result is ignored.
        constexpr size_t W = std::numeric_limits<std::make_unsigned_t<T>>::digits;
        const size_t len = std::min(N, (size + W - 1) / W * W);

        // Gather indices: [0, len) selects the elements, [len, 2 len) their pivots. Their masks
        // are the first len slots of each half of the dealt masks.
        std::vector<size_t> idx(2 * len, 0);
        Vector<T> delta(2 * len);
        for (size_t s = 0; s < len; s++) {
            if (s < size) {
                idx[s] = non_pivots[s];
                idx[len + s] = pivot_temp[non_pivots[s]];
            }
            delta[s] = dealt[s];
            delta[len + s] = dealt[N + s];
        }

        auto operands = astra_remask_online(v, idx, delta, 2 * len);
        auto reduced_vec = operands.slice(0, len);
        auto pivot_vec = operands.slice(len, 2 * len);

        temp.resize(len);
        comparisons.resize(len);

        // pivot_vec <= reduced_vec
        {
            QuicksortPrefixScope prefix(len, N);
            reduced_vec._compare(pivot_vec, temp, comparisons);
        }

        // Only bit 0 of each comparison is set (`_compare` masks its outputs to one bit).
        auto cmp_plaintext = astra_open_lsb_p1p2(comparisons);

        // cmp_plaintext[j] == 1 means the element is in the correct location relative to the
        // pivots; 0 means swap. Pivots were set to 1 by `partition` in the previous iteration.
        for (size_t s = 0; s < size; s++) {
            exp_cmp_plaintext[non_pivots[s]] = cmp_plaintext[s];
        }

        int index = -1;
        for (int p = 0; p < pivots.size(); p++) {
            if (pivots[p] < 0) {
                continue;
            }
            if ((p - index) == 1) {
                // adjacent pivots case
                index++;
                continue;
            }
            partition(v, exp_cmp_plaintext, index, p - 1, pivots);
            index = p;
        }
        // Leftover iteration
        partition(v, exp_cmp_plaintext, index, pivots.size() - 1, pivots);

        num_pivots = std::ranges::count_if(pivots, [](long x) { return x >= 0; });
    }

    if (num_pivots < N) {
        throw std::runtime_error("QuickSort did not finish within its fixed iteration bound");
    }

    section.enter(iterations);
    astra::begin_main_op();
    astra::Frame masks = astra::take(astra::main_lane(), astra::Kind::REMASK);
    std::vector<size_t> identity(N);
    std::iota(identity.begin(), identity.end(), 0);
    v = astra_remask_online(v, identity, masks.template vec<T>(0), N);
}

}  // namespace orq::operators
