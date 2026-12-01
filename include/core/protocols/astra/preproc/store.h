#pragma once

/**
 * @file store.h
 * @brief Where an online party keeps loaded frames until their gate runs.
 *
 * Frames are consumed in the order they were dealt. `take()` moves a frame out of the store, so
 * its memory (or disk space) is released as soon as the gate that uses it returns. Frames the
 * online phase never asks for (a replay that skips operations, e.g. quicksort iterations that were
 * not needed) are dropped as soon as a later operation is requested.
 *
 * Two backends:
 *  - RAM: a queue in memory.
 *  - DISK: frames are appended to segment files in a directory; a segment is deleted as soon as
 *    its last frame has been taken, so disk usage shrinks as the online phase advances. Only a small
 *    index (op id and kind per frame) stays in memory.
 */

#include <fcntl.h>
#include <unistd.h>

#include <cstdio>
#include <deque>
#include <stdexcept>
#include <string>
#include <vector>

#include "frame.h"

namespace orq::astra {

enum class StoreKind { RAM, DISK };

class Store {
   public:
    Store() = default;
    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;
    ~Store() { clear(); }

    /**
     * @brief Select the backend. `dir` and `tag` name the segment files of the DISK backend.
     */
    void configure(StoreKind kind, const std::string& dir, const std::string& tag,
                   size_t segment_bytes = size_t(256) << 20) {
        clear();
        kind_ = kind;
        dir_ = dir;
        tag_ = tag;
        segment_bytes_ = segment_bytes;
    }

    StoreKind kind() const { return kind_; }

    /**
     * @brief Store a frame.
     *
     * @param needs_hook The frame still has to go through its load hook (`run_pending_hooks`).
     *                   Such a frame stays in memory even in the DISK backend, because the hook
     *                   adds items to it.
     */
    void push(Frame&& f, bool needs_hook = false) {
        const size_t b = f.bytes();
        Frame* stored = nullptr;
        if (kind_ == StoreKind::RAM) {
            ram_.push_back(std::move(f));
            stored = &ram_.back();
        } else if (needs_hook) {
            index_.push_back({f.h.op, f.kind(), HELD});
            held_.push_back(std::move(f));
            stored = &held_.back();
        } else {
            disk_push(f);
        }
        if (needs_hook) {
            // std::deque::push_back and pop_front keep references to the other elements valid.
            hook_pending_.push_back(stored);
        }
        bytes_ += b;
        frames_++;
        peak_ = std::max(peak_, bytes_);
    }

    /**
     * @brief Run `fn` on every frame pushed with `needs_hook` since the last call, oldest first.
     */
    template <typename F>
    void run_pending_hooks(F&& fn) {
        for (Frame* f : hook_pending_) {
            const size_t before = f->bytes();
            fn(*f);
            bytes_ += f->bytes() - before;
        }
        hook_pending_.clear();
        peak_ = std::max(peak_, bytes_);
    }

    /**
     * @brief Append every frame of `other` (RAM backend only; used by prefetching). Hooks of
     * `other` must have run.
     */
    void splice(Store& other) {
        if (!other.hook_pending_.empty()) {
            throw std::logic_error("ASTRA store: splice before the load hooks ran");
        }
        while (!other.ram_.empty()) {
            Frame f = std::move(other.ram_.front());
            other.ram_.pop_front();
            push(std::move(f));
        }
        other.bytes_ = 0;
        other.frames_ = 0;
    }

    /**
     * @brief Take the next frame of operation `op`, dropping the frames of earlier operations.
     */
    Frame take(uint64_t op, Kind kind, int lane) {
        drop_before(op);
        if (frames_ == 0 || front_op() != op) {
            std::string next = frames_ == 0 ? std::string("none")
                                            : std::string(kind_name(front_kind())) + " of op " +
                                                  op_string(front_op());
            throw std::runtime_error(
                std::string("ASTRA online phase: no preprocessing for ") + kind_name(kind) +
                " at op " + op_string(op) + " on lane " + std::to_string(lane) +
                " (next stored frame: " + next +
                "). The online gate sequence does not match the dealer's.");
        }
        Frame f = pop_front();
        if (f.kind() != kind) {
            throw std::runtime_error(std::string("ASTRA online phase: expected a ") +
                                     kind_name(kind) + " frame at op " + op_string(op) +
                                     " on lane " + std::to_string(lane) + ", found " +
                                     kind_name(f.kind()));
        }
        return f;
    }

    /**
     * @brief Drop the frames of operations before `op`. The online phase calls this on every lane
     * when it reaches `op`: a lane that gets no work in an operation (a short replay leaves the
     * last workers idle) never calls `take` for it, so without this its unused frames would stay.
     */
    void drop_before(uint64_t op) {
        while (frames_ > 0 && front_op() < op) {
            drop_front();
        }
    }

    /**
     * @brief Operation of the oldest stored frame (UINT64_MAX if the store is empty).
     */
    uint64_t next_op() const { return frames_ == 0 ? UINT64_MAX : front_op(); }

    size_t bytes() const { return bytes_; }
    size_t peak_bytes() const { return peak_; }
    size_t frames() const { return frames_; }
    void reset_peak() { peak_ = bytes_; }

    void clear() {
        hook_pending_.clear();
        ram_.clear();
        held_.clear();
        index_.clear();
        if (wf_) {
            std::fclose(wf_);
            wf_ = nullptr;
        }
        if (rf_) {
            std::fclose(rf_);
            rf_ = nullptr;
        }
        for (auto& s : segments_) {
            ::unlink(s.path.c_str());
        }
        segments_.clear();
        bytes_ = 0;
        frames_ = 0;
    }

    static std::string op_string(uint64_t op) {
        return std::to_string(op >> 32) + ":" + std::to_string(op & 0xffffffffu);
    }

   private:
    // ---- common ----
    uint64_t front_op() const { return kind_ == StoreKind::RAM ? ram_.front().h.op : index_.front().op; }
    Kind front_kind() const {
        return kind_ == StoreKind::RAM ? ram_.front().kind() : index_.front().kind;
    }

    Frame pop_front() {
        Frame f;
        if (kind_ == StoreKind::RAM) {
            f = std::move(ram_.front());
            ram_.pop_front();
        } else if (index_.front().segment == HELD) {
            index_.pop_front();
            f = std::move(held_.front());
            held_.pop_front();
        } else {
            f = disk_read_front(true);
        }
        bytes_ -= f.bytes();
        frames_--;
        return f;
    }

    void drop_front() {
        if (kind_ == StoreKind::RAM) {
            bytes_ -= ram_.front().bytes();
            ram_.pop_front();
        } else if (index_.front().segment == HELD) {
            index_.pop_front();
            bytes_ -= held_.front().bytes();
            held_.pop_front();
        } else {
            Frame f = disk_read_front(false);
            bytes_ -= f.bytes();
        }
        frames_--;
    }

    // ---- disk backend ----
    static constexpr size_t HELD = SIZE_MAX;  // IndexEntry::segment of a frame kept in held_
    struct IndexEntry {
        uint64_t op;
        Kind kind;
        size_t segment;  // position in segments_ when pushed, adjusted by seg_base_; or HELD
    };
    struct Segment {
        std::string path;
        size_t frames_total = 0;
        size_t frames_read = 0;
        bool sealed = false;
    };

    void disk_push(const Frame& f) {
        if (wf_ == nullptr || written_in_segment_ >= segment_bytes_) {
            open_write_segment();
        }
        auto put = [&](const void* p, size_t n) {
            if (n > 0 && std::fwrite(p, 1, n, wf_) != n) {
                throw std::runtime_error("ASTRA disk store: write failed in " + dir_);
            }
            written_in_segment_ += n;
        };
        put(&f.h, sizeof(f.h));
        for (auto& it : f.items) {
            put(&it.spec, sizeof(it.spec));
        }
        for (auto& it : f.items) {
            std::visit(
                [&](auto& v) {
                    using V = std::decay_t<decltype(v)>;
                    if constexpr (std::is_same_v<V, std::vector<int>>) {
                        put(v.data(), v.size() * sizeof(int));
                    } else if constexpr (!std::is_same_v<V, std::monostate>) {
                        put(v.data(), v.size() * sizeof(typename V::value_type));
                    }
                },
                it.data);
        }
        segments_.back().frames_total++;
        index_.push_back({f.h.op, f.kind(), seg_base_ + segments_.size() - 1});
    }

    void open_write_segment() {
        if (wf_) {
            std::fclose(wf_);
            segments_.back().sealed = true;
        }
        Segment s;
        s.path = dir_ + "/astra-" + tag_ + "-" + std::to_string(::getpid()) + "-" +
                 std::to_string(seg_counter_++) + ".seg";
        wf_ = std::fopen(s.path.c_str(), "wb");
        if (wf_ == nullptr) {
            throw std::runtime_error("ASTRA disk store: cannot create " + s.path);
        }
        std::setvbuf(wf_, nullptr, _IOFBF, size_t(8) << 20);
        segments_.push_back(std::move(s));
        written_in_segment_ = 0;
    }

    /**
     * @brief Read (or, if `!want`, skip) the oldest stored frame.
     */
    Frame disk_read_front(bool want) {
        IndexEntry e = index_.front();
        index_.pop_front();
        Segment& seg = segments_.front();
        if (rf_ == nullptr) {
            if (wf_ && segments_.size() == 1) {
                std::fflush(wf_);
            }
            rf_ = std::fopen(seg.path.c_str(), "rb");
            if (rf_ == nullptr) {
                throw std::runtime_error("ASTRA disk store: cannot open " + seg.path);
            }
            std::setvbuf(rf_, nullptr, _IOFBF, size_t(8) << 20);
            // Ask the kernel to read the next segment ahead.
            if (segments_.size() > 1) {
                int fd = ::open(segments_[1].path.c_str(), O_RDONLY);
                if (fd >= 0) {
                    ::posix_fadvise(fd, 0, 0, POSIX_FADV_WILLNEED);
                    ::close(fd);
                }
            }
        } else if (wf_ && segments_.size() == 1) {
            std::fflush(wf_);
        }
        auto get = [&](void* p, size_t n) {
            if (n > 0 && std::fread(p, 1, n, rf_) != n) {
                throw std::runtime_error("ASTRA disk store: short read in " + seg.path);
            }
        };
        Frame f;
        get(&f.h, sizeof(f.h));
        f.items.resize(f.h.n_items);
        for (auto& it : f.items) {
            get(&it.spec, sizeof(it.spec));
        }
        for (auto& it : f.items) {
            const size_t n = it.spec.count;
            if (!want) {
                const size_t b = static_cast<Post>(it.spec.post) == Post::PERM ? n * sizeof(int)
                                                                                 : n * it.spec.elem;
                std::fseek(rf_, static_cast<long>(b), SEEK_CUR);
                continue;
            }
            if (static_cast<Post>(it.spec.post) == Post::PERM) {
                std::vector<int> p(n);
                get(p.data(), n * sizeof(int));
                it.data = std::move(p);
            } else {
                dispatch_width(it.spec.elem, [&]<typename T>() {
                    Vector<T> v(n);
                    get(v.data(), n * sizeof(T));
                    it.data.template emplace<Vector<T>>(v);
                });
            }
        }
        if (!want) {
            // Keep the byte accounting of the skipped frame right.
            for (auto& it : f.items) it.data = std::monostate{};
        }
        seg.frames_read++;
        if (seg.frames_read == seg.frames_total && (seg.sealed || index_.empty())) {
            std::fclose(rf_);
            rf_ = nullptr;
            if (segments_.size() == 1 && wf_) {
                std::fclose(wf_);
                wf_ = nullptr;
            }
            ::unlink(seg.path.c_str());
            segments_.pop_front();
            seg_base_++;
        }
        (void)e;
        return f;
    }

    StoreKind kind_ = StoreKind::RAM;
    std::deque<Frame> ram_;
    std::deque<Frame> held_;  // DISK backend: frames that went through a load hook
    std::vector<Frame*> hook_pending_;

    std::string dir_ = ".";
    std::string tag_;
    size_t segment_bytes_ = size_t(256) << 20;
    std::deque<IndexEntry> index_;
    std::deque<Segment> segments_;
    size_t seg_base_ = 0;
    size_t seg_counter_ = 0;
    size_t written_in_segment_ = 0;
    std::FILE* wf_ = nullptr;
    std::FILE* rf_ = nullptr;

    size_t bytes_ = 0;
    size_t frames_ = 0;
    size_t peak_ = 0;
};

}  // namespace orq::astra
