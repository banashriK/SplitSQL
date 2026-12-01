#pragma once

/**
 * @file astra_3pc.h
 * @brief The ASTRA 3-party semi-honest protocol (Chaudhari, Choudhury, Patra, Suresh).
 *
 * P0 is the offline helper: it holds only masks, deals all preprocessing, and takes no part in the
 * online phase. P1 and P2 evaluate the circuit online.
 *
 * The two halves of every primitive live apart:
 *  - `offline/dealer.h`: P0's half (compute and deal the preprocessing),
 *  - `online/eval.h`: P1's and P2's half (take the preprocessing, compute, exchange),
 * and `preproc/` moves the preprocessing from one to the other in windows (see `session.h`).
 * This class only dispatches on the party.
 */

#include <cassert>
#include <set>
#include <stdexcept>
#include <vector>

#include "common.h"
#include "core/protocols/protocol.h"
#include "core/protocols/protocol_factory.h"
#include "offline/dealer.h"
#include "online/eval.h"

namespace orq {

/**
 * @tparam Data Plaintext data type.
 * @tparam Share ASTRA share type.
 * @tparam Vector Data container type.
 * @tparam EVector Share container type.
 */
template <typename Data, typename Share, typename Vector, typename EVector>
class ASTRA_3PC : public Protocol<Data, Share, Vector, EVector> {
   public:
    static constexpr int parties_num = 3;

    ASTRA_3PC(PartyID _partyID, WorkerConfig wc, Communicator* _communicator,
              random::RandomnessManager* _randomnessManager)
        : Protocol<Data, Share, Vector, EVector>(_communicator, _randomnessManager, _partyID, 3,
                                                 2) {
        // ASTRA has a custom share distribution: override the default mappings.
        this->generatePartyShareMappings();
        this->generateSharePartyMappings();

        auto& session = astra::Session::get();
        session.init_lane(wc, _partyID, _communicator, _randomnessManager);
        lane_ = &session.lane(wc.worker_id);
    }

    /**
     * @brief Share mapping (share ids L1 = 0, L2 = 1, m = 2):
     * P0: (L1, L2), P1: (m, L1), P2: (m, L2).
     */
    void generatePartyShareMappings() override {
        this->partyShareMap.clear();
        this->partyShareMap.push_back({0, 1});
        this->partyShareMap.push_back({2, 0});
        this->partyShareMap.push_back({2, 1});
    }

    // ---------------------------------------------------------------- arithmetic

    void multiply_a(const EVector& x, const EVector& y, EVector& z) override {
        if (dealer()) {
            astra::deal::mult_a<Data, Vector, EVector>(*lane_, x, y, z);
        } else {
            astra::eval::mult_a<Data, Vector, EVector>(*lane_, pid(), comm(), x, y, z);
        }
        this->handle_precision(x, y, z);
        this->truncate(z);
    }

    void dot_product_a(const EVector& x, const EVector& y, EVector& z,
                       const size_t aggSize = 0) override {
        if (dealer()) {
            astra::deal::dot_product_a<Data, Vector, EVector>(*lane_, x, y, z, aggSize);
        } else {
            astra::eval::dot_product_a<Data, Vector, EVector>(*lane_, pid(), comm(), x, y, z,
                                                              aggSize);
        }
        this->handle_precision(x, y, z);
        this->truncate(z);
    }

    std::pair<EVector, EVector> div_const_a(const EVector& x, const Data c) override {
        EVector res(x.size()), err(x.size());
        if (dealer()) {
            astra::deal::div_const_a<Data, Vector, EVector>(*lane_, x, c, res, err);
        } else {
            astra::eval::div_const_a<Data, Vector, EVector>(*lane_, x, c, res, err);
        }
        return {res, err};
    }

    /**
     * @brief Fixed-point truncation: division by 2^precision without the error term.
     *
     * The base implementation calls `div_const_a` and drops its error term, which with
     * USE_DIVISION_CORRECTION leaves the result one lower than floor(x / 2^p) whenever the
     * correction would have added one (e.g. 0 * 0 truncated to -1, and every exact product one
     * unit low), and makes P0 send the unused error masks. This variant returns floor(x / 2^p) or
     * one more, on average exactly x / 2^p, and deals only the result masks.
     */
    void truncate(EVector& x) override {
        if constexpr (!std::integral<Data>) {
            return;
        } else {
            const int precision = x.getPrecision();
            if (precision == 0) {
                return;
            }
            const Data divisor = Data(1) << precision;
            EVector res(x.size());
            if (dealer()) {
                astra::deal::trunc_a<Data, Vector, EVector>(*lane_, x, divisor, res);
            } else {
                astra::eval::trunc_a<Data, Vector, EVector>(*lane_, x, divisor, res);
            }
            x = res;
            x.setPrecision(precision);
        }
    }

    // ---------------------------------------------------------------- Boolean

    void and_b(const EVector& x, const EVector& y, EVector& z) override {
        if (dealer()) {
            astra::deal::and_b<Data, Vector, EVector>(*lane_, x, y, z);
        } else {
            astra::eval::and_b<Data, Vector, EVector>(*lane_, pid(), comm(), x, y, z);
        }
    }

    /**
     * @brief AND of any number of inputs, as a tree of `multi_and_arity()`-input gates (A, see
     * `-astra-and-arity`): log_A(k) online rounds instead of k - 1. The gates of one tree level
     * run as one stacked gate.
     */
    void and_b_multi(std::vector<EVector>& xs, EVector& z) override {
        assert(xs.size() >= 1);
        if (xs.size() == 1) {
            z = xs[0];
            return;
        }
        const size_t A = astra::multi_and_arity();

        std::vector<EVector> level = xs;
        while (level.size() > 1) {
            const size_t chunk = level[0].size();

            std::vector<std::vector<EVector>> full;
            std::vector<EVector> leftover;
            for (size_t i = 0; i < level.size(); i += A) {
                const size_t n = std::min(A, level.size() - i);
                if (n == A) {
                    full.emplace_back(level.begin() + i, level.begin() + i + n);
                } else {
                    leftover.assign(level.begin() + i, level.begin() + i + n);
                }
            }

            std::vector<EVector> next;
            if (!full.empty()) {
                std::vector<EVector> roles;
                roles.reserve(A);
                for (size_t r = 0; r < A; r++) {
                    EVector role(chunk);
                    role = full[0][r];
                    for (size_t c = 1; c < full.size(); c++) {
                        role.concatenate(full[c][r]);
                    }
                    roles.push_back(std::move(role));
                }
                EVector out(full.size() * chunk);
                multi_gate(roles, out, chunk);
                for (size_t c = 0; c < full.size(); c++) {
                    next.push_back(out.slice(c * chunk, (c + 1) * chunk));
                }
            }
            if (leftover.size() == 1) {
                next.push_back(leftover[0]);
            } else if (leftover.size() >= 2) {
                EVector out(chunk);
                multi_gate(leftover, out, chunk);
                next.push_back(out);
            }
            level = std::move(next);
        }
        z = level[0];
    }

    void not_b(const EVector& x, EVector& y) override {
        y = x;
        if (!dealer()) {
            y(0) = ~x(0);
        }
    }

    void not_b_1(const EVector& x, EVector& y) override { y = !(x & 1); }

    // ---------------------------------------------------------------- conversions

    void b2a_bit(const EVector& x, EVector& y) override {
        EVector xm(x.size());
        xm = x;
        xm.setPrecision(0);
        xm.mask(1);
        if (dealer()) {
            astra::deal::b2a_bit<Data, Vector, EVector>(*lane_, xm, y);
        } else {
            astra::eval::b2a_bit<Data, Vector, EVector>(*lane_, pid(), comm(), xm, y);
        }
    }

    void b2a(const EVector& x, EVector& y) override {
        EVector xm(x.size());
        xm = x;
        xm.setPrecision(0);
        if (dealer()) {
            astra::deal::b2a<Data, Vector, EVector>(*lane_, xm, y);
        } else {
            astra::eval::b2a<Data, Vector, EVector>(*lane_, pid(), comm(), xm, y);
        }
        y.matchPrecision(x);
    }

    /**
     * @brief Boolean sharings of the two summands of x = m - (lambda_1 + lambda_2): the mask part
     * (known to P0: dealt offline, P0 -> P2 only) and m (known to P1 and P2: shared with zero
     * masks). No online communication.
     */
    std::pair<EVector, EVector> redistribute_shares_b(const EVector& x) override {
        EVector mask_part(x.size()), m_part(x.size());
        if (dealer()) {
            astra::deal::a2b_split<Data, Vector, EVector>(*lane_, x, mask_part, m_part);
        } else {
            astra::eval::a2b_split<Data, Vector, EVector>(*lane_, x, mask_part, m_part);
        }
        return {mask_part, m_part};
    }

    /**
     * @brief Not used by ASTRA's operators (the generic sharded-permutation code that calls it is
     * replaced by ASTRA's own shuffles).
     */
    void reshare(EVector&, const std::set<int>, bool) override {
        throw std::logic_error("ASTRA_3PC::reshare is not supported");
    }

    // ---------------------------------------------------------------- sharing and opening

    EVector secret_share_b_internal(const Vector& data, const PartyID& data_party = 0) override {
        return share(data, data_party, true);
    }

    EVector secret_share_a_internal(const Vector& data, const PartyID& data_party = 0) override {
        return share(data, data_party, false);
    }

    Vector internal_open_a(const EVector& shares) override { return open(shares, false); }

    Vector internal_open_b(const EVector& shares) override { return open(shares, true); }

    /**
     * @brief A sharing of a value the parties in `who_knows` know (empty = everyone): m = x on P1
     * and P2, zero masks. This needs P1 and P2 to know x; P0 does not need to (its shares are
     * the zero masks).
     *
     * A group without both P1 and P2 (e.g. {0, 1}) would have to put x into a mask instead, and
     * whether that mask is -x or x depends on the encoding, which this interface does not give.
     * No ASTRA code path asks for such a group, so it is refused rather than shared wrongly
     * (the other online party would hold an m that disagrees with the knowing one's).
     */
    EVector public_share(const Vector& x, const std::set<PartyID>& who_knows) override {
        if (!who_knows.empty() && !(who_knows.contains(1) && who_knows.contains(2))) {
            throw std::logic_error(
                "ASTRA_3PC::public_share: the value must be known to both P1 and P2");
        }
        auto size = x.size();
        auto zero1 = Vector(size);
        auto zero2 = Vector(size);
        switch (this->partyID) {
            case 0:
                return std::vector<Vector>({zero1, zero2});
            case 1:
                return std::vector<Vector>({x, zero1});
            case 2:
                return std::vector<Vector>({x, zero2});
            default:
                throw std::runtime_error("Invalid party ID");
        }
    }

    // ---------------------------------------------------------------- local helpers

    Data reconstruct_from_a(const std::vector<Share>& shares) override {
        return shares[1][0] - shares[1][1] - shares[2][1];
    }
    Vector reconstruct_from_a(const std::vector<EVector>& shares) override {
        return shares[1](0) - shares[1](1) - shares[2](1);
    }
    Data reconstruct_from_b(const std::vector<Share>& shares) override {
        return shares[1][0] ^ shares[1][1] ^ shares[2][1];
    }
    Vector reconstruct_from_b(const std::vector<EVector>& shares) override {
        return shares[1](0) ^ shares[1](1) ^ shares[2](1);
    }

    std::vector<EVector> get_shares_a(const Vector& data) override {
        Vector share_1(data.size()), share_2(data.size());
        this->randomnessManager->localPRG->getNext(share_1);
        this->randomnessManager->localPRG->getNext(share_2);
        auto share_3 = data + share_1 + share_2;
        return {std::vector<Vector>({share_1, share_2}), std::vector<Vector>({share_3, share_1}),
                std::vector<Vector>({share_3, share_2})};
    }

    std::vector<EVector> get_shares_b(const Vector& data) override {
        Vector share_1(data.size()), share_2(data.size());
        this->randomnessManager->localPRG->getNext(share_1);
        this->randomnessManager->localPRG->getNext(share_2);
        auto share_3 = data ^ share_1 ^ share_2;
        return {std::vector<Vector>({share_1, share_2}), std::vector<Vector>({share_3, share_1}),
                std::vector<Vector>({share_3, share_2})};
    }

   private:
    bool dealer() const { return this->partyID == 0; }
    int pid() const { return this->partyID; }
    Communicator* comm() const { return this->communicator; }

    void multi_gate(const std::vector<EVector>& xs, EVector& z, size_t call_len) {
        if (dealer()) {
            astra::deal::and_b_multi_gate<Data, Vector, EVector>(*lane_, xs, z, call_len);
        } else {
            astra::eval::and_b_multi_gate<Data, Vector, EVector>(*lane_, pid(), comm(), xs, z);
        }
    }

    EVector share(const Vector& data, int data_party, bool binary) {
        if (dealer()) {
            return astra::deal::share<Data, Vector, EVector>(*lane_, data, data_party, binary);
        }
        return astra::eval::share<Data, Vector, EVector>(*lane_, pid(), comm(), data, data_party,
                                                         binary);
    }

    Vector open(const EVector& x, bool binary) {
        if (dealer()) {
            return astra::deal::open<Data, Vector, EVector>(comm(), x, binary);
        }
        return astra::eval::open<Data, Vector, EVector>(pid(), comm(), x, binary);
    }

    astra::Lane* lane_ = nullptr;
};

template <template <typename> class Share, template <typename> class Vector,
          template <typename> class EVector>
using ASTRA_3PC_Factory = DefaultProtocolFactory<ASTRA_3PC, Share, Vector, EVector>;

}  // namespace orq
