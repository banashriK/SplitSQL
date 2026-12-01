#pragma once

/**
 * @file frame_builder.h
 * @brief P0's tool for dealing one frame.
 *
 * A primitive's dealing code declares, item by item, what P1 and P2 receive:
 *
 *     Deal d(lane, Kind::AND, rows);
 *     auto lz1 = d.prg01<T>(n);   // P1 item 0: expanded by P1 from the key it shares with P0
 *     auto g1  = d.prg01<T>(n);   // P1 item 1
 *     auto lz2 = d.prg02<T>(n);   // P2 item 0
 *     d.send2(g ^ g1);            // P2 item 1: sent by P0
 *     d.commit();
 *
 * The item lists of P1 and P2 are independent; the evaluation code reads them by position.
 * PRG items return the values to P0 (except group {1,2}, which P0 does not know); only their
 * description is sent.
 */

#include <stdexcept>
#include <vector>

#include "../preproc/frame.h"
#include "../preproc/lane.h"
#include "../preproc/prg.h"
#include "../preproc/session.h"

namespace orq::astra {

class Deal {
   public:
    /**
     * @param lane The dealing worker's lane.
     * @param kind What the frame is for.
     * @param call_len Rows per chunk of the gate's vectors (for prefix replay; 0 if not row-shaped).
     * @param chunks Number of `call_len`-row pieces the gate's vectors consist of.
     * @param flags `FrameFlags`.
     */
    Deal(Lane& lane, Kind kind, size_t call_len = 0, uint32_t chunks = 1, uint16_t flags = 0)
        : L_(lane) {
        h_.magic = FRAME_MAGIC;
        h_.kind = static_cast<uint16_t>(kind);
        h_.flags = flags;
        h_.chunks = chunks;
        h_.op = service::op_sequence.load();
        h_.nonce = Session::get().next_nonce(lane);
        h_.call_len = call_len;
    }

    Deal(const Deal&) = delete;
    Deal& operator=(const Deal&) = delete;

    ~Deal() noexcept(false) {
        if (!committed_ && std::uncaught_exceptions() == 0) {
            throw std::logic_error("ASTRA Deal destroyed without commit()");
        }
    }

    // ---- PRG items ----

    template <typename T>
    Vector<T> prg01(size_t n, uint64_t mod = 0) {
        return prg<T>(Group::P01, n, mod, true, false);
    }
    template <typename T>
    Vector<T> prg02(size_t n, uint64_t mod = 0) {
        return prg<T>(Group::P02, n, mod, false, true);
    }
    /** @brief Known to all three parties; an item for both P1 and P2. */
    template <typename T>
    Vector<T> prg012(size_t n, uint64_t mod = 0) {
        return prg<T>(Group::P012, n, mod, true, true);
    }
    /** @brief Known to P1 and P2 only; P0 just numbers it. */
    template <typename T>
    void prg12(size_t n, uint64_t mod = 0) {
        add_prg_spec(Group::P12, elem_size<T>(), n, mod ? Post::MOD : Post::NONE, mod, true, true);
    }

    std::vector<int> perm01(size_t n) { return perm(Group::P01, n, true, false); }
    std::vector<int> perm02(size_t n) { return perm(Group::P02, n, false, true); }
    void perm12(size_t n) { add_prg_spec(Group::P12, 4, n, Post::PERM, 0, true, true); }

    // ---- sent items ----

    template <typename T>
    void send1(const Vector<T>& v) {
        add_recv(1, v);
    }
    template <typename T>
    void send2(const Vector<T>& v) {
        add_recv(2, v);
    }
    void send1_perm(const std::vector<int>& p) { add_recv_perm(1, p); }
    void send2_perm(const std::vector<int>& p) { add_recv_perm(2, p); }

    /**
     * @brief Write the frame to both online parties' streams.
     */
    void commit() {
        if (committed_) {
            throw std::logic_error("ASTRA Deal committed twice");
        }
        committed_ = true;
        size_t b1 = write(*L_.to1, spec_[1], pay_[1]);
        size_t b2 = write(*L_.to2, spec_[2], pay_[2]);
        Session::get().note_dealt(b1, b2);
        Session::get().note_sent(static_cast<Kind>(h_.kind), sent_bytes(spec_[1]),
                                 sent_bytes(spec_[2]));
    }

   private:
    struct Payload {
        ItemData data;
    };

    uint32_t next_gseq(Group g) { return gseq_[static_cast<size_t>(g)]++; }

    void add_prg_spec(Group g, uint8_t elem, size_t n, Post post, uint64_t arg, bool to1,
                      bool to2, uint32_t* gseq_out = nullptr) {
        ItemSpec s{};
        s.source = static_cast<uint8_t>(Source::PRG);
        s.group = static_cast<uint8_t>(g);
        s.elem = elem;
        s.post = static_cast<uint8_t>(post);
        s.gseq = next_gseq(g);
        s.count = n;
        s.arg = arg;
        if (to1) spec_[1].push_back(s);
        if (to2) spec_[2].push_back(s);
        if (gseq_out) *gseq_out = s.gseq;
    }

    template <typename T>
    Vector<T> prg(Group g, size_t n, uint64_t mod, bool to1, bool to2) {
        uint32_t gseq = 0;
        add_prg_spec(g, elem_size<T>(), n, mod ? Post::MOD : Post::NONE, mod, to1, to2, &gseq);
        Vector<T> v(n);
        keystream(L_.keys, g, h_.nonce, gseq, v.data(), n * sizeof(T));
        if (mod) {
            reduce_mod(v.data(), n, mod);
        }
        return v;
    }

    std::vector<int> perm(Group g, size_t n, bool to1, bool to2) {
        uint32_t gseq = 0;
        add_prg_spec(g, 4, n, Post::PERM, 0, to1, to2, &gseq);
        return keystream_perm(L_.keys, g, h_.nonce, gseq, n);
    }

    template <typename T>
    void add_recv(int party, const Vector<T>& v) {
        ItemSpec s{};
        s.source = static_cast<uint8_t>(Source::RECV);
        s.elem = elem_size<T>();
        s.count = v.size();
        spec_[party].push_back(s);
        using U = typename int_of_width<sizeof(T)>::type;
        Payload p;
        // Contiguous copy: `v` may be a batch or a mapped view.
        Vector<U> c(v.size());
        for (size_t i = 0; i < v.size(); i++) c[i] = static_cast<U>(v[i]);
        p.data.template emplace<Vector<U>>(c);
        pay_[party].push_back(std::move(p));
    }

    void add_recv_perm(int party, const std::vector<int>& perm) {
        ItemSpec s{};
        s.source = static_cast<uint8_t>(Source::RECV);
        s.elem = 4;
        s.post = static_cast<uint8_t>(Post::PERM);
        s.count = perm.size();
        spec_[party].push_back(s);
        Payload p;
        p.data = perm;
        pay_[party].push_back(std::move(p));
    }

    /**
     * @brief Bytes that travel for a frame: header, item descriptions and RECV payloads.
     */
    static size_t sent_bytes(const std::vector<ItemSpec>& specs) {
        size_t b = sizeof(FrameHeader) + specs.size() * sizeof(ItemSpec);
        for (auto& s : specs) {
            if (static_cast<Source>(s.source) == Source::RECV) b += s.count * s.elem;
        }
        return b;
    }

    size_t write(StreamWriter& w, const std::vector<ItemSpec>& specs,
                 const std::vector<Payload>& pays) {
        FrameHeader h = h_;
        h.n_items = static_cast<uint32_t>(specs.size());
        w.put_value(h);
        w.put(specs.data(), specs.size() * sizeof(ItemSpec));
        size_t bytes = sizeof(FrameHeader);
        for (auto& s : specs) bytes += s.count * s.elem;
        for (auto& p : pays) {
            std::visit(
                [&](auto& v) {
                    using V = std::decay_t<decltype(v)>;
                    if constexpr (std::is_same_v<V, std::vector<int>>) {
                        w.put(v.data(), v.size() * sizeof(int));
                    } else if constexpr (!std::is_same_v<V, std::monostate>) {
                        w.put(v.data(), v.size() * sizeof(typename V::value_type));
                    }
                },
                p.data);
        }
        return bytes;
    }

    Lane& L_;
    FrameHeader h_{};
    uint32_t gseq_[NUM_GROUPS] = {};
    std::vector<ItemSpec> spec_[3];
    std::vector<Payload> pay_[3];
    bool committed_ = false;
};

}  // namespace orq::astra
