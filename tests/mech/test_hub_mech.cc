#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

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

constexpr auto kWait = std::chrono::milliseconds(3000);
constexpr const char* kRoleDialog = "dialog";
constexpr const char* kRoleBionic = "bionic";
constexpr const char* kRoleTxio = "txio";
constexpr const char* kRoleUnknown = "unknown";
constexpr const char* kBionicNotifyBody = R"({"ev":1050,"reason":1})";
constexpr const char* kDialogBionicNotifyBody = R"({"dst":"bionic","ev":1000,"state":2})";
constexpr const char* kTxioDeviceNotifyBody = R"({"ev":452,"dev":1,"code":34})";
constexpr size_t kExpectedNewRoleCount = 2;
constexpr size_t kExpectedBoundRoles = 1;
constexpr int kBionicSayEventId = 1050;
constexpr int kDlgStateEventId = 1000;
constexpr int kDeviceEventId = 452;
constexpr uint32_t kDlgSpeakingState = 2;
constexpr uint32_t kDeviceEventCode = 34;
constexpr int kMissingEventId = 0;
constexpr uint32_t kMissingState = 0;
constexpr uint32_t kMissingCode = 0;

std::string make_hub_socket_path() {
    std::string pattern = "/tmp/doll-hub-test-XXXXXX";
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back('\0');
    const int fd = ::mkstemp(buffer.data());
    if (fd < 0) return {};
    ::close(fd);
    ::unlink(buffer.data());
    return std::string(buffer.data());
}

struct HubHarness {
    LoopFixture f;
    TimerPtr    t;
    IpcPtr      ip;
    EventBox    dlg_box;
    EventBox    ai_box;
    EventBox    stio_box;
    EventBox    net_box;
    EventBox    bionic_box;
    EventBox    txio_box;
    std::unique_ptr<doll::hub::Relay> relay;
    std::string path;
    PeerId      dlg_id = 0;
    PeerId      ai_id = 0;
    PeerId      stio_id = 0;
    PeerId      net_id = 0;
    PeerId      bionic_id = 0;
    PeerId      txio_id = 0;
    PeerId      unknown_id = 0;
    bool        up = false;

    HubHarness() : t(tmr::create(*f.d)), ip(ipc::create(*f.d, *t)), dlg_box(*f.d), ai_box(*f.d), stio_box(*f.d), net_box(*f.d), bionic_box(*f.d), txio_box(*f.d) {
        path = make_hub_socket_path();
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

PeerId connect_role(HubHarness& h, EventBox& box, const char* role) {
    const PeerId id = ipc::connect(*h.ip, h.path, box.pipe());
    h.say_hello(id, role);
    return id;
}

bool wait_role_count(HubHarness& h, size_t count) {
    return wait_until([&] { return h.relay->bound_roles() == count; }, kWait);
}

void connect_dialog_and_bionic(HubHarness& h) {
    h.dlg_id = connect_role(h, h.dlg_box, kRoleDialog);
    h.bionic_id = connect_role(h, h.bionic_box, kRoleBionic);
    wait_role_count(h, kExpectedNewRoleCount);
}

}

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

TEST_CASE("hub：txio 与 bionic 角色均可 hello 绑定", "[hub][mech]") {
    struct Fx {
        std::unique_ptr<HubHarness> h;
        size_t roles = 0;
        PeerId bionic_peer = 0;
        PeerId txio_peer = 0;
        uint8_t bionic_role = 0;
        uint8_t txio_role = 0;
    };

    auto build_new_role_peers = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<HubHarness>();
        fx->h->bionic_id = connect_role(*fx->h, fx->h->bionic_box, kRoleBionic);
        fx->h->txio_id = connect_role(*fx->h, fx->h->txio_box, kRoleTxio);
        wait_role_count(*fx->h, kExpectedNewRoleCount);
        return fx;
    };
    auto run_read_roles = [](Fx& fx) {
        fx.roles = fx.h->relay->bound_roles();
        fx.bionic_peer = fx.h->relay->peer_of(relay::kRoleBionic);
        fx.txio_peer = fx.h->relay->peer_of(relay::kRoleTxio);
        fx.bionic_role = fx.h->relay->role_of(fx.bionic_peer);
        fx.txio_role = fx.h->relay->role_of(fx.txio_peer);
    };
    auto expect_roles_bound = [](const Fx& fx) {
        INFO("等待角色绑定上限 " << kWait.count() << "ms，实际角色数 " << fx.roles);
        REQUIRE(fx.roles == kExpectedNewRoleCount);
        REQUIRE(fx.bionic_peer != 0);
        REQUIRE(fx.txio_peer != 0);
        REQUIRE(fx.bionic_role == relay::kRoleBionic);
        REQUIRE(fx.txio_role == relay::kRoleTxio);
    };

    auto fx = build_new_role_peers();
    run_read_roles(*fx);
    expect_roles_bound(*fx);
}

TEST_CASE("hub：未知角色 hello 不进入角色表", "[hub][mech]") {
    struct Fx {
        std::unique_ptr<HubHarness> h;
        size_t roles = 0;
        uint8_t unknown_role = 0xff;
    };

    auto build_unknown_and_known = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<HubHarness>();
        fx->h->unknown_id = connect_role(*fx->h, fx->h->stio_box, kRoleUnknown);
        fx->h->dlg_id = connect_role(*fx->h, fx->h->dlg_box, kRoleDialog);
        wait_role_count(*fx->h, kExpectedBoundRoles);
        return fx;
    };
    auto run_read_unknown_role = [](Fx& fx) {
        fx.roles = fx.h->relay->bound_roles();
        fx.unknown_role = fx.h->relay->role_of(fx.h->unknown_id);
    };
    auto expect_only_known_bound = [](const Fx& fx) {
        INFO("等待合法角色绑定上限 " << kWait.count() << "ms，实际角色数 " << fx.roles);
        REQUIRE(fx.roles == kExpectedBoundRoles);
        REQUIRE(fx.unknown_role == 0);
    };

    auto fx = build_unknown_and_known();
    run_read_unknown_role(*fx);
    expect_only_known_bound(*fx);
}

TEST_CASE("hub：bionic 无 dst 的 notify 转给 dialog", "[hub][mech]") {
    struct Fx {
        std::unique_ptr<HubHarness> h;
        std::optional<IpcMessageView> delivered;
        int event_id = 0;
    };

    auto build_dialog_bionic = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<HubHarness>();
        connect_dialog_and_bionic(*fx->h);
        return fx;
    };
    auto run_bionic_notify = [](Fx& fx) {
        IpcMessage message{};
        message.body = kBionicNotifyBody;
        ipc::notify(*fx.h->ip, fx.h->bionic_id, std::move(message));
        fx.delivered = fx.h->wait_message(fx.h->dlg_box, kTypeIpcNotify, kWait);
        if (fx.delivered) {
            const auto parsed = nlohmann::json::parse(fx.delivered->body, nullptr, false);
            if (!parsed.is_discarded()) fx.event_id = parsed.value("ev", kMissingEventId);
        }
    };
    auto expect_dialog_delivery = [](const Fx& fx) {
        INFO("等待转给 dialog 上限 " << kWait.count() << "ms，实际 body="
                                    << (fx.delivered ? fx.delivered->body : "<none>"));
        REQUIRE(fx.delivered.has_value());
        REQUIRE(fx.event_id == kBionicSayEventId);
    };

    auto fx = build_dialog_bionic();
    run_bionic_notify(*fx);
    expect_dialog_delivery(*fx);
}

TEST_CASE("hub：dialog notify 指定 dst=bionic 时转发到 bionic", "[hub][mech]") {
    struct Fx {
        std::unique_ptr<HubHarness> h;
        std::optional<IpcMessageView> delivered;
        int event_id = 0;
        uint32_t state = 0;
    };

    auto build_dialog_bionic = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<HubHarness>();
        connect_dialog_and_bionic(*fx->h);
        return fx;
    };
    auto run_dialog_notify = [](Fx& fx) {
        IpcMessage message{};
        message.body = kDialogBionicNotifyBody;
        ipc::notify(*fx.h->ip, fx.h->dlg_id, std::move(message));
        fx.delivered = fx.h->wait_message(fx.h->bionic_box, kTypeIpcNotify, kWait);
        if (fx.delivered) {
            const auto parsed = nlohmann::json::parse(fx.delivered->body, nullptr, false);
            if (!parsed.is_discarded()) {
                fx.event_id = parsed.value("ev", kMissingEventId);
                fx.state = parsed.value("state", kMissingState);
            }
        }
    };
    auto expect_bionic_delivery = [](const Fx& fx) {
        INFO("等待转给 bionic 上限 " << kWait.count() << "ms，实际 body="
                                    << (fx.delivered ? fx.delivered->body : "<none>"));
        REQUIRE(fx.delivered.has_value());
        REQUIRE(fx.event_id == kDlgStateEventId);
        REQUIRE(fx.state == kDlgSpeakingState);
    };

    auto fx = build_dialog_bionic();
    run_dialog_notify(*fx);
    expect_bionic_delivery(*fx);
}

TEST_CASE("hub：txio 无 dst 的 notify 转给 bionic", "[hub][mech]") {
    struct Fx {
        std::unique_ptr<HubHarness> h;
        std::optional<IpcMessageView> delivered;
        int event_id = 0;
        uint32_t code = 0;
    };

    auto build_txio_bionic = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<HubHarness>();
        fx->h->bionic_id = connect_role(*fx->h, fx->h->bionic_box, kRoleBionic);
        fx->h->txio_id = connect_role(*fx->h, fx->h->txio_box, kRoleTxio);
        wait_role_count(*fx->h, kExpectedNewRoleCount);
        return fx;
    };
    auto run_txio_notify = [](Fx& fx) {
        IpcMessage message{};
        message.body = kTxioDeviceNotifyBody;
        ipc::notify(*fx.h->ip, fx.h->txio_id, std::move(message));
        fx.delivered = fx.h->wait_message(fx.h->bionic_box, kTypeIpcNotify, kWait);
        if (fx.delivered) {
            const auto parsed = nlohmann::json::parse(fx.delivered->body, nullptr, false);
            if (!parsed.is_discarded()) {
                fx.event_id = parsed.value("ev", kMissingEventId);
                fx.code = parsed.value("code", kMissingCode);
            }
        }
    };
    auto expect_bionic_delivery = [](const Fx& fx) {
        INFO("等待 txio 转给 bionic 上限 " << kWait.count() << "ms，实际 body="
                                       << (fx.delivered ? fx.delivered->body : "<none>"));
        REQUIRE(fx.delivered.has_value());
        REQUIRE(fx.event_id == kDeviceEventId);
        REQUIRE(fx.code == kDeviceEventCode);
    };

    auto fx = build_txio_bionic();
    run_txio_notify(*fx);
    expect_bionic_delivery(*fx);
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
