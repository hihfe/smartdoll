#include "hub_relay.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <utility>

#include <nlohmann/json.hpp>

#include "relay.h"
#include "trace.h"
#include "with.h"

namespace doll::hub {
namespace {

using json = nlohmann::json;

constexpr uint64_t kForwardTimeoutNs = 10'000'000'000ull;

struct NotifyRoute {
    uint8_t src;
    uint8_t dst;
};

constexpr NotifyRoute kNotifyRoutes[] = {
    {relay::kRoleNet, relay::kRoleAi},
    {relay::kRoleStio, relay::kRoleDlg},
    {relay::kRoleAi, relay::kRoleDlg},
    {relay::kRoleBionic, relay::kRoleDlg},
    {relay::kRoleTxio, relay::kRoleBionic},
};

uint8_t notify_target(uint8_t src) {
    for (const NotifyRoute& row : kNotifyRoutes)
        if (row.src == src) return row.dst;
    return 0;
}

uint8_t role_of_name(const std::string& name) {
    if (name == "stio") return relay::kRoleStio;
    if (name == "ai") return relay::kRoleAi;
    if (name == "dialog") return relay::kRoleDlg;
    if (name == "net") return relay::kRoleNet;
    if (name == "txio") return relay::kRoleTxio;
    if (name == "bionic") return relay::kRoleBionic;
    if (name == "hub") return relay::kRoleHub;
    return 0;
}

std::string name_of_role(uint8_t role) {
    switch (role) {
        case relay::kRoleStio: return "stio";
        case relay::kRoleAi: return "ai";
        case relay::kRoleDlg: return "dialog";
        case relay::kRoleNet: return "net";
        case relay::kRoleTxio: return "txio";
        case relay::kRoleBionic: return "bionic";
        default: return "hub";
    }
}

}

Relay::Relay(Dispatcher& d, Timer& t, Ipc& ipc) : d_(d), t_(t), ipc_(ipc) {
    inbox_ = disp::open_pipe(d_, [this](const Event& ev) { on_event(ev); });
}

Relay::~Relay() {
    if (inbox_ != kNoPipe) disp::close_pipe(d_, inbox_);
}

PeerId Relay::peer_of(uint8_t role) const {
    std::lock_guard lk(role_mu_);
    auto it = peers_.find(role);
    return it == peers_.end() ? 0 : it->second;
}

uint8_t Relay::role_of(PeerId peer) const {
    std::lock_guard lk(role_mu_);
    auto it = roles_.find(peer);
    return it == roles_.end() ? 0 : it->second;
}

size_t Relay::bound_roles() const {
    std::lock_guard lk(role_mu_);
    return roles_.size();
}

void Relay::finish(int code) {
    if (!done_.exchange(true, std::memory_order_acq_rel)) exit_code_.store(code);
}

bool Relay::bind(PeerId peer, const std::string& name) {
    const uint8_t role = role_of_name(name);
    if (role == 0 || role == relay::kRoleHub) return false;
    {
        std::lock_guard lk(role_mu_);
        if (roles_.contains(peer)) return roles_.at(peer) == role;
        roles_[peer] = role;
        peers_[role] = peer;
    }
    if (doll::trace::enabled()) std::fprintf(stderr, "[relay] bind role=%u peer=%u\n", unsigned(role), peer);
    if (hook_ && !hook_(role, peer)) {
        finish(1);
        return false;
    }
    flush_notifies(role);
    flush_requests();
    return true;
}

void Relay::send_notify(uint8_t role, const std::string& body) {
    const PeerId peer = peer_of(role);
    if (peer == 0) {
        notify_queue_.push_back(QueuedNotify{role, body});
        return;
    }
    IpcMessage message{};
    message.body = body;
    ipc::notify(ipc_, peer, std::move(message));
}

void Relay::flush_notifies(uint8_t role) {
    const PeerId peer = peer_of(role);
    if (peer == 0) return;
    std::vector<QueuedNotify> rest;
    for (const QueuedNotify& item : notify_queue_) {
        if (item.dst != role) {
            rest.push_back(item);
            continue;
        }
        IpcMessage message{};
        message.body = item.body;
        ipc::notify(ipc_, peer, std::move(message));
    }
    notify_queue_.swap(rest);
}

void Relay::forward_request(uint8_t dst, PeerId origin, RequestId origin_req,
                            const std::string& body) {
    const PeerId target = peer_of(dst);
    if (target == 0) {
        request_queue_.push_back(QueuedRequest{origin, origin_req, dst, body});
        return;
    }
    IpcMessage message{};
    message.body = body;
    const RequestId id = ipc::request(ipc_, target, std::move(message), inbox_, kForwardTimeoutNs);
    pending_[id] = Pending{origin, origin_req, dst};
    if (doll::trace::enabled())
        std::fprintf(stderr, "[relay] forward origin=%u req=%llu -> role=%u peer=%u hid=%llu\n",
                     origin, (unsigned long long)origin_req, unsigned(dst), target,
                     (unsigned long long)id);
}

void Relay::flush_requests() {
    std::vector<QueuedRequest> queued;
    queued.swap(request_queue_);
    for (const QueuedRequest& item : queued)
        forward_request(item.dst, item.origin, item.origin_req, item.body);
}

void Relay::fail_pending(PeerId target, int32_t err) {
    std::map<RequestId, Pending> pending;
    {
        for (auto it = pending_.begin(); it != pending_.end();) {
            if (peer_of(it->second.dst) == target) {
                pending.emplace(it->first, it->second);
                it = pending_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& [id, item] : pending) {
        (void)id;
        IpcMessage response{};
        response.body = R"({"ok":false,"task":0})";
        ipc::respond(ipc_, item.origin, item.origin_req, std::move(response), err);
    }
}

void Relay::on_request(const IpcMessageView& view) {
    const uint8_t src = role_of(view.from);
    if (doll::trace::enabled())
        std::fprintf(stderr, "[relay] request from role=%u\n", unsigned(src));
    uint8_t dst = 0;
    if (src == relay::kRoleDlg) dst = relay::kRoleAi;
    else if (src == relay::kRoleAi) dst = relay::kRoleNet;
    if (dst == 0) {
        IpcMessage response{};
        response.body = R"({"ok":false,"task":0})";
        ipc::respond(ipc_, view.from, view.head.request_id, std::move(response),
                     int32_t(IpcError::kRejected));
        return;
    }
    forward_request(dst, view.from, view.head.request_id, view.body);
}

void Relay::on_response(const IpcMessageView& view) {
    auto it = pending_.find(view.head.request_id);
    if (it == pending_.end()) return;
    const Pending target = it->second;
    pending_.erase(it);
    if (doll::trace::enabled())
        std::fprintf(stderr, "[relay] response hid=%llu err=%d body=%s\n",
                     (unsigned long long)view.head.request_id, view.head.error_code,
                     view.body.c_str());
    IpcMessage response{};
    response.body = view.body;
    ipc::respond(ipc_, target.origin, target.origin_req, std::move(response),
                 view.head.error_code);
}

void Relay::on_notify(const IpcMessageView& view) {
    const json parsed = json::parse(view.body, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) return;

    if (parsed.contains("hello") && parsed["hello"].is_string()) {
        bind(view.from, parsed["hello"].get<std::string>());
        return;
    }
    if (parsed.contains("bye") ||
        (parsed.contains("op") && parsed["op"].is_string() &&
         parsed["op"].get<std::string>() == "bye")) {
        const bool ok = !parsed.contains("ok") ||
                        !parsed["ok"].is_boolean() || parsed["ok"].get<bool>();
        if (doll::trace::enabled()) std::fprintf(stderr, "[relay] bye ok=%d\n", ok ? 1 : 0);
        finish(ok ? 0 : 1);
        return;
    }
    if (parsed.contains("dst") && parsed["dst"].is_string()) {
        const uint8_t dst = role_of_name(parsed["dst"].get<std::string>());
        if (dst != 0 && dst != relay::kRoleHub) send_notify(dst, view.body);
        return;
    }
    const uint8_t src = role_of(view.from);
    const uint8_t dst = notify_target(src);
    if (dst == 0) return;
    if (doll::trace::enabled())
        std::fprintf(stderr, "[relay] notify src=%u -> role=%u body=%.120s\n", unsigned(src),
                     unsigned(dst), view.body.c_str());
    send_notify(dst, view.body);
}

void Relay::on_data(const Event& ev) {
    auto view = std::any_cast<DataBlockView>(ev.payload);
    const std::span<const std::byte> data(static_cast<const std::byte*>(view.data), view.len);
    const uint8_t src = role_of(ev.source);
    bool forwarded = false;

    if (src == relay::kRoleDlg) {
        if (data.size() >= relay::kTagBytes) {
            const uint8_t dst = static_cast<uint8_t>(data[0]);
            const PeerId target = relay::known_role(dst) && dst != relay::kRoleDlg
                                      ? peer_of(dst)
                                      : 0;
            if (target != 0 && data.size() > relay::kTagBytes)
                forwarded = ipc::write_data(ipc_, target, data.subspan(relay::kTagBytes));
        }
    } else if (src == relay::kRoleStio || src == relay::kRoleAi ||
               src == relay::kRoleNet) {
        const PeerId target = peer_of(relay::kRoleDlg);
        if (target != 0 && !data.empty()) {
            std::vector<std::byte> out(relay::kTagBytes + data.size());
            out[0] = std::byte(src);
            std::memcpy(out.data() + relay::kTagBytes, data.data(), data.size());
            forwarded = ipc::write_data(ipc_, target, out);
        }
    }
    if (!forwarded) drops_.fetch_add(1, std::memory_order_relaxed);
    ipc::release(ipc_, view);
}

void Relay::on_broken(PeerId peer, int32_t why) {
    (void)why;
    uint8_t role = 0;
    {
        std::lock_guard lk(role_mu_);
        auto it = roles_.find(peer);
        if (it != roles_.end()) {
            role = it->second;
            roles_.erase(it);
            auto pit = peers_.find(role);
            if (pit != peers_.end() && pit->second == peer) peers_.erase(pit);
        }
    }
    if (doll::trace::enabled()) std::fprintf(stderr, "[relay] broken peer=%u role=%u\n", peer, unsigned(role));
    if (role == relay::kRoleDlg) {
        finish(1);
        return;
    }
    fail_pending(peer, int32_t(IpcError::kBroken));
    if (role == relay::kRoleNet) {
        const json body{{"op", "peer_down"}, {"role", "net"}};
        send_notify(relay::kRoleAi, body.dump());
    } else if (role != 0) {
        const json body{{"op", "peer_down"}, {"role", name_of_role(role)}};
        send_notify(relay::kRoleDlg, body.dump());
    }
}

void Relay::on_event(const Event& ev) {
    if (done_.load(std::memory_order_acquire)) return;
    with(ev, {
        {kTypeIpcRequest,  [&](const Event& e) {
             on_request(std::any_cast<IpcMessageView>(e.payload));
         }},
        {kTypeIpcResponse, [&](const Event& e) {
             on_response(std::any_cast<IpcMessageView>(e.payload));
         }},
        {kTypeIpcNotify,   [&](const Event& e) {
             on_notify(std::any_cast<IpcMessageView>(e.payload));
         }},
        {kTypeIpcDataReady, [&](const Event& e) { on_data(e); }},
        {kTypeIpcBroken,   [&](const Event& e) { on_broken(e.source, 0); }},
    });
}

}
