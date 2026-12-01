#pragma once

/**
 * @file dealer.h
 * @brief P0's half of every ASTRA primitive: compute the preprocessing from the masks, deal it,
 * and set P0's share of the output (its masks).
 *
 * P0 never receives anything here and never waits for P1 or P2, so it runs ahead of them.
 * The item layout of each frame is documented next to the matching function in `online/eval.h`.
 */

#include <limits>

#include "../common.h"
#include "frame_builder.h"

namespace orq::astra::deal {

/**
 * @brief Boolean AND. P1: [lambda_z1, gamma_1]; P2: [lambda_z2, gamma_2].
 */
template <typename Data, typename Vector, typename EVector>
void and_b(Lane& L, const EVector& x, const EVector& y, EVector& z) {
    const size_t n = x.size();
    Deal d(L, Kind::AND, n);
    Vector lz1 = d.template prg01<Data>(n);
    Vector g1 = d.template prg01<Data>(n);
    Vector lz2 = d.template prg02<Data>(n);
    Vector lx = x(0) ^ x(1);
    Vector ly = y(0) ^ y(1);
    Vector g2 = (lx & ly) ^ g1;
    d.send2(g2);
    d.commit();
    z(0) = lz1;
    z(1) = lz2;
}

/**
 * @brief One k-input AND gate (2 <= k <= multi_and_arity()).
 * P1: [lambda_z1, t_1 for each subset]; P2: [lambda_z2, t_2 for each subset].
 *
 * @param call_len Rows of one runtime batch; the inputs are a whole number of batches.
 */
template <typename Data, typename Vector, typename EVector>
void and_b_multi_gate(Lane& L, const std::vector<EVector>& xs, EVector& z, size_t call_len) {
    const size_t k = xs.size();
    const size_t n = xs[0].size();
    const auto subsets = multi_and_subsets(k);
    const uint32_t chunks = call_len == 0 ? 1 : static_cast<uint32_t>(n / call_len);

    Deal d(L, Kind::MULTI_AND, call_len == 0 ? n : call_len, chunks);
    Vector lz1 = d.template prg01<Data>(n);
    std::vector<Vector> t1;
    t1.reserve(subsets.size());
    for (size_t s = 0; s < subsets.size(); s++) {
        t1.push_back(d.template prg01<Data>(n));
    }
    Vector lz2 = d.template prg02<Data>(n);

    std::vector<Vector> lambda;
    lambda.reserve(k);
    for (size_t j = 0; j < k; j++) {
        lambda.push_back(xs[j](0) ^ xs[j](1));
    }
    for (size_t s = 0; s < subsets.size(); s++) {
        Vector t(n);
        bool first = true;
        for (size_t j = 0; j < k; j++) {
            if (subsets[s] & (1u << j)) {
                if (first) {
                    t = lambda[j];
                    first = false;
                } else {
                    t = t & lambda[j];
                }
            }
        }
        Vector t2 = t ^ t1[s];
        d.send2(t2);
    }
    d.commit();
    z(0) = lz1;
    z(1) = lz2;
}

/**
 * @brief Arithmetic multiplication. P1: [lambda_z1, gamma_1]; P2: [lambda_z2, gamma_2].
 */
template <typename Data, typename Vector, typename EVector>
void mult_a(Lane& L, const EVector& x, const EVector& y, EVector& z) {
    const size_t n = x.size();
    Deal d(L, Kind::MULT, n);
    Vector lz1 = d.template prg01<Data>(n);
    Vector g1 = d.template prg01<Data>(n);
    Vector lz2 = d.template prg02<Data>(n);
    Vector lx = x(0) + x(1);
    Vector ly = y(0) + y(1);
    Vector g2 = lx * ly - g1;
    d.send2(g2);
    d.commit();
    z(0) = lz1;
    z(1) = lz2;
}

/**
 * @brief Dot product over groups of `agg` rows. P1: [lambda_u1, gamma_1]; P2: [lambda_u2,
 * gamma_2], all of size n / agg.
 */
template <typename Data, typename Vector, typename EVector>
void dot_product_a(Lane& L, const EVector& x, const EVector& y, EVector& z, size_t agg) {
    const size_t m = x.size() / agg;
    Deal d(L, Kind::DOT);
    Vector lu1 = d.template prg01<Data>(m);
    Vector g1 = d.template prg01<Data>(m);
    Vector lu2 = d.template prg02<Data>(m);
    Vector lp = x(0) + x(1);
    Vector lq = y(0) + y(1);
    Vector g2 = lp.dot_product(lq, agg) - g1;
    d.send2(g2);
    d.commit();
    z(0) = lu1;
    z(1) = lu2;
}

/**
 * @brief Division by a public constant. P1: [lambda_y1, lambda_e1]; P2: [lambda_y2, lambda_e2].
 */
template <typename Data, typename Vector, typename EVector>
void div_const_a(Lane& L, const EVector& x, const Data& c, EVector& res, EVector& err) {
    const size_t n = x.size();
    Deal d(L, Kind::DIV_CONST);
    Vector lx = x(0) + x(1);
    Vector ly(n), le(n);
    floor_divmod(lx, c, ly, le);
#ifndef USE_DIVISION_CORRECTION
    le.zero();
#endif
    Vector ly1 = d.template prg01<Data>(n);
    Vector le1 = d.template prg01<Data>(n);
    Vector ly2 = ly - ly1;
    Vector le2 = le - le1;
    d.send2(ly2);
    d.send2(le2);
    d.commit();
    res(0) = ly1;
    res(1) = ly2;
    err(0) = le1;
    err(1) = le2;
}

/**
 * @brief Truncation (division by c = 2^precision without an error term). P1: [lambda_y1];
 * P2: [lambda_y2].
 */
template <typename Data, typename Vector, typename EVector>
void trunc_a(Lane& L, const EVector& x, const Data& c, EVector& res) {
    const size_t n = x.size();
    Deal d(L, Kind::TRUNC);
    Vector lx = x(0) + x(1);
    Vector ly(n), le(n);
    floor_divmod(lx, c, ly, le);
    Vector ly1 = d.template prg01<Data>(n);
    Vector ly2 = ly - ly1;
    d.send2(ly2);
    d.commit();
    res(0) = ly1;
    res(1) = ly2;
}

/**
 * @brief Single-bit Boolean-to-arithmetic conversion (input masked to its lowest bit).
 * P1: [delta_z1, [delta_a]^A_1]; P2: [delta_z2, [delta_a]^A_2].
 */
template <typename Data, typename Vector, typename EVector>
void b2a_bit(Lane& L, const EVector& x, EVector& y) {
    const size_t n = x.size();
    Deal d(L, Kind::B2A_BIT);
    Vector dz1 = d.template prg01<Data>(n);
    Vector da1 = d.template prg01<Data>(n);
    Vector dz2 = d.template prg02<Data>(n);
    Vector da = x(0) ^ x(1);
    Vector da2 = da - da1;
    d.send2(da2);
    d.commit();
    y(0) = dz1;
    y(1) = dz2;
}

/**
 * @brief Send the low `bits` bits of every element of `v` to P2, in the narrowest element type
 * that holds them.
 */
template <typename V>
void send2_low_bits(Deal& d, const V& v, size_t bits) {
    dispatch_width(bytes_for_bits(bits), [&]<typename T>() {
        orq::Vector<T> narrow(v.size());
        for (size_t i = 0; i < v.size(); i++) {
            narrow[i] = static_cast<T>(v[i]);
        }
        d.send2(narrow);
    });
}

/**
 * @brief Multi-bit Boolean-to-arithmetic conversion.
 * P1: [delta_z1, [delta_a,j]^A_1 for j < l - 1]; P2: [delta_z2, [delta_a,j]^A_2 for j < l - 1].
 *
 * Bit j enters the result multiplied by 2^j, so only its arithmetic share modulo 2^(l - j)
 * matters: P2's is sent in the narrowest type holding l - j bits (a third less data than whole
 * words for 32-, 64- and 128-bit values). The top bit needs no preprocessing (see `eval::b2a`).
 */
template <typename Data, typename Vector, typename EVector>
void b2a(Lane& L, const EVector& x, EVector& y) {
    const size_t n = x.size();
    const int bits = std::numeric_limits<std::make_unsigned_t<Data>>::digits;
    Deal d(L, Kind::B2A);
    Vector dz1 = d.template prg01<Data>(n);
    Vector dz2 = d.template prg02<Data>(n);
    Vector da = x(0) ^ x(1);
    for (int j = 0; j + 1 < bits; j++) {
        Vector a1 = d.template prg01<Data>(n);
        Vector a2 = ((da >> j) & 1) - a1;
        send2_low_bits(d, a2, bits - j);
    }
    d.commit();
    y(0) = dz1;
    y(1) = dz2;
}

/**
 * @brief The two summands of an arithmetic x = m + (-lambda) as Boolean sharings, for a2b's adder.
 *  - The mask part -lambda (known to P0): m = 0 and masks lambda'_1, lambda'_2 with
 *    lambda'_1 ^ lambda'_2 = -lambda. P1: [lambda'_1] (PRG); P2: [lambda'_2] (sent).
 *  - The m part (known to P1 and P2): m with zero masks; nothing to deal.
 */
template <typename Data, typename Vector, typename EVector>
void a2b_split(Lane& L, const EVector& x, EVector& mask_part, EVector& m_part) {
    const size_t n = x.size();
    Deal d(L, Kind::A2B_SPLIT);
    Vector l1 = d.template prg01<Data>(n);
    Vector zero(n);
    Vector neg_lambda = zero - x(0) - x(1);
    Vector l2 = neg_lambda ^ l1;
    d.send2(l2);
    d.commit();
    mask_part(0) = l1;
    mask_part(1) = l2;
    (void)m_part;  // zero masks: P0's components stay zero
}

/**
 * @brief Input sharing (arithmetic or Boolean) of `data` owned by `data_party`.
 *  - owner P0: P1 [lambda_1, m], P2 [lambda_2, m]; P0 sends m = x + lambda_1 + lambda_2.
 *  - owner P1: P1 [lambda_1, lambda_2], P2 [lambda_2]; P1 sends m to P2 online.
 *  - owner P2: P1 [lambda_1], P2 [lambda_1, lambda_2]; P2 sends m to P1 online.
 */
template <typename Data, typename Vector, typename EVector>
EVector share(Lane& L, const Vector& data, int data_party, bool binary) {
    const size_t n = data.size();
    Deal d(L, Kind::INPUT, 0, 1, binary ? FLAG_BINARY : 0);
    EVector r(n);
    if (data_party == 0) {
        Vector l1 = d.template prg01<Data>(n);
        Vector l2 = d.template prg02<Data>(n);
        Vector m = binary ? (data ^ l1 ^ l2) : (data + l1 + l2);
        d.send1(m);
        d.send2(m);
        r(0) = l1;
        r(1) = l2;
    } else if (data_party == 1) {
        Vector l1 = d.template prg01<Data>(n);
        Vector l2 = d.template prg012<Data>(n);
        r(0) = l1;
        r(1) = l2;
    } else {
        Vector l1 = d.template prg012<Data>(n);
        Vector l2 = d.template prg02<Data>(n);
        r(0) = l1;
        r(1) = l2;
    }
    d.commit();
    return r;
}

/**
 * @brief Open: P0 receives the masked value from P1 and removes its masks.
 */
template <typename Data, typename Vector, typename EVector>
Vector open(Communicator* comm, const EVector& x, bool binary) {
    const size_t n = x.size();
    Vector m(n);
    comm->receiveShares(m, +1);
    Vector r(n);
    if (binary) {
        r = m ^ x(0) ^ x(1);
    } else {
        r = m - x(0) - x(1);
    }
    return r;
}

}  // namespace orq::astra::deal
