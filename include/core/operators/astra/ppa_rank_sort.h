#pragma once

#include <vector>

#include "core/containers/a_shared_vector.h"
#include "core/containers/b_shared_vector.h"
#include "core/operators/shuffle.h"
#include "core/protocols/astra/offline/frame_builder.h"

#ifdef MPC_PROTOCOL_ASTRA_3PC

namespace orq::operators {

/**
 * @brief The rank of every element, opened towards P1 and P2 only, from the comparison bits of
 * all pairs: gt[q] = [v[j] > v[k]] for the q-th pair (j, k), j < k, in row-major order.
 *
 * rank[i] = i + #{k > i : gt(i, k)} - #{j < i : gt(j, i)} (the stable rank). With
 * gt = m ^ delta = m + (1 - 2m) delta, P1 and P2 turn P0's arithmetic sharing of each mask bit
 * delta into additive shares of gt locally (P1: (1 - 2m) [delta]_1, P2: m + (1 - 2m) [delta]_2),
 * add them up into rank shares, and open only the n sums: no per-pair conversion round, no output
 * masks. The shares are 32-bit (the ranks are below n, and n^2 pairs never reach 2^31 rows).
 * Frame (main lane): P1: [[delta]_1] (PRG), P2: [[delta]_2] (sent). P0 gets an empty result.
 */
template <typename Share, typename EVector>
static std::vector<size_t> ppa_open_ranks(const BSharedVector<Share, EVector>& gt, const size_t n) {
    const auto pid = runTime->getPartyID();
    const size_t m = gt.size();

    astra::begin_main_op();
    if (pid == 0) {
        astra::Deal d(astra::main_lane(), astra::Kind::RANK_B2A);
        Vector<int32_t> a1 = d.template prg01<int32_t>(m);
        Vector<int32_t> a2(m);
        for (size_t q = 0; q < m; q++) {
            const uint32_t delta = static_cast<uint32_t>((gt.vector(0)[q] ^ gt.vector(1)[q]) & 1);
            a2[q] = static_cast<int32_t>(delta - static_cast<uint32_t>(a1[q]));
        }
        d.send2(a2);
        d.commit();
        return {};
    }

    astra::Frame f = astra::take(astra::main_lane(), astra::Kind::RANK_B2A);
    const Vector<int32_t>& a = f.template vec<int32_t>(0);
    Vector<int32_t> mine(n), theirs(n);
    std::vector<uint32_t> acc(n, 0);
    size_t q = 0;
    for (size_t j = 0; j < n; j++) {
        for (size_t k = j + 1; k < n; k++) {
            const uint32_t mq = static_cast<uint32_t>(gt.vector(0)[q] & 1);
            uint32_t g = mq ? uint32_t(0) - static_cast<uint32_t>(a[q])
                            : static_cast<uint32_t>(a[q]);
            if (pid == 2) {
                g += mq;
            }
            acc[j] += g;
            acc[k] -= g;
            q++;
        }
    }
    for (size_t i = 0; i < n; i++) {
        mine[i] = static_cast<int32_t>(acc[i]);
    }
    runTime->comm0()->exchangeShares(mine, theirs, pid);

    std::vector<size_t> rank(n);
    for (size_t i = 0; i < n; i++) {
        const uint32_t r = static_cast<uint32_t>(mine[i]) + static_cast<uint32_t>(theirs[i]) +
                           static_cast<uint32_t>(i);
        if (r >= n) {
            throw std::runtime_error("ppa_rank_sort: opened rank out of range");
        }
        rank[i] = r;
    }
    return rank;
}

/**
 * @brief Move element i of `v` to position `dest[i]` and re-share the result under fresh masks.
 *
 * P1 and P2 hold the additive shares (lambda_1, lambda_2) of the mask themselves, so they can
 * scatter their components locally and re-mask in one P1<->P2 exchange. P0 only samples the new
 * masks from its PRGs (no communication) and never learns `dest`. P0 ignores `v` and `dest`.
 *
 * @param v The vector to permute. P0's components may be stale.
 * @param dest Public destination indices, a permutation of [0, n) (online parties only).
 */
template <typename Share, typename EVector>
static ASharedVector<Share, EVector> ppa_scatter_remask(ASharedVector<Share, EVector>& v,
                                                        const std::vector<size_t>& dest) {
    const auto pid = runTime->getPartyID();
    const size_t n = v.size();

    ASharedVector<Share, EVector> out(n);
    out.setPrecision(v.getPrecision());

    // One main-thread operation; its frame carries the fresh masks. P1: [delta_1], P2: [delta_2].
    astra::begin_main_op();
    if (pid == 0) {
        astra::Deal d(astra::main_lane(), astra::Kind::REMASK);
        out.vector(0) = d.template prg01<Share>(n);
        out.vector(1) = d.template prg02<Share>(n);
        d.commit();
        return out;
    }

    astra::Frame f = astra::take(astra::main_lane(), astra::Kind::REMASK);
    const Vector<Share>& delta = f.template vec<Share>(0);

    // P1 contributes m - lambda_1 + delta_1, P2 contributes -lambda_2 + delta_2.
    Vector<Share> mine(n), theirs(n);
    for (size_t i = 0; i < n; i++) {
        const size_t d = (size_t)dest[i];
        assert(d < n);
        mine[d] = delta[d] - v.vector(1)[i];
        if (pid == 1) {
            mine[d] += v.vector(0)[i];
        }
    }
    runTime->comm0()->exchangeShares(mine, theirs, pid);

    out.vector(0) = mine + theirs;
    out.vector(1) = delta;
    return out;
}

/**
 * @brief Sort `v` in place using the PPA + Boolean-to-arithmetic rank sort.
 *
 * P0 does not communicate online: the ranks are opened between P1 and P2 only, and the sorted
 * vector is re-shared against fresh masks that P0 samples locally from its PRGs.
 *
 * @tparam Share Share data type.
 * @tparam EVector Share container type.
 * @param v The ASharedVector to sort in place, ascending.
 */
template <typename Share, typename EVector>
static void ppa_rank_sort(ASharedVector<Share, EVector>& v) {
    const size_t n = v.size();
    if (n <= 1) {
        return;
    }

    orq::operators::shuffle(v);

    auto keys = v.a2b();

    const size_t m = n * (n - 1) / 2;
    std::vector<size_t> idx_j, idx_k;
    idx_j.reserve(m);
    idx_k.reserve(m);
    for (size_t j = 0; j < n; j++) {
        for (size_t k = j + 1; k < n; k++) {
            idx_j.push_back(j);
            idx_k.push_back(k);
        }
    }

    auto left = keys->mapping_reference(idx_j);
    auto right = keys->mapping_reference(idx_k);

    BSharedVector<Share, EVector> eq(m), gt(m);
    left._compare(right, eq, gt);

    // The ranks are a uniformly random permutation (v was shuffled), so P1 and P2 may learn them.
    // P0 stays out of the online phase: it neither receives them nor applies them.
    auto ranks = ppa_open_ranks(gt, n);

    v = ppa_scatter_remask(v, ranks);
}

}  // namespace orq::operators

#endif  // MPC_PROTOCOL_ASTRA_3PC
