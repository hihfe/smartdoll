#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <vector>

#include "ipc.h"

namespace ipc {

inline constexpr size_t kRingBytes = 1u << 20;

enum class RingDir : uint8_t { kTx, kRx };

IpcError                            check_header(const IpcHeader&);
std::expected<IpcMessage, IpcError> decode_frame(std::span<const std::byte>);
std::vector<std::byte>              encode_frame(const IpcMessage&);
Event to_event(const IpcMessage&, PeerId from, PipeId to, uint64_t now_ns);
Event make_timeout_event(RequestId, PipeId, uint64_t);

bool seq_gap(uint64_t expect, uint64_t got, uint64_t& from, uint64_t& to);

class ShmRing {
public:
    explicit ShmRing(size_t capacity);

    ShmRing(int memfd, int efd, size_t map_size = 0);
    ~ShmRing();
    ShmRing(ShmRing&&) noexcept;
    ShmRing& operator=(ShmRing&&) noexcept;
    ShmRing(const ShmRing&) = delete;
    ShmRing& operator=(const ShmRing&) = delete;

    bool          put(std::span<const std::byte>);
    DataBlockView peek();
    void          consume(const DataBlockView&);

    void      skip_seq(uint64_t n);
    int       wake_fd() const;
    int       memfd_fd() const;
    bool      ok() const;
    uint64_t  delivered() const;
    uint64_t  consumed() const;

private:
    void* map_       = nullptr;
    size_t map_size_ = 0;
    int    memfd_    = -1;
    int    efd_      = -1;
};

RingId install_ring(Ipc&, PeerId, RingDir, ShmRing&&, PipeId deliver, bool arm_wake);

std::vector<PeerId> peer_ids(Ipc&);
void      kill_peer(Ipc&, PeerId);
int       peer_fd(Ipc&, PeerId);
size_t    pending_count(Ipc&);
size_t    late_response_count(Ipc&);
size_t    unknown_type_count(Ipc&);
void      skip_ring_seq(Ipc&, PeerId, uint64_t);
void      set_backoff_rows(Ipc&, std::span<const Backoff>);

}
