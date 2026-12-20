#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <array>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ipc_internal.h"
#include "log.h"
#include "pollany.h"

namespace {

struct ShmHead {
    uint64_t write;
    uint64_t deliver;
    uint64_t consume;
    uint64_t next_seq;
};
static_assert(sizeof(ShmHead) == 32);
static_assert(std::atomic_ref<uint64_t>::is_always_lock_free);

struct FrameHead {
    uint32_t len;
    uint32_t kind;
    uint64_t seq;
};
static_assert(sizeof(FrameHead) == 16);

constexpr uint32_t kKindData = 0;
constexpr uint32_t kKindPad  = 1;
constexpr size_t   kMinCap   = 32;

size_t frame_size(size_t payload) {
    return (sizeof(FrameHead) + payload + 15) & ~size_t{15};
}

ShmHead* head_of(void* map) { return static_cast<ShmHead*>(map); }
std::byte* area_of(void* map) { return static_cast<std::byte*>(map) + sizeof(ShmHead); }

const EventDef* row_of(EventType type) {
    if (type == kTypeIpcRequest)   return &kTypeIpcRequest;
    if (type == kTypeIpcResponse)  return &kTypeIpcResponse;
    if (type == kTypeIpcNotify)    return &kTypeIpcNotify;
    if (type == kTypeIpcDataReady) return &kTypeIpcDataReady;
    if (type == kTypeIpcBroken)    return &kTypeIpcBroken;
    if (type == kTypeIpcTimeout)   return &kTypeIpcTimeout;
    if (type == kTypeIpcDataLost)  return &kTypeIpcDataLost;
    if (type == kTypeIpcReconnect) return &kTypeIpcReconnect;
    return nullptr;
}

constexpr size_t kReadChunk = 4096;

struct SpinLock {
    std::atomic_flag flag = ATOMIC_FLAG_INIT;
    void lock() { while (flag.test_and_set(std::memory_order_acquire)) {} }
    void unlock() { flag.clear(std::memory_order_release); }
};

Event make_err_event(RequestId id, PipeId reply, int32_t err, uint64_t now_ns) {
    IpcMessageView view;
    view.from = 0;
    view.head = IpcHeader{0, 0, uint16_t(EventType(kTypeIpcResponse)), id, 0, err, 0};
    Event ev{};
    ev.type = kTypeIpcResponse;
    ev.source = 0;
    ev.pipe = reply;
    ev.ts_ns = now_ns;
    ev.payload = std::move(view);
    ev.def = &kTypeIpcResponse;
    return ev;
}

Event make_timeout_tpl(RequestId id, PipeId inbox) {
    Event ev{};
    ev.type = kTypeIpcTimeout;
    ev.source = 0;
    ev.pipe = inbox;
    ev.payload = IpcTimeoutPayload{id};
    ev.def = &kTypeIpcTimeout;
    return ev;
}

}

struct PeerRecord {
    PeerId id = 0;
    PipeId events = 0;
    int    fd = -1;
    bool   dead = false;
    bool   connector = false;
    std::string path;
    uint32_t backoff_step = 0;
    TimerHandle reconnect_th = 0;
    std::atomic<uint64_t> next_tx_seq{1};

    OpCtx  read_op{};
    std::array<std::byte, kReadChunk> read_buf{};
    std::vector<std::byte> inbound_acc;

    std::mutex wmu;
    std::condition_variable wcv;
    std::vector<std::byte> write_buf;
    std::deque<std::vector<std::byte>> wq;
    bool writing = false;
    size_t write_off = 0;
};

struct RingRecord {
    RingId   id = 0;
    PeerId   peer = 0;
    ipc::RingDir dir = ipc::RingDir::kTx;
    PipeId   deliver = 0;
    ipc::ShmRing ring;
    SpinLock wlock;
    uint64_t expect = 0;
    OpCtx    wake{};
    uint64_t wake_buf = 0;
    bool     wake_armed = false;

    std::mutex mu;
    std::condition_variable cv;
    bool pull = false;

    RingRecord(RingId ring_id, PeerId peer_id, ipc::RingDir ring_dir, PipeId deliver_pipe,
               size_t capacity)
        : id(ring_id), peer(peer_id), dir(ring_dir), deliver(deliver_pipe), ring(capacity) {}

    RingRecord(RingId ring_id, PeerId peer_id, ipc::RingDir ring_dir, PipeId deliver_pipe,
               ipc::ShmRing&& adopted)
        : id(ring_id), peer(peer_id), dir(ring_dir), deliver(deliver_pipe), ring(std::move(adopted)) {}
};

struct RequestEntry {
    PeerId     to = 0;
    PipeId     reply = 0;
    TimerHandle th = 0;
    uint64_t   id = 0;
    int        inflight = 0;
    bool       cancelled = false;
};

struct RequestTable {
    using entry_type = RequestEntry;
    using id_type    = uint64_t;

    std::mutex mu;
    std::map<RequestId, RequestEntry> by_id;
    uint64_t next = 1;

    size_t   late_drops = 0;

    uint64_t alloc_id() { std::lock_guard lk(mu); return next++; }
    RequestEntry& insert(RequestEntry e) {
        std::lock_guard lk(mu);
        auto [it, _] = by_id.emplace(e.id, std::move(e));
        return it->second;
    }
    RequestEntry* find(const RequestId& k) {
        std::lock_guard lk(mu);
        auto it = by_id.find(k);
        return it == by_id.end() ? nullptr : &it->second;
    }
    void erase(RequestEntry& e) { std::lock_guard lk(mu); by_id.erase(e.id); }

    size_t size() { std::lock_guard lk(mu); return by_id.size(); }
    std::vector<RequestEntry> take_to(PeerId to) {
        std::lock_guard lk(mu);
        std::vector<RequestEntry> out;
        for (auto it = by_id.begin(); it != by_id.end();)
            if (it->second.to == to) { out.push_back(it->second); it = by_id.erase(it); }
            else ++it;
        return out;
    }
    std::vector<RequestEntry> take_all() {
        std::lock_guard lk(mu);
        std::vector<RequestEntry> out;
        out.reserve(by_id.size());
        for (auto& [_, e] : by_id) out.push_back(e);
        by_id.clear();
        return out;
    }
};

class Ipc {
public:
    Ipc(Dispatcher& dispatcher, Timer& timer_endpoint)
        : d(dispatcher), timer(timer_endpoint),
          backoff{{0, 1'000'000'000ull},
                  {1, 2'000'000'000ull},
                  {2, 4'000'000'000ull},
                  {3, 8'000'000'000ull},
                  {4, 30'000'000'000ull}} {}

    PipeId      inbox = kNoPipe;
    Dispatcher& d;
    Timer&      timer;
    std::vector<Backoff> backoff;

    std::mutex  mu;
    std::unordered_map<PeerId, std::unique_ptr<PeerRecord>> peers;
    std::unordered_map<RingId, std::unique_ptr<RingRecord>> rings;
    std::unordered_map<PeerId, RingId> tx_ring;
    std::unordered_map<PeerId, RingId> rx_ring;
    RequestTable pending;

    std::atomic<int>  listen_fd{-1};
    std::atomic<int>  stop_fd{-1};
    std::string       listen_path;
    PipeId            listen_events = 0;
    std::thread       acceptor;

    PeerId next_peer = 1;
    RingId next_ring = 1;
    std::atomic<size_t> unknown{0};

    std::atomic<bool> running{true};
    bool stopped() const { return !running.load(); }
};

namespace ipc {

IpcError check_header(const IpcHeader& header) {
    if (header.magic != kIpcMagic) return IpcError::kBadMagic;
    if (header.version != kIpcVersion) return IpcError::kUnsupported;
    if (header.type < uint16_t(kIpc) || header.type >= uint16_t(kIpc) + 100) {
        return IpcError::kUnsupported;
    }
    if (header.payload_len > kMaxPayload) return IpcError::kTooLarge;
    return IpcError::kOk;
}

std::expected<IpcMessage, IpcError> decode_frame(std::span<const std::byte> frame) {
    if (frame.size() < sizeof(IpcHeader)) return std::unexpected(IpcError::kBadMagic);
    IpcHeader header{};
    std::memcpy(&header, frame.data(), sizeof header);
    if (auto err = check_header(header); err != IpcError::kOk) {
        return std::unexpected(err);
    }
    if (frame.size() != sizeof(IpcHeader) + header.payload_len) {
        return std::unexpected(IpcError::kBadMagic);
    }
    IpcMessage message;
    message.head = header;
    message.body.assign(reinterpret_cast<const char*>(frame.data()) + sizeof(IpcHeader),
                        header.payload_len);
    return message;
}

std::vector<std::byte> encode_frame(const IpcMessage& message) {
    IpcHeader header = message.head;
    header.magic = kIpcMagic;
    header.version = kIpcVersion;
    header.payload_len = uint32_t(message.body.size());
    std::vector<std::byte> out(sizeof(IpcHeader) + message.body.size());
    std::memcpy(out.data(), &header, sizeof header);
    if (!message.body.empty()) {
        std::memcpy(out.data() + sizeof(IpcHeader), message.body.data(), message.body.size());
    }
    return out;
}

Event to_event(const IpcMessage& message, PeerId from, PipeId to, uint64_t now_ns) {
    Event ev{};
    ev.type = message.head.type;
    ev.source = from;
    ev.pipe = to;
    ev.ts_ns = now_ns;
    ev.payload = IpcMessageView{from, message.head, message.body};
    ev.def = row_of(message.head.type);
    return ev;
}

Event make_timeout_event(RequestId id, PipeId to, uint64_t now_ns) {
    return make_err_event(id, to, int32_t(IpcError::kTimeout), now_ns);
}

bool seq_gap(uint64_t expect, uint64_t got, uint64_t& from, uint64_t& to) {
    if (got <= expect) return false;
    from = expect;
    to = got;
    return true;
}

ShmRing::ShmRing(size_t capacity) {
    size_t cap = (capacity + 15) & ~size_t{15};
    if (cap < kMinCap) cap = kMinCap;
    memfd_ = ::memfd_create("doll-ring", MFD_CLOEXEC);
    if (memfd_ < 0) return;
    map_size_ = sizeof(ShmHead) + cap;
    if (::ftruncate(memfd_, off_t(map_size_)) != 0) goto fail;
    map_ = ::mmap(nullptr, map_size_, PROT_READ | PROT_WRITE, MAP_SHARED, memfd_, 0);
    if (map_ == MAP_FAILED) { map_ = nullptr; goto fail; }
    efd_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (efd_ < 0) { ::munmap(map_, map_size_); map_ = nullptr; goto fail; }
    return;
fail:
    ::close(memfd_);
    memfd_ = -1;
}

ShmRing::ShmRing(int memfd, int efd, size_t map_size) {
    memfd_ = memfd;
    efd_ = efd;
    if (memfd_ < 0 || efd_ < 0) goto fail;
    if (map_size == 0) {
        struct stat st{};
        if (::fstat(memfd_, &st) != 0 || st.st_size <= 0) goto fail;
        map_size = size_t(st.st_size);
    }
    if (map_size < sizeof(ShmHead) + kMinCap) goto fail;
    map_size_ = map_size;
    map_ = ::mmap(nullptr, map_size_, PROT_READ | PROT_WRITE, MAP_SHARED, memfd_, 0);
    if (map_ == MAP_FAILED) { map_ = nullptr; goto fail; }
    return;
fail:
    if (memfd_ >= 0) { ::close(memfd_); memfd_ = -1; }
    if (efd_ >= 0) { ::close(efd_); efd_ = -1; }
}

ShmRing::~ShmRing() {
    if (map_) ::munmap(map_, map_size_);
    if (memfd_ >= 0) ::close(memfd_);
    if (efd_ >= 0) ::close(efd_);
}

ShmRing::ShmRing(ShmRing&& other) noexcept
    : map_(std::exchange(other.map_, nullptr)), map_size_(std::exchange(other.map_size_, 0)),
      memfd_(std::exchange(other.memfd_, -1)), efd_(std::exchange(other.efd_, -1)) {}

ShmRing& ShmRing::operator=(ShmRing&& other) noexcept {
    if (this == &other) return *this;
    if (map_) ::munmap(map_, map_size_);
    if (memfd_ >= 0) ::close(memfd_);
    if (efd_ >= 0) ::close(efd_);
    map_ = std::exchange(other.map_, nullptr);
    map_size_ = std::exchange(other.map_size_, 0);
    memfd_ = std::exchange(other.memfd_, -1);
    efd_ = std::exchange(other.efd_, -1);
    return *this;
}

bool ShmRing::put(std::span<const std::byte> data) {
    if (data.empty()) return true;
    if (!map_ || efd_ < 0) return false;
    auto* h = head_of(map_);
    const size_t cap = map_size_ - sizeof(ShmHead);
    const size_t fs = frame_size(data.size());
    if (fs > cap) return false;

    const uint64_t w = std::atomic_ref<uint64_t>(h->write).load(std::memory_order_relaxed);
    const uint64_t c = std::atomic_ref<uint64_t>(h->consume).load(std::memory_order_acquire);
    const size_t off = size_t(w % cap);
    const size_t tail = cap - off;
    const size_t pad = tail < fs ? tail : 0;
    if (fs + pad > cap - size_t(w - c)) return false;

    auto* base = area_of(map_);
    if (pad != 0) {
        FrameHead ph{uint32_t(pad - sizeof(FrameHead)), kKindPad, 0};
        std::memcpy(base + off, &ph, sizeof ph);
    }
    const size_t foff = pad != 0 ? 0 : off;
    const uint64_t seq = std::atomic_ref<uint64_t>(h->next_seq).load(std::memory_order_relaxed);
    std::atomic_ref<uint64_t>(h->next_seq).store(seq + 1, std::memory_order_relaxed);
    FrameHead fh{uint32_t(data.size()), kKindData, seq};
    std::memcpy(base + foff, &fh, sizeof fh);
    std::memcpy(base + foff + sizeof(FrameHead), data.data(), data.size());

    std::atomic_ref<uint64_t>(h->write).store(w + pad + fs, std::memory_order_seq_cst);
    const uint64_t d = std::atomic_ref<uint64_t>(h->deliver).load(std::memory_order_seq_cst);
    if (d == w) ::eventfd_write(efd_, 1);
    return true;
}

DataBlockView ShmRing::peek() {
    DataBlockView block_view{nullptr, 0, 0, 0, 0, 0};
    if (!map_) return block_view;
    auto* h = head_of(map_);
    const size_t cap = map_size_ - sizeof(ShmHead);
    auto* base = area_of(map_);
    const uint64_t w = std::atomic_ref<uint64_t>(h->write).load(std::memory_order_seq_cst);
    for (;;) {
        const uint64_t d = std::atomic_ref<uint64_t>(h->deliver).load(std::memory_order_relaxed);
        if (d == w) { block_view.pos = d; return block_view; }
        const size_t off = size_t(d % cap);
        FrameHead fh;
        std::memcpy(&fh, base + off, sizeof fh);
        if (fh.kind == kKindPad) {
            std::atomic_ref<uint64_t>(h->deliver).store(d + sizeof(FrameHead) + fh.len,
                                                        std::memory_order_seq_cst);
            continue;
        }
        block_view.data = base + off + sizeof(FrameHead);
        block_view.len = fh.len;
        block_view.seq = fh.seq;
        block_view.pos = d;
        std::atomic_ref<uint64_t>(h->deliver).store(d + frame_size(fh.len),
                                                    std::memory_order_seq_cst);
        return block_view;
    }
}

void ShmRing::consume(const DataBlockView& block_view) {
    if (!map_ || block_view.data == nullptr) return;
    auto* h = head_of(map_);
    const uint64_t next_consume = block_view.pos + frame_size(block_view.len);
    const uint64_t c = std::atomic_ref<uint64_t>(h->consume).load(std::memory_order_relaxed);
    if (next_consume > c)
        std::atomic_ref<uint64_t>(h->consume).store(next_consume, std::memory_order_release);
}

void ShmRing::skip_seq(uint64_t count) {
    if (!map_) return;
    std::atomic_ref<uint64_t>(head_of(map_)->next_seq)
        .fetch_add(count, std::memory_order_relaxed);
}

int ShmRing::wake_fd() const { return efd_; }

int ShmRing::memfd_fd() const { return memfd_; }

bool ShmRing::ok() const { return map_ != nullptr && efd_ >= 0; }

uint64_t ShmRing::delivered() const {
    return map_ ? std::atomic_ref<uint64_t>(head_of(map_)->deliver).load(std::memory_order_seq_cst)
                : 0;
}

uint64_t ShmRing::consumed() const {
    return map_ ? std::atomic_ref<uint64_t>(head_of(map_)->consume).load(std::memory_order_seq_cst)
                : 0;
}

constexpr size_t kSendQueueHighWater = 1024;

namespace {

PeerRecord* lookup_peer(Ipc& ip, PeerId id) {
    std::lock_guard lk(ip.mu);
    auto it = ip.peers.find(id);
    return it == ip.peers.end() ? nullptr : it->second.get();
}

OpCtx make_read_op(Ipc& ip, PeerRecord& rec) {
    OpCtx op{};
    op.kind = IoKind::kSocketRead;
    op.fd = rec.fd;
    op.source = rec.id;
    op.pipe = ip.inbox;
    op.buf = rec.read_buf.data();
    op.len = rec.read_buf.size();
    op.row = &kOpUringIo;
    return op;
}

struct BackoffChoice {
    uint64_t delay_ns = 0;
    uint32_t next_step = 0;
};

BackoffChoice choose_backoff(std::span<const Backoff> rows, uint32_t step) {
    if (rows.empty()) return BackoffChoice{1'000'000'000ull, 0};
    const size_t index = std::min<size_t>(step, rows.size() - 1);
    const uint32_t next_step =
        uint32_t(std::min<size_t>(size_t(step) + 1, rows.size() - 1));
    return BackoffChoice{rows[index].interval_ns, next_step};
}

Event make_reconnect_template(Ipc& ip, PeerId pid) {
    Event tpl{};
    tpl.type = kTypeIpcReconnect;
    tpl.source = 0;
    tpl.pipe = ip.inbox;
    tpl.ts_ns = clock_ns();
    tpl.payload = IpcReconnectPayload{pid};
    tpl.def = &kTypeIpcReconnect;
    return tpl;
}

void schedule_reconnect(Ipc& ip, PeerId pid) {
    PeerRecord* rec = lookup_peer(ip, pid);
    if (!rec || !rec->connector || ip.stopped() || rec->reconnect_th != 0) return;
    BackoffChoice choice;
    {
        std::lock_guard lk(ip.mu);
        if (ip.backoff.empty()) ip.backoff.push_back(Backoff{0, 1'000'000'000ull});
        choice = choose_backoff(ip.backoff, rec->backoff_step);
        rec->backoff_step = choice.next_step;
    }
    rec->reconnect_th =
        tmr::after(ip.timer, choice.delay_ns, make_reconnect_template(ip, pid));
}

PeerId register_peer(Ipc& ip, int fd, PipeId events, bool connector = false,
                     std::string path = {}) {
    PeerId id = 0;
    OpCtx op{};
    {
        std::lock_guard lk(ip.mu);
        id = ip.next_peer++;
        auto rec = std::make_unique<PeerRecord>();
        rec->id = id;
        rec->events = events;
        rec->fd = fd;
        rec->connector = connector;
        rec->path = std::move(path);
        op = make_read_op(ip, *rec);
        rec->read_op = op;
        ip.peers.emplace(id, std::move(rec));
    }
    disp::submit_op(ip.d, op);
    return id;
}

static void submit_write(Ipc& ip, PeerRecord& rec) {
    OpCtx op{};
    op.kind = IoKind::kSocketWrite;
    op.fd = rec.fd;
    op.source = rec.id;
    op.pipe = ip.inbox;
    op.buf = rec.write_buf.data() + rec.write_off;
    op.len = rec.write_buf.size() - rec.write_off;
    op.row = &kOpUringIo;
    disp::submit_op(ip.d, op);
}

bool queue_frame(Ipc& ip, PeerId to, std::vector<std::byte> frame) {
    PeerRecord* rec = nullptr;
    {
        std::lock_guard lk(ip.mu);
        auto it = ip.peers.find(to);
        if (it == ip.peers.end() || it->second->dead) return false;
        rec = it->second.get();
    }
    std::unique_lock lk(rec->wmu);
    if (rec->fd < 0 || rec->dead) return false;
    if (rec->writing) {
        rec->wcv.wait(lk, [&] {
            return rec->dead || rec->fd < 0 || rec->wq.size() < kSendQueueHighWater;
        });
        if (rec->dead || rec->fd < 0) return false;
        rec->wq.push_back(std::move(frame));
        return true;
    }
    rec->write_buf = std::move(frame);
    rec->writing = true;
    rec->write_off = 0;
    submit_write(ip, *rec);
    return true;
}

bool send_msg(Ipc& ip, PeerId to, IpcMessage msg) {
    PeerRecord* rec = lookup_peer(ip, to);
    if (!rec || rec->dead) return false;
    msg.head.seq = rec->next_tx_seq.fetch_add(1, std::memory_order_relaxed);
    return queue_frame(ip, to, encode_frame(msg));
}

void fail_request(Ipc& ip, RequestEntry& e, int32_t err) {
    const RequestId id = e.id;
    const PipeId reply = e.reply;
    if (e.th) { tmr::cancel(ip.timer, e.th); e.th = 0; }
    ip.pending.erase(e);
    disp::post(ip.d, make_err_event(id, reply, err, clock_ns()));
}

void close_peer(Ipc& ip, PeerId pid, int32_t why) {
    PeerRecord* rec = nullptr;
    {
        std::lock_guard lk(ip.mu);
        auto it = ip.peers.find(pid);
        if (it == ip.peers.end() || it->second->dead) return;
        rec = it->second.get();
        rec->dead = true;
        if (!rec->connector) ip.rx_ring.erase(pid);
    }
    doll::log::markf("ipc", "peer_close", "peer=%llu why=%d", (unsigned long long)pid, int(why));
    {
        std::lock_guard lk(rec->wmu);
        rec->wq.clear();
        rec->writing = false;
        rec->write_off = 0;
        rec->wcv.notify_all();
    }
    if (rec->fd >= 0) {
        disp::cancel_fd(ip.d, rec->fd);
        ::shutdown(rec->fd, SHUT_RDWR);
        ::close(rec->fd);
        rec->fd = -1;
    }

    for (auto& e : ip.pending.take_to(pid)) {
        if (e.th) tmr::cancel(ip.timer, e.th);
        disp::post(ip.d, make_err_event(e.id, e.reply, int32_t(IpcError::kBroken), clock_ns()));
    }

    Event ev{};
    ev.type = kTypeIpcBroken;
    ev.source = pid;
    ev.pipe = rec->events;
    ev.payload = IpcBrokenPayload{pid, why};
    ev.def = &kTypeIpcBroken;
    disp::post(ip.d, std::move(ev));

    if (rec->connector) schedule_reconnect(ip, pid);
}

void dispatch_frame(Ipc& ip, PeerId from, PipeId events, const IpcMessage& msg, uint64_t now) {
    switch (msg.head.type) {
    case uint16_t(EventType(kTypeIpcRequest)):
        disp::post(ip.d, to_event(msg, from, events, now));
        break;
    case uint16_t(EventType(kTypeIpcResponse)):
        with(settle(ip.pending, msg.head.request_id, kOpIpcRequest, &ip.timer),
             [&](RequestEntry& e) {
                 disp::post(ip.d, to_event(msg, from, e.reply, now));
             });
        break;
    case uint16_t(EventType(kTypeIpcNotify)):
        disp::post(ip.d, to_event(msg, from, events, now));
        break;
    default:
        ip.unknown++;
        break;
    }
}

bool drive_inbound_frames(Ipc& ip, PeerRecord& rec) {
    for (;;) {
        if (rec.inbound_acc.size() < sizeof(IpcHeader)) break;
        IpcHeader header{};
        std::memcpy(&header, rec.inbound_acc.data(), sizeof header);
        if (auto err = check_header(header); err != IpcError::kOk) {
            close_peer(ip, rec.id, int32_t(err));
            return false;
        }
        const size_t total = sizeof(IpcHeader) + header.payload_len;
        if (rec.inbound_acc.size() < total) break;
        auto frame = decode_frame(std::span<const std::byte>(rec.inbound_acc.data(), total));
        if (!frame) {
            close_peer(ip, rec.id, int32_t(frame.error()));
            return false;
        }
        dispatch_frame(ip, rec.id, rec.events, *frame, clock_ns());
        rec.inbound_acc.erase(rec.inbound_acc.begin(),
                              rec.inbound_acc.begin() + std::ptrdiff_t(total));
        if (rec.dead) return false;
    }
    return true;
}

void on_read_done(Ipc& ip, const Event& ev) {
    PeerRecord* rec = lookup_peer(ip, ev.source);
    if (!rec) return;
    const auto& io = std::any_cast<IoResult>(ev.payload);
    if (io.bytes == 0) {
        close_peer(ip, ev.source, 0);
        return;
    }
    rec->inbound_acc.insert(rec->inbound_acc.end(), rec->read_buf.begin(),
                            rec->read_buf.begin() + std::ptrdiff_t(io.bytes));
    if (!drive_inbound_frames(ip, *rec)) return;
    disp::submit_op(ip.d, rec->read_op);
}

void on_write_done(Ipc& ip, const Event& ev) {
    PeerRecord* rec = lookup_peer(ip, ev.source);
    if (!rec) return;
    const auto& io = std::any_cast<IoResult>(ev.payload);
    std::lock_guard lk(rec->wmu);
    if (rec->dead || rec->fd < 0) {
        rec->wq.clear();
        rec->writing = false;
        rec->write_off = 0;
        return;
    }
    rec->write_off += io.bytes;
    if (rec->write_off < rec->write_buf.size()) {
        submit_write(ip, *rec);
        return;
    }
    rec->writing = false;
    rec->write_off = 0;
    if (rec->wq.empty()) { rec->wq.clear(); return; }
    rec->write_buf = std::move(rec->wq.front());
    rec->wq.pop_front();
    rec->writing = true;
    rec->wcv.notify_all();
    submit_write(ip, *rec);
}

void on_reconnect(Ipc& ip, PeerId pid);

std::optional<DataBlockView> take_one(Ipc& ip, RingRecord& rr) {
    DataBlockView block_view = rr.ring.peek();
    if (!block_view.data) return std::nullopt;
    block_view.ring = rr.id;
    block_view.from = rr.peer;
    uint64_t lost_from = 0, lost_to = 0;
    if (seq_gap(rr.expect, block_view.seq, lost_from, lost_to)) {
        Event lost{};
        lost.type = kTypeIpcDataLost;
        lost.source = rr.peer;
        lost.pipe = rr.deliver;
        lost.payload = IpcLostPayload{rr.id, lost_from, lost_to};
        lost.def = &kTypeIpcDataLost;
        disp::post(ip.d, lost);
    }
    if (block_view.seq >= rr.expect) rr.expect = block_view.seq + 1;
    return block_view;
}

void drain_ring(Ipc& ip, RingRecord& rr) {
    while (auto block_view = take_one(ip, rr)) {
        Event ready{};
        ready.type = kTypeIpcDataReady;
        ready.source = rr.peer;
        ready.pipe = rr.deliver;
        ready.payload = *block_view;
        ready.def = &kTypeIpcDataReady;
        disp::post(ip.d, ready);
    }
}

RingRecord* find_ring(Ipc& ip, RingId id) {
    std::lock_guard lk(ip.mu);
    auto it = ip.rings.find(id);
    return it == ip.rings.end() ? nullptr : it->second.get();
}

RingRecord* read_ring_for(Ipc& ip, PeerId to) {
    std::lock_guard lk(ip.mu);
    if (auto rx = ip.rx_ring.find(to); rx != ip.rx_ring.end()) {
        if (auto r = ip.rings.find(rx->second); r != ip.rings.end()) return r->second.get();
    }
    if (auto tx = ip.tx_ring.find(to); tx != ip.tx_ring.end()) {
        if (auto r = ip.rings.find(tx->second); r != ip.rings.end()) return r->second.get();
    }
    return nullptr;
}

RingRecord* ring_for(Ipc& ip, PeerId to) {
    std::lock_guard lk(ip.mu);
    auto pit = ip.peers.find(to);
    if (pit == ip.peers.end() || pit->second->dead) return nullptr;
    PipeId deliver = pit->second->events;
    auto it = ip.tx_ring.find(to);
    if (it != ip.tx_ring.end()) {
        auto r = ip.rings.find(it->second);
        if (r != ip.rings.end()) return r->second.get();
    }
    RingId rid = ip.next_ring++;
    auto rr = std::make_unique<RingRecord>(rid, to, RingDir::kTx, deliver, kRingBytes);
    RingRecord* raw = rr.get();
    OpCtx wake_op{};
    wake_op.kind = IoKind::kEventFdWake;
    wake_op.fd = raw->ring.wake_fd();
    wake_op.source = to;
    wake_op.pipe = ip.inbox;
    wake_op.buf = &raw->wake_buf;
    wake_op.len = sizeof(raw->wake_buf);
    wake_op.row = &kOpUringIo;
    raw->wake = wake_op;
    raw->wake_armed = true;
    ip.rings.emplace(rid, std::move(rr));
    ip.tx_ring[to] = rid;
    disp::submit_op(ip.d, wake_op);
    return raw;
}

void on_wake(Ipc& ip, const Event& ev) {
    RingRecord* rr = read_ring_for(ip, ev.source);
    if (!rr || !rr->wake_armed) return;
    disp::submit_op(ip.d, rr->wake);
    std::lock_guard lk(rr->mu);
    if (rr->pull) {
        rr->cv.notify_all();
        return;
    }
    drain_ring(ip, *rr);
}

void on_broken(Ipc& ip, const Event& ev) {
    const auto& io = std::any_cast<IoResult>(ev.payload);
    close_peer(ip, ev.source, io.err);
}

int try_connect_path(const std::string& path) {
    sockaddr_un addr{};
    if (path.size() >= sizeof(addr.sun_path)) return -1;
    addr.sun_family = AF_UNIX;
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
        ::close(fd);
        return -1;
    }
    ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    return fd;
}

void install_reconnected_fd(Ipc& ip, PeerRecord& rec, int fd) {
    OpCtx op{};
    {
        std::lock_guard lk(ip.mu);
        if (ip.stopped()) {
            ::close(fd);
            return;
        }
        rec.fd = fd;
        rec.dead = false;
        rec.inbound_acc.clear();
        rec.backoff_step = 0;
        op = make_read_op(ip, rec);
        rec.read_op = op;
    }
    disp::submit_op(ip.d, op);
}

void on_reconnect(Ipc& ip, PeerId pid) {
    PeerRecord* rec = lookup_peer(ip, pid);
    if (!rec || !rec->connector || ip.stopped()) return;
    rec->reconnect_th = 0;
    if (!rec->dead) return;
    const int fd = try_connect_path(rec->path);
    if (fd < 0) {
        schedule_reconnect(ip, pid);
        return;
    }
    install_reconnected_fd(ip, *rec, fd);
}

void on_timeout(Ipc& ip, RequestId id) {
    with(settle(ip.pending, id, kOpIpcRequest, &ip.timer), [&](RequestEntry& e) {
        disp::post(ip.d, make_timeout_event(id, e.reply, clock_ns()));
    });
}

void on_ipc_event(Ipc& ip, const Event& ev) {
    with(ev, {
        {kTypeIoReadDone,   [&](const Event& e){ on_read_done(ip, e); }},
        {kTypeIoWriteDone,  [&](const Event& e){ on_write_done(ip, e); }},
        {kTypeWake,         [&](const Event& e){ on_wake(ip, e); }},
        {kTypeError,        [&](const Event& e){ on_broken(ip, e); }},
        {kTypeIpcTimeout,   [&](const Event& e){
            on_timeout(ip, std::any_cast<IpcTimeoutPayload>(e.payload).id);
        }},
        {kTypeIpcReconnect, [&](const Event& e){
            on_reconnect(ip, std::any_cast<IpcReconnectPayload>(e.payload).peer);
        }},
    });
}

void acceptor_loop(Ipc& ip) {
    for (;;) {
        const int lfd = ip.listen_fd.load();
        const int stop_wake_fd = ip.stop_fd.load();
        if (lfd < 0 || stop_wake_fd < 0) break;
        pollfd fds[2] = {{lfd, POLLIN, 0}, {stop_wake_fd, POLLIN, 0}};
        if (pollany::any(fds, stop_wake_fd, -1) != pollany::Result::kReady) break;
        if (fds[0].revents & POLLIN) {
            const int client_fd = ::accept(lfd, nullptr, nullptr);
            if (client_fd >= 0) {
                ::fcntl(client_fd, F_SETFL, ::fcntl(client_fd, F_GETFL, 0) | O_NONBLOCK);
                register_peer(ip, client_fd, ip.listen_events);
            }
        }
    }
}

}

RingId install_ring(Ipc& ip, PeerId peer, RingDir dir, ShmRing&& ring, PipeId deliver,
                    bool arm_wake) {
    if (!ring.ok()) return 0;
    RingId rid = 0;
    OpCtx wake_op{};
    {
        std::lock_guard lk(ip.mu);
        auto pit = ip.peers.find(peer);
        if (pit == ip.peers.end() || pit->second->dead) return 0;
        auto& table = dir == RingDir::kTx ? ip.tx_ring : ip.rx_ring;
        if (table.find(peer) != table.end()) return 0;
        rid = ip.next_ring++;
        auto rec = std::make_unique<RingRecord>(rid, peer, dir, deliver, std::move(ring));
        RingRecord* raw = rec.get();
        if (arm_wake) {
            wake_op.kind = IoKind::kEventFdWake;
            wake_op.fd = raw->ring.wake_fd();
            wake_op.source = peer;
            wake_op.pipe = ip.inbox;
            wake_op.buf = &raw->wake_buf;
            wake_op.len = sizeof(raw->wake_buf);
            wake_op.row = &kOpUringIo;
            raw->wake = wake_op;
            raw->wake_armed = true;
        }
        ip.rings.emplace(rid, std::move(rec));
        table[peer] = rid;
    }
    if (arm_wake) disp::submit_op(ip.d, wake_op);
    return rid;
}

bool adopt_data_rings(Ipc& ip, PeerId hub, int tx_memfd, int tx_efd,
                      int rx_memfd, int rx_efd) {
    ShmRing tx(tx_memfd, tx_efd);
    ShmRing rx(rx_memfd, rx_efd);
    return with(live(ip), [&]() -> bool {
        if (!tx.ok() || !rx.ok()) return false;
        PeerRecord* rec = lookup_peer(ip, hub);
        if (!rec || rec->dead) return false;
        const PipeId deliver = rec->events;
        const RingId tx_id = install_ring(ip, hub, RingDir::kTx, std::move(tx), deliver, false);
        if (tx_id == 0) return false;
        const RingId rx_id = install_ring(ip, hub, RingDir::kRx, std::move(rx), deliver, true);
        if (rx_id == 0) {
            std::lock_guard lk(ip.mu);
            ip.rings.erase(tx_id);
            ip.tx_ring.erase(hub);
            return false;
        }
        return true;
    });
}

IpcPtr create(Dispatcher& d, Timer& t) {
    IpcPtr ip(new Ipc(d, t));
    ip->inbox = disp::open_pipe(d, [raw = ip.get()](const Event& ev) { on_ipc_event(*raw, ev); });
    return ip;
}

void listen(Ipc& ip, const std::string& path, PipeId events) {
    with(live(ip), [&] {
        if (ip.listen_fd.load() >= 0) return;
        sockaddr_un addr{};
        if (path.size() >= sizeof(addr.sun_path)) return;
        addr.sun_family = AF_UNIX;
        const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return;
        std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
        ::unlink(path.c_str());
        if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 ||
            ::listen(fd, 16) != 0) {
            ::close(fd);
            return;
        }
        ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        const int stop_wake_fd = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        ip.listen_fd = fd;
        ip.stop_fd = stop_wake_fd;
        ip.listen_path = path;
        ip.listen_events = events;
        ip.acceptor = std::thread([&ip] { acceptor_loop(ip); });
    });
}

PeerId connect(Ipc& ip, const std::string& path, PipeId events) {
    return with(live(ip), [&]() -> PeerId {
        sockaddr_un addr{};
        if (path.size() >= sizeof(addr.sun_path)) return 0;
        addr.sun_family = AF_UNIX;
        const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return 0;
        std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
            ::close(fd);
            return 0;
        }
        ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        return register_peer(ip, fd, events, true, path);
    });
}

RequestId request(Ipc& ip, PeerId to, IpcMessage msg, PipeId reply, uint64_t timeout_ns) {

    return with(live(ip),
                ticket(ip.pending, RequestEntry{to, reply}, kOpIpcRequest, nullptr, 0, Event{}),
                [&](RequestEntry& e) -> RequestId {
        const RequestId id = e.id;
        msg.head.type = uint16_t(EventType(kTypeIpcRequest));
        msg.head.request_id = id;
        msg.head.error_code = 0;
        if (msg.body.size() > kMaxPayload) {
            fail_request(ip, e, int32_t(IpcError::kTooLarge));
            return id;
        }
        e.th = tmr::after(ip.timer, timeout_ns, make_timeout_tpl(id, ip.inbox));
        if (!send_msg(ip, to, std::move(msg)))
            fail_request(ip, e, int32_t(IpcError::kBroken));
        return id;
    });
}

void respond(Ipc& ip, PeerId to, RequestId id, IpcMessage msg, int32_t err) {
    with(live(ip), [&] {
        msg.head.type = uint16_t(EventType(kTypeIpcResponse));
        msg.head.request_id = id;
        msg.head.error_code = err;
        (void)send_msg(ip, to, std::move(msg));
    });
}

void notify(Ipc& ip, PeerId to, IpcMessage msg) {
    with(live(ip), [&] {
        msg.head.type = uint16_t(EventType(kTypeIpcNotify));
        msg.head.request_id = 0;
        msg.head.error_code = 0;
        (void)send_msg(ip, to, std::move(msg));
    });
}

bool write_data(Ipc& ip, PeerId to, std::span<const std::byte> data) {
    return with(live(ip), [&]() -> bool {
        RingRecord* rr = ring_for(ip, to);
        if (!rr) return false;
        std::lock_guard lk(rr->wlock);
        return rr->ring.put(data);
    });
}

void release(Ipc& ip, DataBlockView& v) {
    with(live(ip), [&] {
        RingRecord* rr = find_ring(ip, v.ring);
        if (rr) rr->ring.consume(v);
    });
}

std::optional<DataBlockView> take_data(Ipc& ip, PeerId to, uint64_t timeout_ns) {
    std::optional<DataBlockView> out;
    with(live(ip), [&] {
        RingRecord* rr = read_ring_for(ip, to);
        if (!rr) rr = ring_for(ip, to);
        if (!rr) {
            std::this_thread::sleep_for(std::chrono::nanoseconds(timeout_ns));
            return;
        }
        std::unique_lock lk(rr->mu);
        rr->pull = true;
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::nanoseconds(timeout_ns);
        for (;;) {
            if (auto v = take_one(ip, *rr)) {
                out = *v;
                return;
            }
            if (rr->cv.wait_until(lk, deadline) == std::cv_status::timeout) return;
        }
    });
    return out;
}

namespace {

void stop_acceptor(Ipc& ip) {
    const int stop_wake_fd = ip.stop_fd.load();
    if (stop_wake_fd >= 0) { uint64_t one = 1; (void)::write(stop_wake_fd, &one, sizeof one); }
    if (ip.acceptor.joinable()) ip.acceptor.join();
}

void close_inbox(Ipc& ip) { disp::close_pipe(ip.d, ip.inbox); }

void fail_pending_requests(Ipc& ip) {
    for (auto& entry : ip.pending.take_all()) {
        if (entry.th) tmr::cancel(ip.timer, entry.th);
        disp::post(ip.d, make_err_event(entry.id, entry.reply, int32_t(IpcError::kBroken),
                                        clock_ns()));
    }
}

void close_connections(Ipc& ip) {
    const int listen_fd = ip.listen_fd.exchange(-1);
    {
        std::lock_guard lk(ip.mu);
        for (auto& [_, rec] : ip.peers) {
            if (rec->reconnect_th) {
                tmr::cancel(ip.timer, rec->reconnect_th);
                rec->reconnect_th = 0;
            }
            if (rec->fd >= 0) {
                disp::cancel_fd(ip.d, rec->fd);
                ::shutdown(rec->fd, SHUT_RDWR);
                ::close(rec->fd);
                rec->fd = -1;
            }
            rec->dead = true;
            {
                std::lock_guard wl(rec->wmu);
                rec->wq.clear();
                rec->writing = false;
                rec->write_off = 0;
                rec->wcv.notify_all();
            }
        }
        for (auto& [_, rr] : ip.rings) disp::cancel_fd(ip.d, rr->ring.wake_fd());
        ip.rings.clear();
        ip.tx_ring.clear();
        ip.rx_ring.clear();
    }
    if (listen_fd >= 0) ::close(listen_fd);
    const int stop_wake_fd = ip.stop_fd.exchange(-1);
    if (stop_wake_fd >= 0) ::close(stop_wake_fd);
    if (!ip.listen_path.empty()) { ::unlink(ip.listen_path.c_str()); ip.listen_path.clear(); }
}

}

void stop(Ipc& ip) {
    if (!ip.running.exchange(false)) return;
    stop_acceptor(ip);
    close_inbox(ip);
    fail_pending_requests(ip);
    close_connections(ip);
}

void set_backoff_rows(Ipc& ip, std::span<const Backoff> rows) {
    std::lock_guard lk(ip.mu);
    ip.backoff.assign(rows.begin(), rows.end());
    if (ip.backoff.empty()) ip.backoff.push_back(Backoff{0, 10'000'000ull});
}

struct BlockCtx {
    Ipc*        ip;
    DataBlockView* view;
};

Aspect block(Ipc& ip, DataBlockView& view) {
    auto* ctx = new BlockCtx{&ip, &view};
    Aspect aspect{};
    aspect.state = ctx;
    aspect.enter = nullptr;
    aspect.exit = [](void* state) {
        auto* ctx = static_cast<BlockCtx*>(state);
        release(*ctx->ip, *ctx->view);
        delete ctx;
    };
    aspect.name = "block";
    aspect.subject = &view;
    return aspect;
}

std::vector<PeerId> peer_ids(Ipc& ip) {
    std::lock_guard lk(ip.mu);
    std::vector<PeerId> out;
    for (auto& [id, rec] : ip.peers)
        if (!rec->dead) out.push_back(id);
    return out;
}

void kill_peer(Ipc& ip, PeerId pid) {
    if (PeerRecord* rec = lookup_peer(ip, pid); rec && rec->fd >= 0)
        ::shutdown(rec->fd, SHUT_RDWR);
}

int peer_fd(Ipc& ip, PeerId pid) {
    PeerRecord* rec = lookup_peer(ip, pid);
    return rec ? rec->fd : -1;
}

size_t pending_count(Ipc& ip) { return ip.pending.size(); }
size_t late_response_count(Ipc& ip) { return ip.pending.late_drops; }
size_t unknown_type_count(Ipc& ip) { return ip.unknown.load(); }

void skip_ring_seq(Ipc& ip, PeerId to, uint64_t count) {
    RingRecord* rr = nullptr;
    {
        std::lock_guard lk(ip.mu);
        auto it = ip.tx_ring.find(to);
        if (it != ip.tx_ring.end()) {
            auto r = ip.rings.find(it->second);
            if (r != ip.rings.end()) rr = r->second.get();
        }
    }
    if (rr) rr->ring.skip_seq(count);
}

}

void IpcDeleter::operator()(Ipc* p) const {
    if (p) {
        ipc::stop(*p);
        delete p;
    }
}
