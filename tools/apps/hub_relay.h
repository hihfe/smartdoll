#pragma once

// ===== hub_relay.h：hub 的星型转发（控制面请求/通知 + 数据面角色路由） =====
// hub 不做业务、不解释 PCM：只按 hello 绑定的角色转发。
//   · request：dialog → ai；响应按 Pending 表回 origin。
//   · notify：ai/stio → dialog 原样转发；dialog → 指定 dst 角色（可缓冲到绑定）。
//   · data：叶子上行加 1 字节源角色后转 dialog；dialog 下行剥 1 字节目标角色后转叶子。
// 02 只搬运字节；标签约定见 include/relay.h。
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "disp.h"
#include "ipc.h"

namespace doll::hub {

class Relay {
public:
    using BoundHook = std::function<bool(uint8_t role, PeerId peer)>;

    Relay(Dispatcher&, Timer&, Ipc&);
    ~Relay();

    PipeId inbox() const { return inbox_; }

    void set_bound_hook(BoundHook hook) { hook_ = std::move(hook); }

    bool done() const { return done_.load(std::memory_order_acquire); }
    int  exit_code() const { return exit_code_.load(std::memory_order_acquire); }

    PeerId   peer_of(uint8_t role) const;
    uint8_t  role_of(PeerId peer) const;
    size_t   bound_roles() const;
    uint64_t data_drops() const { return drops_.load(std::memory_order_relaxed); }

private:
    void on_event(const Event&);
    void on_request(const IpcMessageView&);
    void on_response(const IpcMessageView&);
    void on_notify(const IpcMessageView&);
    void on_data(const Event&);
    void on_broken(PeerId, int32_t why);

    bool bind(PeerId, const std::string& name);
    void flush_notifies(uint8_t role);
    void flush_requests();
    void send_notify(uint8_t role, const std::string& body);
    void forward_request(uint8_t dst, PeerId origin, RequestId origin_req,
                         const std::string& body);
    void fail_pending(PeerId target, int32_t err);
    void finish(int code);

    struct Pending {
        PeerId    origin = 0;
        RequestId origin_req = 0;
        uint8_t   dst = 0;
    };
    struct QueuedNotify {
        uint8_t     dst = 0;
        std::string body;
    };
    struct QueuedRequest {
        PeerId      origin = 0;
        RequestId   origin_req = 0;
        uint8_t     dst = 0;
        std::string body;
    };

    Dispatcher& d_;
    Timer&      t_;
    Ipc&        ipc_;
    PipeId      inbox_ = kNoPipe;
    BoundHook   hook_;

    mutable std::mutex role_mu_;
    std::map<PeerId, uint8_t> roles_;
    std::map<uint8_t, PeerId> peers_;
    std::map<RequestId, Pending> pending_;
    std::vector<QueuedNotify> notify_queue_;
    std::vector<QueuedRequest> request_queue_;

    std::atomic<bool> done_{false};
    std::atomic<int>  exit_code_{0};
    std::atomic<uint64_t> drops_{0};
};

}  // namespace doll::hub
