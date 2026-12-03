// hub 星型转发机制测：hello 角色绑定、请求代理（含 ai 未到时的缓冲）、响应回 origin、
// notify 转发、非 dialog/ai 请求拒绝。数据面路由由四进程 e2e 覆盖。
#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "common/fixture.h"
#include "hub_relay.h"
#include "ipc.h"
#include "ipc_internal.h"
#include "relay.h"
#include "tmr.h"

using namespace doll::test;

namespace {

std::atomic<int> g_hub_sock{0};

constexpr auto kWait = std::chrono::milliseconds(3000);

struct HubHarness {
    LoopFixture f;
    TimerPtr    t;
    IpcPtr      ip;
    EventBox    dlg_box;
    EventBox    ai_box;
    EventBox    stio_box;
    EventBox    net_box;
    std::unique_ptr<doll::hub::Relay> relay;
    std::string path;
    PeerId      dlg_id = 0;
    PeerId      ai_id = 0;
    PeerId      stio_id = 0;
    PeerId      net_id = 0;
    bool        up = false;

    HubHarness() : t(tmr::create(*f.d)), ip(ipc::create(*f.d, *t)), dlg_box(*f.d), ai_box(*f.d), stio_box(*f.d), net_box(*f.d) {
        path = "/tmp/doll-hub-test-" + std::to_string(::getpid()) + "-" +
               std::to_string(g_hub_sock.fetch_add(1)) + ".sock";
        relay = std::make_unique<doll::hub::Relay>(*f.d, *t, *ip);
        ipc::listen(*ip, path, relay->inbox());
    }

    ~HubHarness() {
        relay.reset();
        ipc::stop(*ip);
        ::unlink(path.c_str());
    }

    void say_hello(PeerId who, const char* role) {
        IpcMessage message{};
        message.body = std::string(R"({"hello":")") + role + R"("})";
        ipc::notify(*ip, who, std::move(message));
    }

    std::optional<IpcMessageView> wait_message(const EventBox& box, EventType type,
                                               std::chrono::milliseconds timeout = kWait) {
        const bool ready = wait_until([&] { return box.count(type) > 0; }, timeout);
        if (!ready) return std::nullopt;
        for (const Event& ev : box.all())
            if (ev.type == type) return std::any_cast<IpcMessageView>(ev.payload);
        return std::nullopt;
    }
};

}  // namespace

TEST_CASE("hub：hello 绑定角色后 dialog 请求经 ai 往返", "[hub][mech]") {
    struct Fx {
        std::unique_ptr<HubHarness> h;
        size_t roles = 0;
        RequestId request = 0;
        std::optional<IpcMessageView> received;
        std::optional<IpcMessageView> responded;
        bool delivered = false;
    };

    auto build_bound_hub = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<HubHarness>();
        fx->h->dlg_id = ipc::connect(*fx->h->ip, fx->h->path, fx->h->dlg_box.pipe());
        fx->h->ai_id = ipc::connect(*fx->h->ip, fx->h->path, fx->h->ai_box.pipe());
        fx->h->say_hello(fx->h->dlg_id, "dialog");
        fx->h->say_hello(fx->h->ai_id, "ai");
        fx->h->up = wait_until([&] { return fx->h->relay->bound_roles() == 2; }, kWait);
        return fx;
    };
    auto run_request_round_trip = [](Fx& fx) {
        fx.roles = fx.h->relay->bound_roles();
        IpcMessage message{};
        message.body = R"({"op":"asr_open","src":7})";
        fx.request = ipc::request(*fx.h->ip, fx.h->dlg_id, std::move(message),
                                  fx.h->dlg_box.pipe(), 2'000'000'000ull);
        fx.received = fx.h->wait_message(fx.h->ai_box, kTypeIpcRequest);
        if (fx.received) {
            IpcMessage response{};
            response.body = R"({"ok":true,"task":9})";
            ipc::respond(*fx.h->ip, fx.received->from, fx.received->head.request_id,
                         std::move(response), 0);
        }
        fx.responded = fx.h->wait_message(fx.h->dlg_box, kTypeIpcResponse);
        fx.delivered = fx.received.has_value() && fx.responded.has_value();
    };
    auto expect_round_trip = [](const Fx& fx) {
        REQUIRE(fx.h->up);
        REQUIRE(fx.roles == 2u);
        REQUIRE(fx.delivered);
        REQUIRE(fx.received->body == R"({"op":"asr_open","src":7})");
        REQUIRE(fx.responded->head.request_id == fx.request);
        REQUIRE(fx.responded->head.error_code == 0);
        REQUIRE(fx.responded->body == R"({"ok":true,"task":9})");
    };

    auto fx = build_bound_hub();
    run_request_round_trip(*fx);
    expect_round_trip(*fx);
}

TEST_CASE("hub：ai 未到时 dialog 请求缓冲，绑定后补发", "[hub][mech]") {
    struct Fx {
        std::unique_ptr<HubHarness> h;
        RequestId request = 0;
        std::optional<IpcMessageView> received;
        bool buffered = false;
        bool completed = false;
        std::vector<Event> responses;
    };

    auto build_dialog_only = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<HubHarness>();
        fx->h->dlg_id = ipc::connect(*fx->h->ip, fx->h->path, fx->h->dlg_box.pipe());
        fx->h->say_hello(fx->h->dlg_id, "dialog");
        wait_until([&] { return fx->h->relay->bound_roles() == 1; }, kWait);
        return fx;
    };
    auto run_buffer_then_bind = [](Fx& fx) {
        IpcMessage message{};
        message.body = R"({"op":"llm","messages":"[]"})";
        fx.request = ipc::request(*fx.h->ip, fx.h->dlg_id, std::move(message),
                                  fx.h->dlg_box.pipe(), 2'000'000'000ull);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        fx.buffered = fx.h->ai_box.count(kTypeIpcRequest) == 0;
        fx.h->ai_id = ipc::connect(*fx.h->ip, fx.h->path, fx.h->ai_box.pipe());
        fx.h->say_hello(fx.h->ai_id, "ai");
        wait_until([&] { return fx.h->relay->bound_roles() == 2; }, kWait);
        fx.received = fx.h->wait_message(fx.h->ai_box, kTypeIpcRequest);
        if (fx.received) {
            IpcMessage response{};
            response.body = R"({"ok":true,"task":11})";
            ipc::respond(*fx.h->ip, fx.received->from, fx.received->head.request_id,
                         std::move(response), 0);
        }
        fx.h->dlg_box.wait_type(kTypeIpcResponse, kWait);
        fx.completed = fx.h->dlg_box.count(kTypeIpcResponse) == 1;
        fx.responses = fx.h->dlg_box.all();
    };
    auto expect_flush = [](const Fx& fx) {
        REQUIRE(fx.buffered);
        REQUIRE(fx.received.has_value());
        REQUIRE(fx.completed);
        bool matched = false;
        for (const Event& ev : fx.responses) {
            if (ev.type != kTypeIpcResponse) continue;
            const auto view = std::any_cast<IpcMessageView>(ev.payload);
            if (view.head.request_id == fx.request && view.body == R"({"ok":true,"task":11})")
                matched = true;
        }
        REQUIRE(matched);
    };

    auto fx = build_dialog_only();
    run_buffer_then_bind(*fx);
    expect_flush(*fx);
}

TEST_CASE("hub：非 dialog/ai 来源的请求回 kRejected", "[hub][mech]") {
    struct Fx {
        std::unique_ptr<HubHarness> h;
        std::optional<IpcMessageView> rejected;
    };

    auto build_all_bound = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<HubHarness>();
        fx->h->dlg_id = ipc::connect(*fx->h->ip, fx->h->path, fx->h->dlg_box.pipe());
        fx->h->ai_id = ipc::connect(*fx->h->ip, fx->h->path, fx->h->ai_box.pipe());
        fx->h->stio_id = ipc::connect(*fx->h->ip, fx->h->path, fx->h->stio_box.pipe());
        fx->h->say_hello(fx->h->dlg_id, "dialog");
        fx->h->say_hello(fx->h->ai_id, "ai");
        fx->h->say_hello(fx->h->stio_id, "stio");
        wait_until([&] { return fx->h->relay->bound_roles() == 3; }, kWait);
        return fx;
    };
    auto run_stio_request = [](Fx& fx) {
        IpcMessage message{};
        message.body = R"({"op":"asr_open"})";
        ipc::request(*fx.h->ip, fx.h->stio_id, std::move(message), fx.h->stio_box.pipe(),
                     2'000'000'000ull);
        fx.rejected = fx.h->wait_message(fx.h->stio_box, kTypeIpcResponse);
    };
    auto expect_rejected = [](const Fx& fx) {
        REQUIRE(fx.rejected.has_value());
        REQUIRE(fx.rejected->head.error_code == int32_t(IpcError::kRejected));
    };

    auto fx = build_all_bound();
    run_stio_request(*fx);
    expect_rejected(*fx);
}

TEST_CASE("hub：net 断连向 ai 发 peer_down=net", "[hub][mech]") {
    struct Fx {
        std::unique_ptr<HubHarness> h;
        std::optional<IpcMessageView> notice;
    };

    auto build_bound_net = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<HubHarness>();
        fx->h->ai_id = ipc::connect(*fx->h->ip, fx->h->path, fx->h->ai_box.pipe());
        fx->h->net_id = ipc::connect(*fx->h->ip, fx->h->path, fx->h->net_box.pipe());
        fx->h->say_hello(fx->h->ai_id, "ai");
        fx->h->say_hello(fx->h->net_id, "net");
        wait_until([&] { return fx->h->relay->bound_roles() == 2; }, kWait);
        return fx;
    };
    auto run_kill_net = [](Fx& fx) {
        ipc::kill_peer(*fx.h->ip, fx.h->net_id);
        fx.notice = fx.h->wait_message(fx.h->ai_box, kTypeIpcNotify, kWait);
    };
    auto expect_peer_down_notice = [](const Fx& fx) {
        REQUIRE(fx.notice.has_value());
        REQUIRE(fx.notice->body.find("peer_down") != std::string::npos);
        REQUIRE(fx.notice->body.find("net") != std::string::npos);
    };

    auto fx = build_bound_net();
    run_kill_net(*fx);
    expect_peer_down_notice(*fx);
}


TEST_CASE("hub：角色表读写并发不崩且绑定结果可见", "[hub][mech]") {
    struct Fx {
        std::unique_ptr<HubHarness> h;
        std::atomic<uint64_t> reads{0};
        bool bound = false;
        PeerId dlg_peer = 0;
        PeerId ai_peer = 0;
        uint8_t dlg_role = 0;
        uint8_t ai_role = 0;
    };

    auto build_unbound_hub = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<HubHarness>();
        fx->h->dlg_id = ipc::connect(*fx->h->ip, fx->h->path, fx->h->dlg_box.pipe());
        fx->h->ai_id = ipc::connect(*fx->h->ip, fx->h->path, fx->h->ai_box.pipe());
        return fx;
    };
    auto run_bind_with_readers = [](Fx& fx) {
        std::atomic<bool> stop{false};
        std::vector<std::thread> readers;
        readers.reserve(4);
        for (int i = 0; i < 4; ++i) {
            readers.emplace_back([&fx, &stop] {
                while (!stop.load(std::memory_order_acquire)) {
                    (void)fx.h->relay->peer_of(relay::kRoleDlg);
                    (void)fx.h->relay->role_of(1);
                    (void)fx.h->relay->bound_roles();
                    fx.reads.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }
        fx.h->say_hello(fx.h->dlg_id, "dialog");
        fx.h->say_hello(fx.h->ai_id, "ai");
        fx.bound = wait_until([&] { return fx.h->relay->bound_roles() == 2; }, kWait);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        stop.store(true, std::memory_order_release);
        for (std::thread& t : readers) t.join();
        fx.dlg_peer = fx.h->relay->peer_of(relay::kRoleDlg);
        fx.ai_peer = fx.h->relay->peer_of(relay::kRoleAi);
        fx.dlg_role = fx.h->relay->role_of(fx.dlg_peer);
        fx.ai_role = fx.h->relay->role_of(fx.ai_peer);
    };
    auto expect_consistent = [](const Fx& fx) {
        REQUIRE(fx.bound);
        REQUIRE(fx.reads.load() > 0);
        REQUIRE(fx.dlg_peer != 0);
        REQUIRE(fx.ai_peer != 0);
        REQUIRE(fx.dlg_role == relay::kRoleDlg);
        REQUIRE(fx.ai_role == relay::kRoleAi);
    };

    auto fx = build_unbound_hub();
    run_bind_with_readers(*fx);
    expect_consistent(*fx);
}

TEST_CASE("hub：net 终端事件 notify 带 dst=dialog 转给对话进程", "[hub][mech]") {
    struct Fx {
        std::unique_ptr<HubHarness> h;
        std::optional<IpcMessageView> delivered;
    };

    auto build_dialog_net = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<HubHarness>();
        fx->h->dlg_id = ipc::connect(*fx->h->ip, fx->h->path, fx->h->dlg_box.pipe());
        fx->h->net_id = ipc::connect(*fx->h->ip, fx->h->path, fx->h->net_box.pipe());
        fx->h->say_hello(fx->h->dlg_id, "dialog");
        fx->h->say_hello(fx->h->net_id, "net");
        wait_until([&] { return fx->h->relay->bound_roles() == 2; }, kWait);
        return fx;
    };
    auto run_net_notify = [](Fx& fx) {
        IpcMessage message{};
        message.body = R"({"dst":"dialog","ev":201,"from":7})";
        ipc::notify(*fx.h->ip, fx.h->net_id, std::move(message));
        fx.delivered = fx.h->wait_message(fx.h->dlg_box, kTypeIpcNotify, kWait);
    };
    auto expect_dialog_delivery = [](const Fx& fx) {
        REQUIRE(fx.delivered.has_value());
        REQUIRE(fx.delivered->body.find("\"ev\":201") != std::string::npos);
        REQUIRE(fx.delivered->body.find("\"dst\":\"dialog\"") != std::string::npos);
    };

    auto fx = build_dialog_net();
    run_net_notify(*fx);
    expect_dialog_delivery(*fx);
}
