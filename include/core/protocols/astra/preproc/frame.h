#pragma once

/**
 * @file frame.h
 * @brief The unit of ASTRA preprocessing: a frame.
 *
 * P0 (the dealer) produces one frame per gate call, for each of the two online parties. A frame is
 * a header followed by a list of items. Each item is either
 *  - PRG: values the receiving party expands itself from a key it shares with P0 (or with the other
 *    online party), so only the item's description travels, or
 *  - RECV: values P0 computed and sends.
 *
 * Because the header lists every PRG draw, the online parties load frames without knowing which
 * primitive produced them: the loader in `loader.h` is the same for every gate.
 *
 * The item list of P1 and the item list of P2 are independent; the evaluation code of a primitive
 * knows what item i means for each party.
 */

#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "core/containers/vector.h"

namespace orq::astra {

/**
 * @brief Which parties share the key a PRG item is expanded from.
 */
enum class Group : uint8_t { P01 = 1, P02 = 2, P012 = 3, P12 = 4 };
constexpr int NUM_GROUPS = 5;  // index 0 unused

enum class Source : uint8_t { PRG = 0, RECV = 1 };

/**
 * @brief Transform applied to PRG output after expansion, identically by P0 and the receiver.
 *  - MOD: reduce each value into [0, arg).
 *  - PERM: the item is a permutation of [0, count), stored as `std::vector<int>`.
 */
enum class Post : uint8_t { NONE = 0, MOD = 1, PERM = 2 };

/**
 * @brief What produced a frame. Checked when the online phase takes a frame, so a divergence
 * between the dealer's and the evaluator's gate sequence is reported precisely.
 */
enum class Kind : uint16_t {
    END = 0,  // window marker, carries no items
    AND,
    MULTI_AND,
    MULT,
    DOT,
    DIV_CONST,
    B2A_BIT,
    B2A,
    INPUT,
    SHUFFLE,
    PERM_APPLY,
    COMPOSE,
    REMASK,
    TRUNC,
    A2B_SPLIT,
    RANK_B2A,
    PERM_APPLY_COLUMNS,
    NUM_KINDS
};

inline const char* kind_name(Kind k) {
    static const char* names[] = {"END",        "AND",       "MULTI_AND",         "MULT",
                                  "DOT",        "DIV_CONST", "B2A_BIT",           "B2A",
                                  "INPUT",      "SHUFFLE",   "PERM_APPLY",        "COMPOSE",
                                  "REMASK",     "TRUNC",     "A2B_SPLIT",         "RANK_B2A",
                                  "PERM_APPLY_COLUMNS"};
    static_assert(sizeof(names) / sizeof(names[0]) == static_cast<size_t>(Kind::NUM_KINDS));
    auto i = static_cast<size_t>(k);
    return i < static_cast<size_t>(Kind::NUM_KINDS) ? names[i] : "?";
}

/**
 * @brief Frame header flags.
 */
enum FrameFlags : uint16_t { FLAG_BINARY = 1, FLAG_BINARY_PERM = 2 };

/**
 * @brief Wire description of one item.
 */
struct ItemSpec {
    uint8_t source;  // Source
    uint8_t group;   // Group (PRG items)
    uint8_t elem;    // bytes per element: 1, 2, 4, 8 or 16
    uint8_t post;    // Post
    uint32_t gseq;   // PRG: index of this item among the frame's items of the same group
    uint64_t count;  // number of elements
    uint64_t arg;    // Post::MOD: the modulus
};
static_assert(sizeof(ItemSpec) == 24);

/**
 * @brief Wire header of one frame.
 */
struct FrameHeader {
    uint32_t magic;
    uint16_t kind;   // Kind
    uint16_t flags;  // FrameFlags
    uint32_t n_items;
    uint32_t chunks;    // the gate's vectors are `chunks` pieces of `call_len` rows (see fit())
    uint64_t op;        // runtime operation id the frame belongs to
    uint64_t nonce;     // unique per (lane, frame); keys the PRG items
    uint64_t call_len;  // rows per chunk when dealt
};
static_assert(sizeof(FrameHeader) == 40);

constexpr uint32_t FRAME_MAGIC = 0x52545341;  // "ASTR"

/**
 * @brief Payload of an item once loaded. Numeric items are `Vector<T>` for the element width;
 * permutations are `std::vector<int>`.
 */
using ItemData = std::variant<std::monostate, Vector<int8_t>, Vector<int16_t>, Vector<int32_t>,
                              Vector<int64_t>, Vector<__int128_t>, std::vector<int>>;

template <typename T>
constexpr uint8_t elem_size() {
    static_assert(sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8 ||
                  sizeof(T) == 16);
    return static_cast<uint8_t>(sizeof(T));
}

/**
 * @brief The signed integer type of a given width, i.e. the `Vector` alternative that holds it.
 */
template <size_t W>
struct int_of_width;
template <>
struct int_of_width<1> {
    using type = int8_t;
};
template <>
struct int_of_width<2> {
    using type = int16_t;
};
template <>
struct int_of_width<4> {
    using type = int32_t;
};
template <>
struct int_of_width<8> {
    using type = int64_t;
};
template <>
struct int_of_width<16> {
    using type = __int128_t;
};

/**
 * @brief Call `f.template operator()<T>()` with T the integer type of width `elem`.
 */
template <typename F>
decltype(auto) dispatch_width(uint8_t elem, F&& f) {
    switch (elem) {
        case 1:
            return f.template operator()<int8_t>();
        case 2:
            return f.template operator()<int16_t>();
        case 4:
            return f.template operator()<int32_t>();
        case 8:
            return f.template operator()<int64_t>();
        case 16:
            return f.template operator()<__int128_t>();
        default:
            throw std::runtime_error("ASTRA preprocessing: bad element width " +
                                     std::to_string(elem));
    }
}

struct Item {
    ItemSpec spec{};
    ItemData data;

    size_t bytes() const { return spec.count * spec.elem; }
};

/**
 * @brief A loaded frame, as the online phase consumes it.
 */
struct Frame {
    FrameHeader h{};
    std::vector<Item> items;

    Kind kind() const { return static_cast<Kind>(h.kind); }
    bool binary() const { return h.flags & FLAG_BINARY; }

    size_t bytes() const {
        size_t b = sizeof(FrameHeader);
        for (auto& it : items) b += it.bytes();
        return b;
    }

    /**
     * @brief Item `i` as a vector of `T`. The element width must match.
     */
    template <typename T>
    Vector<T>& vec(size_t i) {
        check(i);
        using U = typename int_of_width<sizeof(T)>::type;
        auto* v = std::get_if<Vector<U>>(&items[i].data);
        if (v == nullptr) {
            throw std::runtime_error(std::string("ASTRA frame ") + kind_name(kind()) + ": item " +
                                     std::to_string(i) + " is not a " +
                                     std::to_string(sizeof(T) * 8) + "-bit vector");
        }
        if constexpr (std::is_same_v<T, U>) {
            return *v;
        } else {
            // Same width, different signedness/name (e.g. `int` vs `int32_t` are the same type
            // on this platform, so this branch is only for exotic aliases).
            return reinterpret_cast<Vector<T>&>(*v);
        }
    }

    /**
     * @brief Item `i` as a permutation.
     */
    std::vector<int>& perm(size_t i) {
        check(i);
        auto* p = std::get_if<std::vector<int>>(&items[i].data);
        if (p == nullptr) {
            throw std::runtime_error(std::string("ASTRA frame ") + kind_name(kind()) + ": item " +
                                     std::to_string(i) + " is not a permutation");
        }
        return *p;
    }

    /**
     * @brief Append an item produced while loading (e.g. by a load hook).
     */
    template <typename T>
    void append(Vector<T>&& v) {
        Item it;
        it.spec.source = static_cast<uint8_t>(Source::RECV);
        it.spec.elem = elem_size<T>();
        it.spec.count = v.size();
        using U = typename int_of_width<sizeof(T)>::type;
        it.data.template emplace<Vector<U>>(reinterpret_cast<Vector<U>&>(v));
        items.push_back(std::move(it));
    }

    /**
     * @brief Shorten a frame to `call_len` rows per chunk.
     *
     * A gate's vectors are `h.chunks` consecutive pieces of `h.call_len` rows each (one piece for a
     * plain gate; a multi-input AND stacks the pieces of one tree level). When the online phase
     * replays only a prefix of the rows the frame was dealt for (see `service::PrefixReplay`), it
     * needs the leading `call_len` rows of every piece.
     */
    void fit(size_t call_len) {
        if (call_len == h.call_len) {
            return;
        }
        const size_t chunks = h.chunks == 0 ? 1 : h.chunks;
        if (call_len > h.call_len) {
            throw std::runtime_error(std::string("ASTRA frame ") + kind_name(kind()) + " at op " +
                                     std::to_string(h.op) + " was dealt for " +
                                     std::to_string(h.call_len) + " rows, asked for " +
                                     std::to_string(call_len));
        }
        for (auto& it : items) {
            if (it.spec.count != chunks * h.call_len) {
                continue;  // not row-shaped
            }
            // NOTE: `Vector::operator=` is a deep copy that requires equal sizes, so the shorter
            // vector replaces the old one through `emplace` (the copy constructor is shallow).
            std::visit(
                [&](auto& v) {
                    using V = std::decay_t<decltype(v)>;
                    if constexpr (!std::is_same_v<V, std::monostate> &&
                                  !std::is_same_v<V, std::vector<int>>) {
                        V r(chunks * call_len);
                        for (size_t c = 0; c < chunks; c++) {
                            for (size_t j = 0; j < call_len; j++) {
                                r[c * call_len + j] = v[c * h.call_len + j];
                            }
                        }
                        it.data.template emplace<V>(r);
                    }
                },
                it.data);
            it.spec.count = chunks * call_len;
        }
        h.call_len = call_len;
    }

   private:
    void check(size_t i) const {
        if (i >= items.size()) {
            throw std::runtime_error(std::string("ASTRA frame ") + kind_name(kind()) + " has " +
                                     std::to_string(items.size()) + " items, asked for item " +
                                     std::to_string(i));
        }
    }
};

}  // namespace orq::astra
