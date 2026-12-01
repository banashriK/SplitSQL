#pragma once

/**
 * @file eval.h
 * @brief P1's and P2's half of every ASTRA primitive: take the frame of the current operation and
 * compute the masked output value, exchanging with the other online party only.
 *
 * Nothing here talks to P0 except `open`, which delivers an output to P0.
 * Item layouts (index: meaning), as dealt by `offline/dealer.h`:
 */

#include <array>
#include <limits>

#include "../common.h"

namespace orq::astra::eval {

/**
 * @brief Boolean AND. Items: 0 lambda_z_i, 1 gamma_i.
 */
template <typename Data, typename Vector, typename EVector>
void and_b(Lane& L, int pid, Communicator* comm, const EVector& x, const EVector& y, EVector& z) {
    const size_t n = x.size();
    Frame f = take(L, Kind::AND);
    f.fit(n);
    Vector& lz = f.template vec<Data>(0);
    Vector& g = f.template vec<Data>(1);

    Vector mz(n);
    if (pid == 1) {
        // [mz]_1 = mx & ly1 ^ my & lx1 ^ lz1 ^ g1
        mz = (lz ^ g) ^ (x(0) & y(1)) ^ (y(0) & x(1));
    } else {
        // [mz]_2 = mx & my ^ mx & ly2 ^ my & lx2 ^ lz2 ^ g2
        mz = (x(0) & y(0)) ^ (x(0) & y(1)) ^ (y(0) & x(1)) ^ lz ^ g;
    }
    Vector other(n);
    comm->exchangeShares(mz, other, pid);
    z(0) = mz ^ other;
    z(1) = lz;
}

/**
 * @brief One k-input AND gate. Items: 0 lambda_z_i, 1.. the mask-product share of each subset in
 * `multi_and_subsets(k)` order.
 */
template <typename Data, typename Vector, typename EVector>
void and_b_multi_gate(Lane& L, int pid, Communicator* comm, const std::vector<EVector>& xs,
                      EVector& z) {
    const size_t k = xs.size();
    const size_t n = xs[0].size();
    const auto subsets = multi_and_subsets(k);

    Frame f = take(L, Kind::MULTI_AND);
    const size_t chunks = f.h.chunks == 0 ? 1 : f.h.chunks;
    f.fit(n / chunks);

    // share[S]: this party's share of the product of the masks of the inputs in S (the input's own
    // mask share when S has one input, P0's preprocessing otherwise).
    const uint32_t num_masks = 1u << k;
    std::vector<const Vector*> share(num_masks, nullptr);
    for (size_t s = 0; s < subsets.size(); s++) {
        share[subsets[s]] = &f.template vec<Data>(1 + s);
    }
    for (size_t j = 0; j < k; j++) {
        share[1u << j] = &xs[j](1);
    }
    std::vector<const Vector*> m(k);
    for (size_t j = 0; j < k; j++) {
        m[j] = &xs[j](0);
    }
    const Vector& lz = f.template vec<Data>(0);

    // [m_z]_i = lambda_z_i ^ XOR over S of (AND of the public m_j, j not in S) & share[S], where the
    // empty S (the AND of all m_j) is added by P2 only. One pass, no temporary vectors.
    Vector mz(n);
    std::array<Data, 8> mj{};
    for (size_t i = 0; i < n; i++) {
        for (size_t j = 0; j < k; j++) {
            mj[j] = (*m[j])[i];
        }
        Data acc = lz[i];
        for (uint32_t mask = 0; mask < num_masks; mask++) {
            Data coeff = ~Data(0);
            for (size_t j = 0; j < k; j++) {
                if (!(mask & (1u << j))) {
                    coeff &= mj[j];
                }
            }
            if (mask == 0) {
                if (pid == 2) {
                    acc ^= coeff;
                }
            } else {
                acc ^= coeff & (*share[mask])[i];
            }
        }
        mz[i] = acc;
    }

    Vector other(n);
    comm->exchangeShares(mz, other, pid);
    z(0) = mz ^ other;
    z(1) = lz;
}

/**
 * @brief Arithmetic multiplication. Items: 0 lambda_z_i, 1 gamma_i.
 */
template <typename Data, typename Vector, typename EVector>
void mult_a(Lane& L, int pid, Communicator* comm, const EVector& x, const EVector& y, EVector& z) {
    const size_t n = x.size();
    Frame f = take(L, Kind::MULT);
    f.fit(n);
    Vector& lz = f.template vec<Data>(0);
    Vector& g = f.template vec<Data>(1);

    Vector mz(n);
    if (pid == 1) {
        // [mz]_1 = - mx ly1 - my lx1 + lz1 + g1
        mz = (lz + g) - (x(0) * y(1)) - (y(0) * x(1));
    } else {
        // [mz]_2 = mx my - mx ly2 - my lx2 + lz2 + g2
        mz = (x(0) * y(0)) - (x(0) * y(1)) - (y(0) * x(1)) + lz + g;
    }
    Vector other(n);
    comm->exchangeShares(mz, other, pid);
    z(0) = mz + other;
    z(1) = lz;
}

/**
 * @brief Dot product. Items: 0 lambda_u_i, 1 gamma_i (size n / agg).
 */
template <typename Data, typename Vector, typename EVector>
void dot_product_a(Lane& L, int pid, Communicator* comm, const EVector& x, const EVector& y,
                   EVector& z, size_t agg) {
    const size_t m = x.size() / agg;
    Frame f = take(L, Kind::DOT);
    Vector& lu = f.template vec<Data>(0);
    Vector& g = f.template vec<Data>(1);

    Vector mu(m);
    if (pid == 1) {
        mu = (g + lu) - x(0).dot_product(y(1), agg) - y(0).dot_product(x(1), agg);
    } else {
        mu = x(0).dot_product(y(0), agg) - x(0).dot_product(y(1), agg) -
             y(0).dot_product(x(1), agg) + g + lu;
    }
    Vector other(m);
    comm->exchangeShares(mu, other, pid);
    z(0) = mu + other;
    z(1) = lu;
}

/**
 * @brief Division by a public constant. Items: 0 lambda_y_i, 1 lambda_e_i. No communication.
 *
 * With floor division of m and of the mask (remainders r_m, r_l in [0, c)) the result is
 * y = floor(x / c) + [r_m < r_l]. With USE_DIVISION_CORRECTION, y is lowered by one and
 * e = r_m - r_l is returned, so that floor(x / c) = y + [e >= 0] (the caller's correction).
 */
template <typename Data, typename Vector, typename EVector>
void div_const_a(Lane& L, const EVector& x, const Data& c, EVector& res, EVector& err) {
    const size_t n = x.size();
    Frame f = take(L, Kind::DIV_CONST);
    Vector my(n), me(n);
    floor_divmod(x(0), c, my, me);
#ifdef USE_DIVISION_CORRECTION
    my -= 1;
#else
    me.zero();
#endif
    res(0) = my;
    res(1) = f.template vec<Data>(0);
    err(0) = me;
    err(1) = f.template vec<Data>(1);
}

/**
 * @brief Truncation (division by c = 2^precision without an error term). Items: 0 lambda_y_i.
 * No communication.
 *
 * The result is floor(x / c) or floor(x / c) + 1, on average exactly x / c (see `div_const_a`);
 * like every share-local truncation it is far off when m wraps around, with probability about
 * |x| / 2^l.
 */
template <typename Data, typename Vector, typename EVector>
void trunc_a(Lane& L, const EVector& x, const Data& c, EVector& res) {
    const size_t n = x.size();
    Frame f = take(L, Kind::TRUNC);
    Vector my(n), rem(n);
    floor_divmod(x(0), c, my, rem);
    res(0) = my;
    res(1) = f.template vec<Data>(0);
}

/**
 * @brief Single-bit Boolean-to-arithmetic conversion. Items: 0 delta_z_i, 1 [delta_a]^A_i.
 */
template <typename Data, typename Vector, typename EVector>
void b2a_bit(Lane& L, int pid, Communicator* comm, const EVector& x, EVector& y) {
    const size_t n = x.size();
    Frame f = take(L, Kind::B2A_BIT);
    Vector& dz = f.template vec<Data>(0);
    Vector& da = f.template vec<Data>(1);

    Vector one(n, (Data)1);
    Vector mz(n);
    if (pid == 1) {
        mz = (one - x(0) * 2) * da + dz;
    } else {
        mz = x(0) + (one - x(0) * 2) * da + dz;
    }
    Vector other(n);
    comm->exchangeShares(mz, other, pid);
    y(0) = mz + other;
    y(1) = dz;
}

/**
 * @brief Multi-bit Boolean-to-arithmetic conversion. Items: 0 delta_z_i, 1 + j the share of bit j
 * of the mask for j < l - 1 (P2's holds only the l - j bits that matter, see `deal::b2a`).
 *
 * x = sum_j 2^j (m_j ^ delta_j), and m_j ^ delta_j = m_j + (1 - 2 m_j) delta_j. For the top bit,
 * 2^(l-1) (1 - 2 m) delta = 2^(l-1) delta modulo 2^l, and delta is the XOR of the top bits of the
 * two Boolean mask shares, so each online party adds 2^(l-1) times the top bit of its own share.
 */
template <typename Data, typename Vector, typename EVector>
void b2a(Lane& L, int pid, Communicator* comm, const EVector& x, EVector& y) {
    using U = std::make_unsigned_t<Data>;
    const size_t n = x.size();
    const int bits = std::numeric_limits<U>::digits;
    Frame f = take(L, Kind::B2A);
    Vector& dz = f.template vec<Data>(0);
    const Vector& mx = x(0);
    const Vector& lx = x(1);

    // mz accumulates this party's additive share of x plus its output mask, in place.
    Vector mz(n);
    for (size_t i = 0; i < n; i++) {
        U acc = static_cast<U>(dz[i]) + ((static_cast<U>(lx[i]) >> (bits - 1)) << (bits - 1));
        if (pid == 2) {
            acc += static_cast<U>(mx[i]);
        }
        mz[i] = static_cast<Data>(acc);
    }
    for (int j = 0; j + 1 < bits; j++) {
        dispatch_width(f.items[1 + j].spec.elem, [&]<typename T>() {
            using UT = std::make_unsigned_t<T>;
            const orq::Vector<T>& s = f.template vec<T>(1 + j);
            for (size_t i = 0; i < n; i++) {
                const U t = static_cast<U>(static_cast<UT>(s[i])) << j;
                const U add = ((static_cast<U>(mx[i]) >> j) & 1) ? U(0) - t : t;
                mz[i] = static_cast<Data>(static_cast<U>(mz[i]) + add);
            }
        });
    }
    Vector other(n);
    comm->exchangeShares(mz, other, pid);
    y(0) = mz + other;
    y(1) = dz;
}

/**
 * @brief The two summands of x = m + (-lambda) as Boolean sharings (see `deal::a2b_split`).
 * Items: 0 lambda'_i, this party's mask share of the mask part. No communication.
 */
template <typename Data, typename Vector, typename EVector>
void a2b_split(Lane& L, const EVector& x, EVector& mask_part, EVector& m_part) {
    Frame f = take(L, Kind::A2B_SPLIT);
    // mask part: m = 0 (mask_part(0) stays zero), this party's mask from the frame
    mask_part(1) = f.template vec<Data>(0);
    // m part: the public m, zero masks
    m_part(0) = x(0);
}

/**
 * @brief Input sharing. Items, by owner:
 *  - P0: 0 lambda_i, 1 m.
 *  - P1: P1 [0 lambda_1, 1 lambda_2], P2 [0 lambda_2].
 *  - P2: P1 [0 lambda_1], P2 [0 lambda_1, 1 lambda_2].
 */
template <typename Data, typename Vector, typename EVector>
EVector share(Lane& L, int pid, Communicator* comm, const Vector& data, int data_party,
              bool binary) {
    const size_t n = data.size();
    Frame f = take(L, Kind::INPUT);
    EVector r(n);
    if (data_party == 0) {
        r(0) = f.template vec<Data>(1);
        r(1) = f.template vec<Data>(0);
        return r;
    }
    if (pid == data_party) {
        Vector& l1 = f.template vec<Data>(0);
        Vector& l2 = f.template vec<Data>(1);
        Vector m(n);
        if (binary) {
            m = data ^ l1 ^ l2;
        } else {
            m = data + l1 + l2;
        }
        comm->sendShares(m, pid == 1 ? +1 : -1);
        r(0) = m;
        r(1) = pid == 1 ? l1 : l2;
    } else {
        Vector m(n);
        comm->receiveShares(m, data_party - pid);
        r(0) = m;
        // The non-owner's own mask is item 0 in both layouts.
        r(1) = f.template vec<Data>(0);
    }
    return r;
}

/**
 * @brief Open between P1 and P2 (they swap their masks); P1 also delivers m to P0.
 */
template <typename Data, typename Vector, typename EVector>
Vector open(int pid, Communicator* comm, const EVector& x, bool binary) {
    const size_t n = x.size();
    if (pid == 1) {
        Vector m(n);
        m = x(0);
        comm->sendShares(m, -1);
    }
    Vector mine(n), other(n);
    mine = x(1);
    comm->exchangeShares(mine, other, pid);
    Vector r(n);
    if (binary) {
        r = x(0) ^ mine ^ other;
    } else {
        r = x(0) - mine - other;
    }
    return r;
}

/**
 * @brief Open towards P1 and P2 only (P0 learns nothing; it does not take part).
 */
template <typename Data, typename Vector, typename EVector>
Vector open_p12(int pid, Communicator* comm, const EVector& x, bool binary) {
    const size_t n = x.size();
    Vector mine(n), other(n);
    mine = x(1);
    comm->exchangeShares(mine, other, pid);
    Vector r(n);
    if (binary) {
        r = x(0) ^ mine ^ other;
    } else {
        r = x(0) - mine - other;
    }
    return r;
}

}  // namespace orq::astra::eval
