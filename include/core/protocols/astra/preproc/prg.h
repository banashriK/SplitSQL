#pragma once

/**
 * @file prg.h
 * @brief Keystreams for PRG items of ASTRA frames.
 *
 * Every PRG item is expanded from (key of its group, frame nonce, position of the item among the
 * frame's items of that group). Items are therefore independent of each other: an online party can
 * skip a frame without expanding it, and P0 and the receiver need not draw in the same order.
 *
 * Keys are per lane (worker thread) and per group, drawn once at start-up from the common PRGs
 * the parties already share (`RandomnessManager::commonPRGManager`). P0 holds the keys of groups
 * {0,1}, {0,2}, {0,1,2}; P1 and P2 hold their pair key with P0, the all-party key, and the key of
 * group {1,2}, which P0 never sees.
 */

#include <sodium.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <numeric>
#include <stdexcept>
#include <vector>

#include "frame.h"

namespace orq::astra {

struct GroupKeys {
    std::array<std::array<unsigned char, crypto_stream_chacha20_ietf_KEYBYTES>, NUM_GROUPS> key{};
    std::array<bool, NUM_GROUPS> have{};

    const unsigned char* get(Group g) const {
        auto i = static_cast<size_t>(g);
        if (i == 0 || i >= NUM_GROUPS || !have[i]) {
            throw std::logic_error("ASTRA preprocessing: this party has no key for PRG group " +
                                   std::to_string(i));
        }
        return key[i].data();
    }
};

/**
 * @brief Fill `bytes` bytes at `dst` with the keystream of item (group, nonce, gseq).
 */
inline void keystream(const GroupKeys& keys, Group g, uint64_t nonce, uint32_t gseq, void* dst,
                      size_t bytes) {
    if (bytes == 0) {
        return;
    }
    unsigned char n[crypto_stream_chacha20_ietf_NONCEBYTES] = {};
    static_assert(crypto_stream_chacha20_ietf_NONCEBYTES == 12);
    std::memcpy(n, &nonce, 8);
    std::memcpy(n + 8, &gseq, 4);
    // The IETF variant has a 32-bit block counter: at most 2^32 * 64 bytes (256 GiB) per item.
    constexpr size_t max_bytes = (size_t(1) << 32) * 64;
    if (bytes > max_bytes) {
        throw std::length_error("ASTRA preprocessing: PRG item larger than 256 GiB");
    }
    crypto_stream_chacha20_ietf(static_cast<unsigned char*>(dst), bytes, n, keys.get(g));
}

/**
 * @brief Reduce values into [0, p). Used identically by P0 and the receiver.
 */
template <typename T>
inline void reduce_mod(T* v, size_t n, uint64_t p) {
    using U = std::make_unsigned_t<T>;
    for (size_t i = 0; i < n; i++) {
        v[i] = static_cast<T>(static_cast<U>(v[i]) % static_cast<U>(p));
    }
}

/**
 * @brief A uniformly random permutation of [0, n) from the keystream (Fisher-Yates).
 */
inline std::vector<int> keystream_perm(const GroupKeys& keys, Group g, uint64_t nonce,
                                       uint32_t gseq, size_t n) {
    std::vector<int> p(n);
    std::iota(p.begin(), p.end(), 0);
    if (n < 2) {
        return p;
    }
    std::vector<uint64_t> r(n);
    keystream(keys, g, nonce, gseq, r.data(), n * sizeof(uint64_t));
    for (size_t i = n - 1; i > 0; i--) {
        // Bias is (i + 1) / 2^64, negligible for any n that fits in memory.
        size_t j = r[i] % (i + 1);
        std::swap(p[i], p[j]);
    }
    return p;
}

}  // namespace orq::astra
