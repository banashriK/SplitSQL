#pragma once

/**
 * @file loader.h
 * @brief The online parties' side of the offline phase: read frames from P0's stream and store
 * them, expanding PRG items and receiving the rest.
 *
 * This is the only offline code P1 and P2 run, and it is the same for every primitive: it never
 * looks at what a frame is for, except to run a registered load hook (see `LoadHook`).
 */

#include <stdexcept>
#include <string>
#include <vector>

#include "frame.h"
#include "lane.h"
#include "prg.h"

namespace orq::astra {

/**
 * @brief Read one item's payload into `it` (spec already set).
 */
inline void load_item(Lane& L, const FrameHeader& h, Item& it) {
    const ItemSpec& s = it.spec;
    const auto src = static_cast<Source>(s.source);
    const auto post = static_cast<Post>(s.post);
    const size_t n = s.count;

    if (post == Post::PERM) {
        if (src == Source::PRG) {
            it.data = keystream_perm(L.keys, static_cast<Group>(s.group), h.nonce, s.gseq, n);
        } else {
            std::vector<int> p(n);
            L.from0->get(p.data(), n * sizeof(int));
            it.data = std::move(p);
        }
        return;
    }

    dispatch_width(s.elem, [&]<typename T>() {
        Vector<T> v(n);
        if (src == Source::PRG) {
            keystream(L.keys, static_cast<Group>(s.group), h.nonce, s.gseq, v.data(),
                      n * sizeof(T));
            if (post == Post::MOD) {
                reduce_mod(v.data(), n, s.arg);
            }
        } else {
            L.from0->get(v.data(), n * sizeof(T));
        }
        it.data.template emplace<Vector<T>>(v);
    });
}

/**
 * @brief Read frames from P0 on lane `L` up to the next window marker and add them to `dst`.
 *
 * Frames of operations before `min_op` can no longer be used (the online phase is already past
 * them), so they are read past without being expanded or stored.
 *
 * Load hooks are not run here: frames that need one are marked in `dst`, and `run_load_hooks`
 * runs them once both online parties have read the whole window. A hook talks to the other online
 * party, and running it mid-stream deadlocks: P1 and P2 do not receive their streams at the same
 * pace (P0 buffers each stream separately, and P1's is mostly PRG descriptions), so the party that
 * reaches the hooked frame first stops reading P0 while it waits for the other; P0's sends to it
 * then block, and the other party's frame never leaves P0.
 *
 * @return The first operation of the next window (UINT64_MAX after the last window).
 */
inline uint64_t read_window(Lane& L, int pid, uint64_t min_op, Store& dst) {
    (void)pid;
    auto& in = *L.from0;
    std::vector<ItemSpec> specs;
    while (true) {
        FrameHeader h = in.get_value<FrameHeader>();
        if (h.magic != FRAME_MAGIC) {
            throw std::runtime_error("ASTRA preprocessing stream on lane " + std::to_string(L.id) +
                                     " is out of sync (bad frame magic)");
        }
        if (static_cast<Kind>(h.kind) == Kind::END) {
            return h.op;
        }
        specs.resize(h.n_items);
        in.get(specs.data(), specs.size() * sizeof(ItemSpec));

        if (h.op < min_op) {
            for (auto& s : specs) {
                if (static_cast<Source>(s.source) == Source::RECV) {
                    in.skip(s.count * s.elem);
                }
            }
            continue;
        }

        Frame f;
        f.h = h;
        f.items.resize(h.n_items);
        for (size_t i = 0; i < specs.size(); i++) {
            f.items[i].spec = specs[i];
            load_item(L, h, f.items[i]);
        }
        const bool needs_hook = load_hooks()[h.kind] != nullptr;
        dst.push(std::move(f), needs_hook);
    }
}

/**
 * @brief Run the load hooks of the frames `read_window` stored in `s`, in the order they were
 * dealt. Call only after both online parties have finished reading the window (the READY barrier).
 */
inline void run_load_hooks(Lane& L, int pid, Store& s) {
    s.run_pending_hooks([&](Frame& f) { load_hooks()[f.h.kind](f, L, pid); });
}

}  // namespace orq::astra
