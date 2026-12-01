#pragma once

/**
 * @file shuffle.h
 * @brief ASTRA implementations of the shuffle-family operators: apply an elementwise shared
 * permutation, compose two permutations, and shuffle a vector. Included by
 * core/operators/shuffle.h when building for ASTRA.
 *
 * Each operator is one main-thread operation with one frame on lane 0. P0 deals the permutations
 * and corrections; P1 and P2 run the online rounds between themselves.
 */

#include "core/protocols/astra/offline/frame_builder.h"

namespace orq::operators {

namespace astra_detail {

template <typename T>
inline Vector<T> addv(bool binary, const Vector<T>& a, const Vector<T>& b) {
    return binary ? Vector<T>(a ^ b) : Vector<T>(a + b);
}
template <typename T>
inline Vector<T> subv(bool binary, const Vector<T>& a, const Vector<T>& b) {
    return binary ? Vector<T>(a ^ b) : Vector<T>(a - b);
}

template <typename T>
inline T add1(bool binary, T a, T b) {
    return binary ? T(a ^ b) : T(a + b);
}
template <typename T>
inline T sub1(bool binary, T a, T b) {
    return binary ? T(a ^ b) : T(a - b);
}

/**
 * @brief Run `body(i)` for i in [0, n) on the worker threads. Local work only (not an MPC
 * operation, so it does not shift the operation numbering).
 */
template <typename F>
inline void parallel_for(size_t n, F&& body) {
    orq::service::runTime->execute_parallel_unsafe(n, [&](size_t start, size_t end) {
        for (size_t i = start; i < end; i++) body(i);
    });
}

/**
 * @brief pi2' = pi o (pi1')^{-1}, where pi = pi1 o pi2.
 */
inline std::vector<int> split_perm(const std::vector<int>& pi, const std::vector<int>& pi1_prime) {
    const size_t N = pi.size();
    std::vector<int> inv(N), out(N);
    for (size_t i = 0; i < N; i++) inv[pi1_prime[i]] = static_cast<int>(i);
    for (size_t i = 0; i < N; i++) out[i] = pi[inv[i]];
    return out;
}

inline std::vector<int> compose(const std::vector<int>& a, const std::vector<int>& b) {
    std::vector<int> out(a.size());
    for (size_t i = 0; i < a.size(); i++) out[i] = a[b[i]];
    return out;
}

}  // namespace astra_detail

// ============================================================================ apply permutation

/**
 * @brief Obliviously apply an elementwise secret-shared permutation (ASTRA).
 *
 * Frame items:
 *   P1: 0 delta_z1, 1 pi1, 2 pi1', 3 s1, 4 r1, 5 t1, 6 u1
 *   P2: 0 delta_z2, 1 pi2, 2 pi2', 3 s2, 4 r2, 5 t2, 6 u2
 */
template <typename Share, typename EVector, typename EVectorPerm>
void oblivious_apply_elementwise_perm(SharedVector<Share, EVector>& x,
                                      ElementwisePermutation<EVectorPerm>& perm) {
    using namespace astra_detail;
    const size_t N = x.size();
    const bool bv = (x.encoding == orq::Encoding::BShared);
    const bool bp = (perm.getEncoding() == orq::Encoding::BShared);
    const int pID = orq::service::runTime->getPartyID();
    auto& L = astra::main_lane();
    auto comm = orq::service::runTime->comm0();
    EVector z(N);
    // Permuting moves values around; their fixed-point precision stays the same.
    z.matchPrecision(x.vector);

    astra::begin_main_op();

    if (pID == 0) {
        astra::Deal d(L, astra::Kind::PERM_APPLY, 0, 1,
                      (bv ? astra::FLAG_BINARY : 0) | (bp ? astra::FLAG_BINARY_PERM : 0));
        Vector<Share> dz1 = d.template prg01<Share>(N);
        Vector<Share> dz2 = d.template prg02<Share>(N);
        std::vector<int> pi1 = d.perm01(N);
        std::vector<int> pi2 = d.perm02(N);
        std::vector<int> pi = compose(pi1, pi2);
        std::vector<int> pi1p = d.perm01(N);
        d.send2_perm(split_perm(pi, pi1p));
        Vector<int> s1 = d.template prg01<int>(N);
        Vector<Share> r1 = d.template prg01<Share>(N);
        Vector<int> s2 = d.template prg02<int>(N);
        Vector<Share> r2 = d.template prg02<Share>(N);

        Vector<int> dp = addv(bp, perm.sharedVector.vector(0), perm.sharedVector.vector(1));
        Vector<Share> dv = addv(bv, x.vector(0), x.vector(1));

        Vector<int> t1 = subv(bp, s2, dp);
        Vector<int> t2 = subv(bp, s1, dp);
        Vector<Share> u1 = subv(bv, r1, dv);
        Vector<Share> u2 = subv(bv, r2, dv);
        local_apply_perm(t1, pi);
        local_apply_perm(t2, pi);
        local_apply_perm(u1, pi);
        local_apply_perm(u2, pi);
        d.send1(t1);
        d.send2(t2);
        d.send1(u1);
        d.send2(u2);
        d.commit();

        z(0) = dz1;
        z(1) = dz2;
        x.vector = z;
        return;
    }

    astra::Frame f = astra::take(L, astra::Kind::PERM_APPLY);
    const Vector<Share>& dz = f.template vec<Share>(0);
    const std::vector<int>& pi_a = f.perm(1);  // P1: pi1,  P2: pi2
    const std::vector<int>& pi_b = f.perm(2);  // P1: pi1', P2: pi2'
    const Vector<int>& s = f.template vec<int>(3);
    const Vector<Share>& r = f.template vec<Share>(4);
    const Vector<int>& t = f.template vec<int>(5);
    const Vector<Share>& u = f.template vec<Share>(6);
    const int peer = pID == 1 ? 1 : -1;

    // P1 permutes with pi1' then pi1, P2 with pi2 then pi2' (pi = pi1 o pi2 = pi2' o pi1').
    // Applying a permutation q to a vector v means out[q[i]] = v[i]. Each pass below fuses the
    // permutations with the masking around them and runs on the worker threads.
    const std::vector<int>& first = pID == 1 ? pi_b : pi_a;
    const std::vector<int>& second = pID == 1 ? pi_a : pi_b;
    const Vector<int>& mp = perm.sharedVector.vector(0);
    const Vector<Share>& mx = x.vector(0);

    // Round 1: open pi(perm) between P1 and P2.
    //   P = second(other's first(m_p - s)) + t
    Vector<int> w_mine(N), w_other(N);
    parallel_for(N, [&](size_t i) { w_mine[first[i]] = sub1(bp, mp[i], s[i]); });
    comm->exchangeShares(w_mine, w_other, peer);
    std::vector<int> P(N);
    parallel_for(N, [&](size_t i) {
        const int k = second[i];
        P[k] = add1(bp, w_other[i], t[k]);
    });

    // Round 2: re-share pi(x) and apply the opened permutation.
    //   send = [ first(m_x - r) | P(u) + dz ]
    //   m_z  = P(second(other's first half)) + other's second half + dz
    // Reused across calls: allocating (and zeroing) 2N fresh values per call costs as much as a
    // pass. exchangeShares returns only once its send and receive are complete.
    static thread_local std::unique_ptr<Vector<Share>> send_buf, recv_buf;
    if (!send_buf) {
        send_buf = std::make_unique<Vector<Share>>(2 * N);
        recv_buf = std::make_unique<Vector<Share>>(2 * N);
    }
    send_buf->resize(2 * N);
    recv_buf->resize(2 * N);
    Vector<Share>& send = *send_buf;
    Vector<Share>& recv = *recv_buf;
    parallel_for(N, [&](size_t i) {
        send[first[i]] = sub1(bv, mx[i], r[i]);
        const int k = P[i];
        send[N + k] = add1(bv, u[i], dz[k]);
    });
    comm->exchangeShares(send, recv, peer);
    Vector<Share> mz(N);
    parallel_for(N, [&](size_t i) {
        const int k = P[second[i]];
        mz[k] = add1(bv, add1(bv, recv[i], recv[N + k]), dz[k]);
    });

    z(0) = mz;
    z(1) = dz;
    x.vector = z;
}

// ============================================================================ apply to many columns

/**
 * @brief Apply one elementwise shared permutation to several vectors (ASTRA).
 *
 * Same protocol as `oblivious_apply_elementwise_perm`, with the permutation-only half shared by
 * all columns: P0 deals pi1, pi2, pi1', pi2' and the correction of the permutation once, P1 and
 * P2 open pi(perm) once (round 1), and all columns are re-shared in a single exchange (round 2).
 * So k columns take 2 online rounds instead of 2k, and the permutation's correction and round-1
 * traffic are paid once.
 *
 * Frame items (k columns):
 *   P1: 0 pi1, 1 pi1', 2 s1, 3 t1, then per column c at 4 + 3c: delta_z1, r1, u1
 *   P2: 0 pi2, 1 pi2', 2 s2, 3 t2, then per column c at 4 + 3c: delta_z2, r2, u2
 *
 * Columns are re-shared in groups of at most about `max_bytes` of exchange buffer, one round per
 * group, so very wide tables do not need one huge buffer.
 */
template <typename Share, typename EVector, typename EVectorPerm>
void oblivious_apply_elementwise_perm_columns(
    const std::vector<SharedVector<Share, EVector>*>& cols,
    ElementwisePermutation<EVectorPerm>& perm) {
    using namespace astra_detail;
    if (cols.empty()) {
        return;
    }
    if (cols.size() == 1) {
        oblivious_apply_elementwise_perm(*cols[0], perm);
        return;
    }
    const size_t N = perm.size();
    const size_t k = cols.size();
    for (auto* c : cols) {
        if (c->size() != N) {
            throw std::invalid_argument("apply permutation: columns of different sizes");
        }
    }
    const bool bp = (perm.getEncoding() == orq::Encoding::BShared);
    const int pID = orq::service::runTime->getPartyID();
    auto& L = astra::main_lane();
    auto comm = orq::service::runTime->comm0();

    astra::begin_main_op();

    if (pID == 0) {
        astra::Deal d(L, astra::Kind::PERM_APPLY_COLUMNS, 0, 1, bp ? astra::FLAG_BINARY_PERM : 0);
        std::vector<int> pi1 = d.perm01(N);
        std::vector<int> pi2 = d.perm02(N);
        std::vector<int> pi = compose(pi1, pi2);
        std::vector<int> pi1p = d.perm01(N);
        d.send2_perm(split_perm(pi, pi1p));
        Vector<int> s1 = d.template prg01<int>(N);
        Vector<int> s2 = d.template prg02<int>(N);
        Vector<int> dp = addv(bp, perm.sharedVector.vector(0), perm.sharedVector.vector(1));
        Vector<int> t1 = subv(bp, s2, dp);
        Vector<int> t2 = subv(bp, s1, dp);
        local_apply_perm(t1, pi);
        local_apply_perm(t2, pi);
        d.send1(t1);
        d.send2(t2);
        for (size_t c = 0; c < k; c++) {
            auto& x = *cols[c];
            const bool bv = (x.encoding == orq::Encoding::BShared);
            Vector<Share> dz1 = d.template prg01<Share>(N);
            Vector<Share> dz2 = d.template prg02<Share>(N);
            Vector<Share> r1 = d.template prg01<Share>(N);
            Vector<Share> r2 = d.template prg02<Share>(N);
            Vector<Share> dv = addv(bv, x.vector(0), x.vector(1));
            Vector<Share> u1 = subv(bv, r1, dv);
            Vector<Share> u2 = subv(bv, r2, dv);
            local_apply_perm(u1, pi);
            local_apply_perm(u2, pi);
            d.send1(u1);
            d.send2(u2);
            // Writing the components keeps the column's fixed-point precision.
            x.vector(0) = dz1;
            x.vector(1) = dz2;
        }
        d.commit();
        return;
    }

    astra::Frame f = astra::take(L, astra::Kind::PERM_APPLY_COLUMNS);
    const std::vector<int>& pi_a = f.perm(0);  // P1: pi1,  P2: pi2
    const std::vector<int>& pi_b = f.perm(1);  // P1: pi1', P2: pi2'
    const Vector<int>& s = f.template vec<int>(2);
    const Vector<int>& t = f.template vec<int>(3);
    const int peer = pID == 1 ? 1 : -1;
    const std::vector<int>& first = pID == 1 ? pi_b : pi_a;
    const std::vector<int>& second = pID == 1 ? pi_a : pi_b;
    const Vector<int>& mp = perm.sharedVector.vector(0);

    // Round 1 (once): open P = pi(perm) between P1 and P2.
    Vector<int> w_mine(N), w_other(N);
    parallel_for(N, [&](size_t i) { w_mine[first[i]] = sub1(bp, mp[i], s[i]); });
    comm->exchangeShares(w_mine, w_other, peer);
    std::vector<int> P(N);
    parallel_for(N, [&](size_t i) {
        const int j = second[i];
        P[j] = add1(bp, w_other[i], t[j]);
    });

    // Round 2: re-share pi(x) of every column and apply P, a group of columns per exchange.
    constexpr size_t max_bytes = size_t(256) << 20;
    const size_t per_column = 2 * N * sizeof(Share);
    const size_t group = std::max<size_t>(1, std::min(k, max_bytes / std::max<size_t>(1, per_column)));
    for (size_t c0 = 0; c0 < k; c0 += group) {
        const size_t g = std::min(group, k - c0);
        Vector<Share> send(2 * g * N), recv(2 * g * N);
        for (size_t c = 0; c < g; c++) {
            auto& x = *cols[c0 + c];
            const bool bv = (x.encoding == orq::Encoding::BShared);
            const Vector<Share>& mx = x.vector(0);
            const Vector<Share>& dz = f.template vec<Share>(4 + 3 * (c0 + c));
            const Vector<Share>& r = f.template vec<Share>(5 + 3 * (c0 + c));
            const Vector<Share>& u = f.template vec<Share>(6 + 3 * (c0 + c));
            const size_t base = 2 * c * N;
            parallel_for(N, [&](size_t i) {
                send[base + first[i]] = sub1(bv, mx[i], r[i]);
                const int j = P[i];
                send[base + N + j] = add1(bv, u[i], dz[j]);
            });
        }
        comm->exchangeShares(send, recv, peer);
        for (size_t c = 0; c < g; c++) {
            auto& x = *cols[c0 + c];
            const bool bv = (x.encoding == orq::Encoding::BShared);
            const Vector<Share>& dz = f.template vec<Share>(4 + 3 * (c0 + c));
            const size_t base = 2 * c * N;
            Vector<Share> mz(N);
            parallel_for(N, [&](size_t i) {
                const int j = P[second[i]];
                mz[j] = add1(bv, add1(bv, recv[base + i], recv[base + N + j]), dz[j]);
            });
            x.vector(0) = mz;
            x.vector(1) = dz;
        }
    }
}

// ============================================================================ compose

/**
 * @brief Compose two elementwise secret-shared permutations (ASTRA).
 *
 * Frame items (all arithmetic, int):
 *   P1: 0 [delta_p]_1, 1 [delta_p'1]_1, 2 pi1, 3 pi'1, 4 r1, 5 s1, 6 t1, 7 c1
 *   P2: 0 [delta_p]_2, 1 [delta_p'1]_2, 2 pi2, 3 pi'2, 4 r2, 5 s2, 6 t2, 7 c2
 */
template <typename EVector>
ElementwisePermutation<EVector> compose_permutations(ElementwisePermutation<EVector>& sigma,
                                                     ElementwisePermutation<EVector>& rho) {
    using namespace astra_detail;
    assert(sigma.getEncoding() == rho.getEncoding());
    const bool is_boolean = sigma.getEncoding() == Encoding::BShared;

    ElementwisePermutation<EVector> sigma_a(sigma);
    ElementwisePermutation<EVector> rho_a(rho);
    if (is_boolean) {
        sigma_a.b2a();
        rho_a.b2a();
    }
    // p1 = rho, p2 = sigma
    ElementwisePermutation<EVector>& p1 = rho_a;
    ElementwisePermutation<EVector>& p2 = sigma_a;

    const size_t N = p1.size();
    const int pID = orq::service::runTime->getPartyID();
    auto& L = astra::main_lane();
    auto comm = orq::service::runTime->comm0();
    ElementwisePermutation<EVector> p(N, Encoding::AShared);

    astra::begin_main_op();

    if (pID == 0) {
        astra::Deal d(L, astra::Kind::COMPOSE);
        Vector<int> dp_1 = d.template prg01<int>(N);
        Vector<int> dp_2 = d.template prg02<int>(N);
        Vector<int> dpp_1 = d.template prg01<int>(N);
        Vector<int> dpp_2 = d.template prg02<int>(N);
        std::vector<int> pi1 = d.perm01(N);
        std::vector<int> pi2 = d.perm02(N);
        std::vector<int> pi = compose(pi1, pi2);
        std::vector<int> pip1 = d.perm01(N);
        d.send2_perm(split_perm(pi, pip1));
        Vector<int> r1 = d.template prg01<int>(N);
        Vector<int> s1 = d.template prg01<int>(N);
        Vector<int> r2 = d.template prg02<int>(N);
        Vector<int> s2 = d.template prg02<int>(N);

        Vector<int> dp2 = p2.sharedVector.vector(0) + p2.sharedVector.vector(1);
        Vector<int> t1 = s2 - dp2;
        Vector<int> t2 = s1 - dp2;
        local_apply_perm(t1, pi);
        local_apply_perm(t2, pi);
        d.send1(t1);
        d.send2(t2);

        Vector<int> dpp = dpp_1 + dpp_2;
        Vector<int> c1 = r2 - dpp;
        Vector<int> c2 = r1 - dpp;
        local_apply_inverse_perm(c1, pi);
        local_apply_inverse_perm(c2, pi);
        c1 = c1 + dp_2;
        c2 = c2 + dp_1;
        d.send1(c1);
        d.send2(c2);
        d.commit();

        p.sharedVector.vector(0) = dp_1;
        p.sharedVector.vector(1) = dp_2;
    } else {
        astra::Frame f = astra::take(L, astra::Kind::COMPOSE);
        Vector<int>& dp = f.template vec<int>(0);
        Vector<int>& dpp = f.template vec<int>(1);
        std::vector<int>& pi_a = f.perm(2);  // P1: pi1,  P2: pi2
        std::vector<int>& pi_b = f.perm(3);  // P1: pi'1, P2: pi'2
        Vector<int>& r = f.template vec<int>(4);
        Vector<int>& s = f.template vec<int>(5);
        Vector<int>& t = f.template vec<int>(6);
        Vector<int>& c = f.template vec<int>(7);
        const int peer = pID == 1 ? 1 : -1;

        // Round 1: open p'2 = pi(p2) - masks, i.e. P1 sends pi'1(mp2 - s1), P2 sends pi2(mp2 - s2).
        Vector<int> w_send = p2.sharedVector.vector(0) - s;
        local_apply_perm(w_send, pID == 1 ? pi_b : pi_a);
        Vector<int> w_recv(N);
        comm->exchangeShares(w_send, w_recv, peer);
        local_apply_perm(w_recv, pID == 1 ? pi_a : pi_b);
        Vector<int> pp2 = w_recv + t;
        std::vector<int> pp2_vec(N);
        for (size_t i = 0; i < N; i++) pp2_vec[i] = pp2[i];

        // Round 2: mp'1 = (p'2)^{-1}(p1) + delta_p'1.
        Vector<int> v_mine(N);
        if (pID == 1) {
            Vector<int> a = p1.sharedVector.vector(0) - p1.sharedVector.vector(1);
            local_apply_inverse_perm(a, pp2_vec);
            v_mine = a + dpp;
        } else {
            Vector<int> a(N);
            a = p1.sharedVector.vector(1);
            local_apply_inverse_perm(a, pp2_vec);
            Vector<int> neg(N);
            for (size_t i = 0; i < N; i++) neg[i] = -a[i];
            v_mine = neg + dpp;
        }
        Vector<int> v_other(N);
        comm->exchangeShares(v_mine, v_other, peer);
        Vector<int> mpp1 = v_mine + v_other;

        // Round 3: mp = pi^{-1}(mp'1 - r) + c + delta_p.
        Vector<int> u_send = mpp1 - r;
        local_apply_inverse_perm(u_send, pID == 1 ? pi_a : pi_b);
        Vector<int> u_recv(N);
        comm->exchangeShares(u_send, u_recv, peer);
        local_apply_inverse_perm(u_recv, pID == 1 ? pi_b : pi_a);
        Vector<int> mp = u_recv + c + dp;

        p.sharedVector.vector(0) = mp;
        p.sharedVector.vector(1) = dp;
    }

    if (is_boolean) {
        return ElementwisePermutation<EVector>(*p.getASharedPerm().a2b());
    }
    return p;
}

// ============================================================================ shuffle

/**
 * @brief Shuffle several vectors (the columns of a table) with one random permutation (ASTRA).
 *
 * One frame for all columns; one online round. The permutation is pi = pi1 o pi2 (pi1 known to P0
 * and P1, pi2 to P0 and P2), followed by pi3, which only P1 and P2 know.
 *
 * Frame items (k columns):
 *   P1: 0 pi1, 1 pi1', 2 pi3, 3 column flags (1 = Boolean), then per column c at 4 + 3c:
 *       delta_z1, r1, t1; then (load hook) per column at 4 + 3k + c: t2'
 *   P2: 0 pi2, 1 pi2', 2 pi3, 3 column flags, per column: delta_z2, r2, t2; then t1'
 */
template <typename Share, typename EVector>
static void astra_shuffle_columns(const std::vector<SharedVector<Share, EVector>*>& cols) {
    using namespace astra_detail;
    if (cols.empty()) {
        return;
    }
    const size_t N = cols[0]->size();
    const size_t k = cols.size();
    const int pID = orq::service::runTime->getPartyID();
    auto& L = astra::main_lane();
    auto comm = orq::service::runTime->comm0();

    astra::begin_main_op();

    if (pID == 0) {
        astra::Deal d(L, astra::Kind::SHUFFLE);
        std::vector<int> pi1 = d.perm01(N);
        std::vector<int> pi2 = d.perm02(N);
        std::vector<int> pi = compose(pi1, pi2);
        std::vector<int> pi1p = d.perm01(N);
        d.send2_perm(split_perm(pi, pi1p));
        d.perm12(N);
        Vector<int8_t> flags(k);
        for (size_t c = 0; c < k; c++) {
            flags[c] = cols[c]->encoding == orq::Encoding::BShared ? 1 : 0;
        }
        d.send1(flags);
        d.send2(flags);
        for (size_t c = 0; c < k; c++) {
            auto& x = *cols[c];
            const bool binary = flags[c];
            Vector<Share> dz1 = d.template prg01<Share>(N);
            Vector<Share> dz2 = d.template prg02<Share>(N);
            Vector<Share> r1 = d.template prg01<Share>(N);
            Vector<Share> r2 = d.template prg02<Share>(N);
            Vector<Share> dv = addv(binary, x.vector(0), x.vector(1));
            Vector<Share> t1 = subv(binary, r1, dv);
            Vector<Share> t2 = subv(binary, r2, dv);
            local_apply_perm(t1, pi);
            local_apply_perm(t2, pi);
            d.send1(t1);
            d.send2(t2);
            x.vector(0) = dz1;
            x.vector(1) = dz2;
        }
        d.commit();
        return;
    }

    astra::Frame f = astra::take(L, astra::Kind::SHUFFLE);
    std::vector<int>& pi_a = f.perm(0);  // P1: pi1,  P2: pi2
    std::vector<int>& pi_b = f.perm(1);  // P1: pi1', P2: pi2'
    std::vector<int>& pi3 = f.perm(2);
    std::vector<int>& first = pID == 1 ? pi_b : pi_a;
    std::vector<int>& second = pID == 1 ? pi_a : pi_b;

    // One exchange for all columns: this party's pi'(m - r) per column.
    Vector<Share> send(k * N), recv(k * N);
    for (size_t c = 0; c < k; c++) {
        auto& x = *cols[c];
        const bool binary = f.template vec<int8_t>(3)[c];
        Vector<Share> mv_sub_r = subv(binary, x.vector(0), f.template vec<Share>(4 + 3 * c + 1));
        local_apply_perm(mv_sub_r, first);
        for (size_t i = 0; i < N; i++) send[c * N + i] = mv_sub_r[i];
    }
    comm->exchangeShares(send, recv, pID == 1 ? 1 : -1);

    for (size_t c = 0; c < k; c++) {
        auto& x = *cols[c];
        const bool binary = f.template vec<int8_t>(3)[c];
        Vector<Share>& dz = f.template vec<Share>(4 + 3 * c);
        Vector<Share>& t_other = f.template vec<Share>(4 + 3 * k + c);
        Vector<Share> got(N);
        for (size_t i = 0; i < N; i++) got[i] = recv[c * N + i];
        local_apply_perm(got, second);
        local_apply_perm(got, pi3);
        Vector<Share> mz = addv(binary, addv(binary, got, t_other), dz);
        x.vector(0) = mz;
        x.vector(1) = dz;
    }
}

/**
 * @brief Load hook of the shuffle frame: re-mask P0's correction of every column with pi3, which
 * P0 does not know, and swap it with the other online party. Input independent, so it is offline
 * work. Appends one item per column: the other party's re-masked correction.
 */
inline void astra_shuffle_load_hook(astra::Frame& f, astra::Lane& L, int pid) {
    std::vector<int>& pi3 = f.perm(2);
    Vector<int8_t>& flags = f.template vec<int8_t>(3);
    const size_t k = flags.size();
    if (k == 0) {
        return;
    }
    astra::dispatch_width(f.items[4].spec.elem, [&]<typename T>() {
        const size_t N = pi3.size();
        Vector<T> mine(k * N), other(k * N);
        for (size_t c = 0; c < k; c++) {
            Vector<T> t(N);
            t = f.template vec<T>(4 + 3 * c + 2);
            local_apply_perm_single_threaded(t, pi3);
            Vector<T> tm = astra_detail::addv(flags[c] != 0, t, f.template vec<T>(4 + 3 * c));
            for (size_t i = 0; i < N; i++) mine[c * N + i] = tm[i];
        }
        L.comm->exchangeShares(mine, other, pid == 1 ? 1 : -1);
        for (size_t c = 0; c < k; c++) {
            Vector<T> o(N);
            for (size_t i = 0; i < N; i++) o[i] = other[c * N + i];
            f.append(std::move(o));
        }
    });
}

inline const bool astra_shuffle_hook_registered =
    astra::register_load_hook(astra::Kind::SHUFFLE, &astra_shuffle_load_hook);

/**
 * @brief Obliviously shuffle a secret-shared vector (ASTRA).
 */
template <typename Share, typename EVector>
static void shuffle(SharedVector<Share, EVector>& x) {
    astra_shuffle_columns<Share, EVector>({&x});
}

/**
 * @brief Obliviously shuffle a table (all columns with the same permutation) (ASTRA).
 */
template <typename Share, typename EVector>
static void shuffle(std::vector<ASharedVector<Share, EVector>*> _data_a,
                    std::vector<BSharedVector<Share, EVector>*> _data_b, size_t size) {
    std::vector<SharedVector<Share, EVector>*> cols;
    for (auto* a : _data_a) cols.push_back(a);
    for (auto* b : _data_b) cols.push_back(b);
    for (auto* c : cols) {
        if (c->size() != size) {
            throw std::invalid_argument("shuffle: columns of different sizes");
        }
    }
    astra_shuffle_columns<Share, EVector>(cols);
}

}  // namespace orq::operators
