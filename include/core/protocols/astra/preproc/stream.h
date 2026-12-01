#pragma once

/**
 * @file stream.h
 * @brief Byte streams from P0 to one online party, carried in chunks over a lane's communicator.
 *
 * A chunk is an 8-byte header followed by that many bytes. The header holds the chunk length in its
 * low `CHUNK_LEN_BITS` bits and a fixed marker in the bits above. P0 buffers frames into chunks and
 * sends a chunk when it is full or when a window ends, so many small frames cost few messages and
 * a large item is split into chunk-sized messages. All chunks are `int8_t` vectors, which every
 * communicator supports.
 *
 * The stream shares its connection with whatever else P0 and the online party send each other on
 * that communicator. ASTRA itself sends nothing else from P0, but code outside the protocol may (a
 * test comparing an opened value with P0's, a benchmark sending P0's choice of a parameter). Such a
 * message is read correctly when the online party has read everything P0 streamed before it, e.g.
 * right after an open, which ends a window; it then sits between two chunks of the stream. The
 * marker lets a reader that runs at the same time as such code (a prefetch, see
 * `StreamReader::set_shared`) tell its own chunks from that message and leave the message to its
 * receiver.
 */

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "core/communication/communicator.h"
#include "profiling/comm_wait.h"

#if defined(MPC_USE_NO_COPY_COMMUNICATOR)
#include <poll.h>
#include <sys/socket.h>

#include "core/communication/no_copy_communicator/no_copy_communicator.h"
#endif

namespace orq::astra {

constexpr size_t DEFAULT_CHUNK_BYTES = size_t(4) << 20;

/**
 * @brief Chunk header layout: length in the low `CHUNK_LEN_BITS` bits, `CHUNK_MARKER` above.
 */
constexpr int CHUNK_LEN_BITS = 24;
constexpr uint64_t CHUNK_LEN_MASK = (uint64_t(1) << CHUNK_LEN_BITS) - 1;
constexpr uint64_t CHUNK_MARKER = 0xA5C3E1D27BULL;  // 40 bits
static_assert(CHUNK_MARKER >> (64 - CHUNK_LEN_BITS) == 0, "the marker must fit above the length");
static_assert(DEFAULT_CHUNK_BYTES <= CHUNK_LEN_MASK);

constexpr uint64_t chunk_header(size_t len) {
    return (CHUNK_MARKER << CHUNK_LEN_BITS) | static_cast<uint64_t>(len);
}

constexpr bool is_chunk_header(uint64_t h) {
    return (h >> CHUNK_LEN_BITS) == CHUNK_MARKER && (h & CHUNK_LEN_MASK) != 0;
}

class StreamWriter {
   public:
    StreamWriter(Communicator* comm, int peer_rel, size_t chunk = DEFAULT_CHUNK_BYTES)
        : comm_(comm), peer_(peer_rel), chunk_(chunk) {
        if (chunk_ == 0 || chunk_ > CHUNK_LEN_MASK) {
            throw std::invalid_argument("ASTRA preprocessing stream: chunk size " +
                                        std::to_string(chunk_) + " out of range");
        }
        buf_.reserve(chunk_);
    }

    void put(const void* p, size_t n) {
        auto* src = static_cast<const int8_t*>(p);
        while (n > 0) {
            size_t room = chunk_ - buf_.size();
            size_t k = std::min(room, n);
            buf_.insert(buf_.end(), src, src + k);
            src += k;
            n -= k;
            if (buf_.size() == chunk_) {
                flush();
            }
        }
    }

    template <typename T>
    void put_value(const T& v) {
        put(&v, sizeof(T));
    }

    void flush() {
        if (buf_.empty()) {
            return;
        }
        const size_t len = buf_.size();
        int64_t header = static_cast<int64_t>(chunk_header(len));
        comm_->sendShare(header, peer_);
        Vector<int8_t> body(std::move(buf_));
        comm_->sendShares(body, peer_);
        bytes_ += len + sizeof(header);
        buf_ = std::vector<int8_t>();
        buf_.reserve(chunk_);
    }

    size_t bytes_sent() const { return bytes_; }

   private:
    Communicator* comm_;
    int peer_;
    size_t chunk_;
    std::vector<int8_t> buf_;
    size_t bytes_ = 0;
};

/**
 * @brief Reads the stream P0 sends to this online party.
 */
class StreamReader {
   public:
    StreamReader(Communicator* comm, int peer_rel) : comm_(comm), peer_(peer_rel) {}

    void get(void* p, size_t n) {
        auto* dst = static_cast<int8_t*>(p);
        while (n > 0) {
            if (pos_ == len_) {
                next_chunk();
            }
            size_t k = std::min(n, len_ - pos_);
            std::memcpy(dst, cur_->data() + pos_, k);
            dst += k;
            n -= k;
            pos_ += k;
        }
    }

    template <typename T>
    T get_value() {
        T v;
        get(&v, sizeof(T));
        return v;
    }

    /**
     * @brief Discard the next `n` bytes.
     */
    void skip(size_t n) {
        while (n > 0) {
            if (pos_ == len_) {
                next_chunk();
            }
            size_t k = std::min(n, len_ - pos_);
            n -= k;
            pos_ += k;
        }
    }

    /**
     * @brief Shared mode: before reading a chunk, wait until the next bytes P0 sent on this
     * connection are a chunk header, and leave any other message from P0 to its receiver.
     *
     * For a reader that runs while the online phase does (a prefetch). Code outside the protocol
     * may then receive a message of its own from P0 on this communicator, on another thread (see
     * the file comment). Both threads would otherwise read the same socket and split each other's
     * bytes: the program fails or hangs, depending on which thread gets which bytes.
     */
    void set_shared(bool shared) {
#if !defined(MPC_USE_NO_COPY_COMMUNICATOR)
        if (shared) {
            throw std::logic_error("ASTRA preprocessing stream: shared reading needs NoCopy");
        }
#endif
        shared_ = shared;
    }

    size_t bytes_received() const { return bytes_; }

   private:
    void next_chunk() {
        if (shared_) {
            wait_for_chunk_header();
        }
        // A vector receive reads until all bytes are in (a single-value receive does not loop).
        Vector<int64_t> header(1);
        comm_->receiveShares(header, peer_);
        const uint64_t h = static_cast<uint64_t>(header[0]);
        if (!is_chunk_header(h)) {
            throw std::runtime_error(
                "ASTRA preprocessing stream: expected a chunk from P0, received other data. Code "
                "outside the protocol may receive from P0 only after everything P0 streamed "
                "before has been read, e.g. right after an open");
        }
        const size_t len = static_cast<size_t>(h & CHUNK_LEN_MASK);
        Vector<int8_t> body(len);
        comm_->receiveShares(body, peer_);
        // `Vector` copy construction is shallow: this takes over the received buffer.
        cur_.emplace(body);
        len_ = len;
        pos_ = 0;
        bytes_ += len + sizeof(h);
    }

    /**
     * @brief Shared mode: block until a whole chunk header is the next thing to read from P0.
     *
     * Peeks at the socket without consuming. Nothing to read: wait in `poll`. Something that is
     * not a chunk header: another thread's message from P0, which that thread is about to take
     * (or a header whose bytes have only partly arrived); check again shortly. In a program that
     * runs correctly without prefetching, such a message arrives exactly where this reader is (at
     * the start of a window it has not read yet), so this reader cannot have taken any of it.
     */
    void wait_for_chunk_header() {
#if defined(MPC_USE_NO_COPY_COMMUNICATOR)
        auto* nc = dynamic_cast<NoCopyCommunicator*>(comm_);
        if (nc == nullptr) {
            throw std::logic_error("ASTRA preprocessing stream: shared reading needs NoCopy");
        }
        // The stream always comes from the dealer, P0.
        const int fd = nc->get_party(0).sockfd;
        // Time blocked here is time blocked waiting for P0, like the receives that follow.
        instrumentation::comm_wait::Timer _cw(instrumentation::comm_wait::RECV, 0);
        auto backoff = std::chrono::microseconds(20);
        while (true) {
            uint64_t head = 0;
            const ssize_t n = ::recv(fd, &head, sizeof(head), MSG_PEEK | MSG_DONTWAIT);
            if (n == static_cast<ssize_t>(sizeof(head)) && is_chunk_header(head)) {
                return;
            }
            if (n == 0) {
                throw std::runtime_error("ASTRA preprocessing stream: P0 closed the connection");
            }
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                if (errno != EAGAIN && errno != EWOULDBLOCK) {
                    throw std::system_error(errno, std::generic_category(),
                                            "ASTRA preprocessing stream");
                }
                pollfd p{fd, POLLIN, 0};
                ::poll(&p, 1, 100);
                backoff = std::chrono::microseconds(20);
                continue;
            }
            std::this_thread::sleep_for(backoff);
            backoff = std::min(backoff * 2, std::chrono::microseconds(1000));
        }
#endif
    }

    Communicator* comm_;
    int peer_;
    bool shared_ = false;
    std::optional<Vector<int8_t>> cur_;
    size_t len_ = 0;
    size_t pos_ = 0;
    size_t bytes_ = 0;
};

}  // namespace orq::astra
