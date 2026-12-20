#include <catch2/catch_test_macros.hpp>

#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "common/fixture.h"
#include "ipc_internal.h"

using namespace doll::test;

namespace {

std::atomic<int> g_sock{0};

struct IpcHarness {
    LoopFixture f;
    TimerPtr t;
    IpcPtr ip;
    EventBox box;
    std::string path;
    PeerId peer = 0;
    bool peers_up = false;

    IpcHarness() : t(tmr::create(*f.d)), ip(ipc::create(*f.d, *t)), box(*f.d) {
        path = "/tmp/doll-ipc-" + std::to_string(::getpid()) + "-" +
               std::to_string(g_sock.fetch_add(1)) + ".sock";
        ipc::listen(*ip, path, box.pipe());
        peer = ipc::connect(*ip, path, box.pipe());
        peers_up = wait_until([&] { return ipc::peer_ids(*ip).size() == 2; }, ms(2000));
    }
    ~IpcHarness() {
        ipc::stop(*ip);
        ::unlink(path.c_str());
    }

    std::optional<Event> find(EventType t, size_t skip = 0) const {
        size_t matched = 0;
        for (auto& e : box.all())
            if (e.type == t && matched++ == skip) return e;
        return std::nullopt;
    }
};

constexpr size_t   kLargeBlockBytes = 600 * 1024; // 超过 kRingBytes(1MiB) 一半，不释放第二块放不下
constexpr uint64_t kFastBackoffStep0Ns = 30'000'000ull;
constexpr uint64_t kFastBackoffStep1Ns = 60'000'000ull;

std::vector<std::byte> bytes_of(const std::string& s) {
    std::vector<std::byte> v(s.size());
    for (size_t i = 0; i < s.size(); ++i) v[i] = std::byte{uint8_t(s[i])};
    return v;
}

}

TEST_CASE("02：listen/connect 环回建连，双端各首挂读单", "[02]") {
    struct Fx {
        std::unique_ptr<IpcHarness> h;
        std::vector<PeerId> ids;
    };

    auto build_loopback_pair = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<IpcHarness>();
        return fx;
    };

    auto run_collect_live_peers = [](Fx& fx) {
        fx.ids = ipc::peer_ids(*fx.h->ip);
    };

    auto expect_two_distinct_live_peers = [](const Fx& fx) {
        REQUIRE(fx.h->peer != 0);
        REQUIRE(fx.h->peers_up);
        REQUIRE(fx.ids.size() == 2);
        REQUIRE(fx.ids[0] != fx.ids[1]);
    };

    auto fx = build_loopback_pair();
    run_collect_live_peers(*fx);
    expect_two_distinct_live_peers(*fx);
}

TEST_CASE("02：notify 单向送达 events 管道（request_id = 0）", "[02]") {
    struct Fx {
        std::unique_ptr<IpcHarness> h;
        IpcMessage msg{};
        bool delivered = false;
        std::optional<Event> ev;
        PeerId from = 0;
        IpcMessageView view{};
        size_t pending_after = 1;
    };

    auto build_notify_envelope = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<IpcHarness>();
        fx->msg.body = "hello-notify";
        return fx;
    };

    auto run_send_notify_and_capture_delivery = [](Fx& fx) {
        ipc::notify(*fx.h->ip, fx.h->peer, fx.msg);
        fx.delivered = fx.h->box.wait_type(kTypeIpcNotify, ms(2000));
        fx.ev = fx.h->find(kTypeIpcNotify);
        if (fx.ev) {
            fx.from = fx.ev->source;
            fx.view = std::any_cast<IpcMessageView>(fx.ev->payload);
        }
        fx.pending_after = ipc::pending_count(*fx.h->ip);
    };

    auto expect_notify_delivered_without_registration = [](const Fx& fx) {
        REQUIRE(fx.h->peers_up);
        REQUIRE(fx.delivered);
        REQUIRE(fx.ev.has_value());
        REQUIRE(fx.from != 0);
        REQUIRE(fx.view.head.type == uint16_t(EventType(kTypeIpcNotify)));
        REQUIRE(fx.view.head.request_id == 0u);
        REQUIRE(fx.view.body == "hello-notify");
        REQUIRE(fx.pending_after == 0u);
    };

    auto fx = build_notify_envelope();
    run_send_notify_and_capture_delivery(*fx);
    expect_notify_delivered_without_registration(*fx);
}

TEST_CASE("02：request→respond 往返，request_id 对账 + error_code/body 透传", "[02]") {
    struct Fx {
        std::unique_ptr<IpcHarness> h;
        IpcMessage req{};
        IpcMessage resp{};
        RequestId id = 0;
        size_t pending_after_request = 0;
        bool request_seen = false;
        std::optional<Event> in;
        IpcMessageView in_view{};
        bool response_seen = false;
        std::optional<Event> out;
        IpcMessageView out_view{};
        size_t pending_after_response = 1;
    };

    auto build_request_response_pair = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<IpcHarness>();
        fx->req.body = R"({"op":"ping"})";
        fx->resp.body = R"({"ok":1})";
        return fx;
    };

    auto run_request_then_respond_roundtrip = [](Fx& fx) {
        fx.id = ipc::request(*fx.h->ip, fx.h->peer, fx.req, fx.h->box.pipe(),
                             2'000'000'000ull);
        fx.pending_after_request = ipc::pending_count(*fx.h->ip);

        fx.request_seen = fx.h->box.wait_type(kTypeIpcRequest, ms(2000));
        fx.in = fx.h->find(kTypeIpcRequest);
        if (fx.in) {
            fx.in_view = std::any_cast<IpcMessageView>(fx.in->payload);
            ipc::respond(*fx.h->ip, fx.in->source, fx.id, fx.resp,
                         int32_t(IpcError::kOk));
        }

        fx.response_seen = fx.h->box.wait_type(kTypeIpcResponse, ms(2000));
        fx.out = fx.h->find(kTypeIpcResponse);
        if (fx.out) fx.out_view = std::any_cast<IpcMessageView>(fx.out->payload);
        fx.pending_after_response = ipc::pending_count(*fx.h->ip);
    };

    auto expect_roundtrip_reconciles_by_request_id = [](const Fx& fx) {
        REQUIRE(fx.h->peers_up);
        REQUIRE(fx.id != 0);
        REQUIRE(fx.pending_after_request == 1u);
        REQUIRE(fx.request_seen);
        REQUIRE(fx.in.has_value());
        REQUIRE(fx.in_view.head.request_id == fx.id);
        REQUIRE(fx.in_view.head.type == uint16_t(EventType(kTypeIpcRequest)));
        REQUIRE(fx.in_view.body == R"({"op":"ping"})");
        REQUIRE(fx.response_seen);
        REQUIRE(fx.out.has_value());
        REQUIRE(fx.out_view.head.request_id == fx.id);
        REQUIRE(fx.out_view.head.error_code == 0);
        REQUIRE(fx.out_view.body == R"({"ok":1})");
        REQUIRE(fx.pending_after_response == 0u);
    };

    auto fx = build_request_response_pair();
    run_request_then_respond_roundtrip(*fx);
    expect_roundtrip_reconciles_by_request_id(*fx);
}

TEST_CASE("02：请求超时合成 kTimeout 响应（与响应同形）；迟到响应 settle 拒收计数", "[02]") {
    struct Fx {
        std::unique_ptr<IpcHarness> h;
        IpcMessage req{};
        RequestId id = 0;
        bool response_seen = false;
        std::optional<Event> ev;
        IpcMessageView view{};
        PeerId ev_source = 1;
        size_t pending_after_timeout = 1;
        size_t late_before = 0;
        bool late_counted = false;
        size_t late_after = 0;
    };

    auto build_unanswered_request = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<IpcHarness>();
        fx->req.body = "never-answered";
        return fx;
    };

    auto run_timeout_then_send_late_response = [](Fx& fx) {
        fx.id = ipc::request(*fx.h->ip, fx.h->peer, fx.req, fx.h->box.pipe(), 50'000'000);
        fx.response_seen = fx.h->box.wait_type(kTypeIpcResponse, ms(2000));
        fx.ev = fx.h->find(kTypeIpcResponse);
        if (fx.ev) {
            fx.view = std::any_cast<IpcMessageView>(fx.ev->payload);
            fx.ev_source = fx.ev->source;
        }
        fx.pending_after_timeout = ipc::pending_count(*fx.h->ip);

        fx.late_before = ipc::late_response_count(*fx.h->ip);
        IpcMessage late;
        late.body = "too-late";
        ipc::respond(*fx.h->ip, fx.h->peer, fx.id, late, int32_t(IpcError::kOk));
        fx.late_counted = wait_until(
            [&] { return ipc::late_response_count(*fx.h->ip) > fx.late_before; }, ms(2000));
        fx.late_after = ipc::late_response_count(*fx.h->ip);
    };

    auto expect_timeout_response_and_late_rejection = [](const Fx& fx) {
        REQUIRE(fx.h->peers_up);
        REQUIRE(fx.response_seen);
        REQUIRE(fx.ev.has_value());
        REQUIRE(fx.view.head.request_id == fx.id);
        REQUIRE(fx.view.head.error_code == int32_t(IpcError::kTimeout));
        REQUIRE(fx.ev_source == 0);
        REQUIRE(fx.pending_after_timeout == 0u);
        REQUIRE(fx.late_counted);
        REQUIRE(fx.late_after == fx.late_before + 1);
    };

    auto fx = build_unanswered_request();
    run_timeout_then_send_late_response(*fx);
    expect_timeout_response_and_late_rejection(*fx);
}

TEST_CASE("02：断连 → 未决请求 kBroken 回填 + kTypeIpcBroken 上报", "[02]") {
    struct Fx {
        std::unique_ptr<IpcHarness> h;
        IpcMessage req{};
        RequestId id = 0;
        bool request_seen = false;
        size_t pending_after_request = 0;
        bool broken_seen = false;
        std::optional<Event> br;
        PeerId broken_peer = 0;
        bool response_seen = false;
        std::optional<Event> ev;
        IpcMessageView view{};
        size_t pending_after_kill = 1;
    };

    auto build_outstanding_request = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<IpcHarness>();
        fx->req.body = "waiting-for-forever";
        return fx;
    };

    auto run_kill_peer_with_outstanding_request = [](Fx& fx) {
        fx.id = ipc::request(*fx.h->ip, fx.h->peer, fx.req, fx.h->box.pipe(),
                             10'000'000'000ull);
        fx.request_seen = fx.h->box.wait_type(kTypeIpcRequest, ms(2000));
        fx.pending_after_request = ipc::pending_count(*fx.h->ip);

        ipc::kill_peer(*fx.h->ip, fx.h->peer);

        fx.broken_seen = fx.h->box.wait_type(kTypeIpcBroken, ms(2000));
        fx.br = fx.h->find(kTypeIpcBroken);
        if (fx.br) fx.broken_peer = std::any_cast<IpcBrokenPayload>(fx.br->payload).peer;

        fx.response_seen = fx.h->box.wait_type(kTypeIpcResponse, ms(2000));
        fx.ev = fx.h->find(kTypeIpcResponse);
        if (fx.ev) fx.view = std::any_cast<IpcMessageView>(fx.ev->payload);
        fx.pending_after_kill = ipc::pending_count(*fx.h->ip);
    };

    auto expect_broken_report_and_pending_backfilled = [](const Fx& fx) {
        REQUIRE(fx.h->peers_up);
        REQUIRE(fx.request_seen);
        REQUIRE(fx.pending_after_request == 1u);
        REQUIRE(fx.broken_seen);
        REQUIRE(fx.br.has_value());
        REQUIRE(fx.br->def == &kTypeIpcBroken);
        REQUIRE(fx.broken_peer != 0);
        REQUIRE(fx.response_seen);
        REQUIRE(fx.ev.has_value());
        REQUIRE(fx.view.head.request_id == fx.id);
        REQUIRE(fx.view.head.error_code == int32_t(IpcError::kBroken));
        REQUIRE(fx.pending_after_kill == 0u);
    };

    auto fx = build_outstanding_request();
    run_kill_peer_with_outstanding_request(*fx);
    expect_broken_report_and_pending_backfilled(*fx);
}

TEST_CASE("02：坏 magic 断连（帧头校验失败，不投递）", "[02]") {
    struct Fx {
        std::unique_ptr<IpcHarness> h;
        std::array<char, sizeof(IpcHeader)> raw{};
        int fd = -1;
        ssize_t wrote = -1;
        bool broken_seen = false;
        size_t request_events = 1;
    };

    auto build_bad_magic_frame = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<IpcHarness>();
        IpcHeader h{};
        h.magic = 0xdeadbeef;
        h.version = kIpcVersion;
        h.type = uint16_t(EventType(kTypeIpcRequest));
        std::memcpy(fx->raw.data(), &h, sizeof h);
        return fx;
    };

    auto run_inject_bad_magic_and_wait_break = [](Fx& fx) {
        fx.fd = ipc::peer_fd(*fx.h->ip, fx.h->peer);
        if (fx.fd >= 0)
            fx.wrote = ::write(fx.fd, fx.raw.data(), fx.raw.size());
        fx.broken_seen = fx.h->box.wait_type(kTypeIpcBroken, ms(2000));
        fx.request_events = fx.h->box.count(kTypeIpcRequest);
    };

    auto expect_break_without_business_delivery = [](const Fx& fx) {
        REQUIRE(fx.h->peers_up);
        REQUIRE(fx.fd >= 0);
        REQUIRE(fx.wrote == ssize_t(fx.raw.size()));
        REQUIRE(fx.broken_seen);
        REQUIRE(fx.request_events == 0u);
    };

    auto fx = build_bad_magic_frame();
    run_inject_bad_magic_and_wait_break(*fx);
    expect_break_without_business_delivery(*fx);
}

TEST_CASE("02：超 kMaxPayload 请求回填 kTooLarge，不发不等超时", "[02]") {
    struct Fx {
        std::unique_ptr<IpcHarness> h;
        IpcMessage req{};
        RequestId id = 0;
        bool response_seen = false;
        std::optional<Event> ev;
        IpcMessageView view{};
        size_t pending_after = 1;
        size_t request_events = 1;
    };

    auto build_oversize_request = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<IpcHarness>();
        fx->req.body = std::string(kMaxPayload + 1, 'x');
        return fx;
    };

    auto run_send_oversize_and_capture_rejection = [](Fx& fx) {
        fx.id = ipc::request(*fx.h->ip, fx.h->peer, fx.req, fx.h->box.pipe(),
                             5'000'000'000ull);
        fx.response_seen = fx.h->box.wait_type(kTypeIpcResponse, ms(2000));
        fx.ev = fx.h->find(kTypeIpcResponse);
        if (fx.ev) fx.view = std::any_cast<IpcMessageView>(fx.ev->payload);
        fx.pending_after = ipc::pending_count(*fx.h->ip);
        fx.request_events = fx.h->box.count(kTypeIpcRequest);
    };

    auto expect_too_large_filled_immediately = [](const Fx& fx) {
        REQUIRE(fx.h->peers_up);
        REQUIRE(fx.id != 0);
        REQUIRE(fx.response_seen);
        REQUIRE(fx.ev.has_value());
        REQUIRE(fx.view.head.request_id == fx.id);
        REQUIRE(fx.view.head.error_code == int32_t(IpcError::kTooLarge));
        REQUIRE(fx.pending_after == 0u);
        REQUIRE(fx.request_events == 0u);
    };

    auto fx = build_oversize_request();
    run_send_oversize_and_capture_rejection(*fx);
    expect_too_large_filled_immediately(*fx);
}

TEST_CASE("02：stop 摘请求表 kBroken 回填，之后门面一律拒绝", "[02]") {
    struct Fx {
        std::unique_ptr<IpcHarness> h;
        IpcMessage req{};
        IpcMessage probe{};
        RequestId id = 0;
        bool request_seen = false;
        bool response_seen = false;
        std::optional<Event> ev;
        IpcMessageView view{};
        size_t pending_after_stop = 1;
        bool peers_empty = false;
        RequestId rejected_request = 1;
        PeerId rejected_connect = 1;
        bool rejected_write = true;
    };

    auto build_request_then_stop_scenario = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<IpcHarness>();
        fx->req.body = "outstanding";
        fx->probe.body = "x";
        return fx;
    };

    auto run_stop_then_probe_every_facade = [](Fx& fx) {
        fx.id = ipc::request(*fx.h->ip, fx.h->peer, fx.req, fx.h->box.pipe(),
                             30'000'000'000ull);
        fx.request_seen = fx.h->box.wait_type(kTypeIpcRequest, ms(2000));

        ipc::stop(*fx.h->ip);

        fx.response_seen = fx.h->box.wait_type(kTypeIpcResponse, ms(2000));
        fx.ev = fx.h->find(kTypeIpcResponse);
        if (fx.ev) fx.view = std::any_cast<IpcMessageView>(fx.ev->payload);
        fx.pending_after_stop = ipc::pending_count(*fx.h->ip);
        fx.peers_empty = ipc::peer_ids(*fx.h->ip).empty();

        fx.rejected_request = ipc::request(*fx.h->ip, fx.h->peer, fx.probe,
                                           fx.h->box.pipe(), 1'000'000);
        fx.rejected_connect = ipc::connect(*fx.h->ip, fx.h->path, fx.h->box.pipe());
        fx.rejected_write = ipc::write_data(*fx.h->ip, fx.h->peer, bytes_of("x"));
        ipc::notify(*fx.h->ip, fx.h->peer, fx.probe);
        ipc::respond(*fx.h->ip, fx.h->peer, fx.id, fx.probe, 0);
    };

    auto expect_stop_backfills_and_rejects_new_calls = [](const Fx& fx) {
        REQUIRE(fx.h->peers_up);
        REQUIRE(fx.request_seen);
        REQUIRE(fx.response_seen);
        REQUIRE(fx.ev.has_value());
        REQUIRE(fx.view.head.request_id == fx.id);
        REQUIRE(fx.view.head.error_code == int32_t(IpcError::kBroken));
        REQUIRE(fx.pending_after_stop == 0u);
        REQUIRE(fx.peers_empty);
        REQUIRE(fx.rejected_request == 0);
        REQUIRE(fx.rejected_connect == 0);
        REQUIRE_FALSE(fx.rejected_write);
    };

    auto fx = build_request_then_stop_scenario();
    run_stop_then_probe_every_facade(*fx);
    expect_stop_backfills_and_rejects_new_calls(*fx);
}

TEST_CASE("02：write_data 零拷贝送达 kTypeIpcDataReady，release 归还槽位", "[02]") {
    struct Fx {
        std::unique_ptr<IpcHarness> h;
        std::string payload;
        bool wrote_first = false;
        bool ready_seen = false;
        std::optional<Event> ev;
        DataBlockView v{};
        int cmp = -1;
        bool wrote_second = false;
        bool two_ready = false;
        std::optional<Event> ev2;
        DataBlockView v2{};
    };

    auto build_audio_block_scenario = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<IpcHarness>();
        fx->payload = "PCM-BLOCK-0001";
        return fx;
    };

    auto run_write_release_then_reuse_slot = [](Fx& fx) {
        fx.wrote_first = ipc::write_data(*fx.h->ip, fx.h->peer, bytes_of(fx.payload));
        fx.ready_seen = fx.h->box.wait_type(kTypeIpcDataReady, ms(2000));
        fx.ev = fx.h->find(kTypeIpcDataReady);
        if (fx.ev) {
            fx.v = std::any_cast<DataBlockView>(fx.ev->payload);
            fx.cmp = fx.v.data ? std::memcmp(fx.v.data, fx.payload.data(), fx.v.len) : -1;
        }
        ipc::release(*fx.h->ip, fx.v);

        fx.wrote_second = ipc::write_data(*fx.h->ip, fx.h->peer, bytes_of(fx.payload));
        fx.two_ready = fx.h->box.wait_count(2, ms(2000));
        fx.ev2 = fx.h->find(kTypeIpcDataReady, 1);
        if (fx.ev2) fx.v2 = std::any_cast<DataBlockView>(fx.ev2->payload);
        ipc::release(*fx.h->ip, fx.v2);
    };

    auto expect_block_delivered_and_slot_reused = [](const Fx& fx) {
        REQUIRE(fx.h->peers_up);
        REQUIRE(fx.wrote_first);
        REQUIRE(fx.ready_seen);
        REQUIRE(fx.ev.has_value());
        REQUIRE(fx.ev->def == &kTypeIpcDataReady);
        REQUIRE(fx.ev->source == PeerId(fx.h->peer));
        REQUIRE(fx.v.len == fx.payload.size());
        REQUIRE(fx.cmp == 0);
        REQUIRE(fx.v.from == fx.h->peer);
        REQUIRE(fx.v.ring != 0);
        REQUIRE(fx.v.seq == 0u);
        REQUIRE(fx.wrote_second);
        REQUIRE(fx.two_ready);
        REQUIRE(fx.ev2.has_value());
        REQUIRE(fx.v2.seq == 1u);
    };

    auto fx = build_audio_block_scenario();
    run_write_release_then_reuse_slot(*fx);
    expect_block_delivered_and_slot_reused(*fx);
}

TEST_CASE("02：seq 跳号 → kTypeIpcDataLost（崩溃重建对账）", "[02]") {
    struct Fx {
        std::unique_ptr<IpcHarness> h;
        bool wrote_first = false;
        bool first_ready = false;
        DataBlockView v1{};
        bool wrote_second = false;
        bool lost_seen = false;
        std::optional<Event> lost;
        IpcLostPayload lp{};
        bool second_ready = false;
        std::optional<Event> rd;
        DataBlockView v2{};
    };

    auto build_seq_gap_pair = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<IpcHarness>();
        return fx;
    };

    auto run_skip_seq_then_capture_gap = [](Fx& fx) {
        fx.wrote_first = ipc::write_data(*fx.h->ip, fx.h->peer, bytes_of("block-0"));
        fx.first_ready = fx.h->box.wait_type(kTypeIpcDataReady, ms(2000));
        auto e1 = fx.h->find(kTypeIpcDataReady);
        if (e1) fx.v1 = std::any_cast<DataBlockView>(e1->payload);
        ipc::release(*fx.h->ip, fx.v1);

        ipc::skip_ring_seq(*fx.h->ip, fx.h->peer, 2);

        fx.wrote_second = ipc::write_data(*fx.h->ip, fx.h->peer, bytes_of("block-3"));
        fx.lost_seen = fx.h->box.wait_type(kTypeIpcDataLost, ms(2000));
        fx.lost = fx.h->find(kTypeIpcDataLost);
        if (fx.lost) fx.lp = std::any_cast<IpcLostPayload>(fx.lost->payload);

        fx.second_ready = wait_until(
            [&] { return fx.h->box.count(kTypeIpcDataReady) >= 2; }, ms(2000));
        fx.rd = fx.h->find(kTypeIpcDataReady, 1);
        if (fx.rd) fx.v2 = std::any_cast<DataBlockView>(fx.rd->payload);
        ipc::release(*fx.h->ip, fx.v2);
    };

    auto expect_gap_range_reported_and_flow_continues = [](const Fx& fx) {
        REQUIRE(fx.h->peers_up);
        REQUIRE(fx.wrote_first);
        REQUIRE(fx.first_ready);
        REQUIRE(fx.wrote_second);
        REQUIRE(fx.lost_seen);
        REQUIRE(fx.lost.has_value());
        REQUIRE(fx.lost->def == &kTypeIpcDataLost);
        REQUIRE(fx.lost->pipe == fx.h->box.pipe());
        REQUIRE(fx.lp.ring != 0);
        REQUIRE(fx.lp.from == 1u);
        REQUIRE(fx.lp.to == 3u);
        REQUIRE(fx.second_ready);
        REQUIRE(fx.rd.has_value());
        REQUIRE(fx.v2.seq == 3u);
    };

    auto fx = build_seq_gap_pair();
    run_skip_seq_then_capture_gap(*fx);
    expect_gap_range_reported_and_flow_continues(*fx);
}

TEST_CASE("02：大帧短写——按 offset 续写，整帧送达", "[02]") {
    struct Fx {
        std::unique_ptr<IpcHarness> h;
        IpcMessage req{};
        IpcMessage resp{};
        size_t payload_bytes = 512 * 1024;
        bool sndbuf_set = false;
        RequestId id = 0;
        bool request_seen = false;
        std::optional<Event> in;
        IpcMessageView in_view{};
        bool response_seen = false;
        std::optional<Event> out;
        IpcMessageView out_view{};
        uint64_t pending_after = size_t(-1);
    };

    auto build_loopback_with_tiny_sndbuf = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<IpcHarness>();
        fx->req.body.resize(fx->payload_bytes);
        for (size_t i = 0; i < fx->req.body.size(); ++i)
            fx->req.body[i] = char('a' + (i % 26));
        fx->resp.body = R"({"ok":1})";
        int sndbuf = 16 * 1024;
        fx->sndbuf_set = ::setsockopt(ipc::peer_fd(*fx->h->ip, fx->h->peer), SOL_SOCKET,
                                      SO_SNDBUF, &sndbuf, sizeof(sndbuf)) == 0;
        return fx;
    };
    auto run_big_request_roundtrip = [](Fx& fx) {
        if (!fx.sndbuf_set) return;
        fx.id = ipc::request(*fx.h->ip, fx.h->peer, fx.req, fx.h->box.pipe(), 2'000'000'000ull);
        fx.request_seen = fx.h->box.wait_type(kTypeIpcRequest, ms(5000));
        fx.in = fx.h->find(kTypeIpcRequest);
        if (fx.in) {
            fx.in_view = std::any_cast<IpcMessageView>(fx.in->payload);
            ipc::respond(*fx.h->ip, fx.in->source, fx.id, fx.resp, int32_t(IpcError::kOk));
        }
        fx.response_seen = fx.h->box.wait_type(kTypeIpcResponse, ms(5000));
        fx.out = fx.h->find(kTypeIpcResponse);
        if (fx.out) fx.out_view = std::any_cast<IpcMessageView>(fx.out->payload);
        fx.pending_after = ipc::pending_count(*fx.h->ip);
    };
    auto expect_whole_frame_delivered_and_reconciled = [](const Fx& fx) {
        REQUIRE(fx.sndbuf_set);
        REQUIRE(fx.id != 0);
        REQUIRE(fx.request_seen);
        REQUIRE(fx.in.has_value());
        REQUIRE(fx.in_view.body.size() == fx.payload_bytes);
        REQUIRE(fx.in_view.body == fx.req.body);
        REQUIRE(fx.response_seen);
        REQUIRE(fx.out.has_value());
        REQUIRE(fx.out_view.head.request_id == fx.id);
        REQUIRE(fx.pending_after == 0u);
    };

    auto fx = build_loopback_with_tiny_sndbuf();
    run_big_request_roundtrip(*fx);
    expect_whole_frame_delivered_and_reconciled(*fx);
}

TEST_CASE("02：block 切面 exit 自动 release 块槽位", "[02]") {
    struct Fx {
        std::unique_ptr<IpcHarness> h;
        std::vector<std::byte> payload;
        bool wrote_first = false;
        bool ready_first = false;
        bool body_ran = false;
        size_t body_len = 0;
        bool wrote_second = false;
        bool ready_second = false;
        DataBlockView first{};
        DataBlockView second{};
    };

    auto build_large_block_pair = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<IpcHarness>();
        fx->payload.assign(kLargeBlockBytes, std::byte{0x5a});
        return fx;
    };
    auto run_scoped_block_then_reuse_ring = [](Fx& fx) {
        fx.wrote_first = ipc::write_data(*fx.h->ip, fx.h->peer, fx.payload);
        fx.ready_first = fx.h->box.wait_type(kTypeIpcDataReady, ms(3000));
        if (fx.ready_first) {
            fx.first = std::any_cast<DataBlockView>(fx.h->find(kTypeIpcDataReady)->payload);
            Aspect aspect = ipc::block(*fx.h->ip, fx.first);
            with(std::move(aspect), [&fx](const DataBlockView& view) {
                fx.body_ran = true;
                fx.body_len = view.len;
            });
        }
        fx.wrote_second = ipc::write_data(*fx.h->ip, fx.h->peer, fx.payload);
        fx.ready_second = wait_until(
            [&] { return fx.h->box.count(kTypeIpcDataReady) >= 2; }, ms(3000));
        if (fx.ready_second) {
            auto ev = fx.h->find(kTypeIpcDataReady, 1);
            if (ev) fx.second = std::any_cast<DataBlockView>(ev->payload);
            ipc::release(*fx.h->ip, fx.second);
        }
    };
    auto expect_block_consumed_and_slot_freed = [](const Fx& fx) {
        REQUIRE(fx.wrote_first);
        REQUIRE(fx.ready_first);
        REQUIRE(fx.body_ran);
        REQUIRE(fx.body_len == fx.payload.size());
        REQUIRE(fx.wrote_second);
        REQUIRE(fx.ready_second);
    };

    auto fx = build_large_block_pair();
    run_scoped_block_then_reuse_ring(*fx);
    expect_block_consumed_and_slot_freed(*fx);
}

TEST_CASE("02：控制面消息 seq 逐对端递增", "[02]") {
    struct Fx {
        std::unique_ptr<IpcHarness> h;
        IpcMessage first{};
        IpcMessage second{};
        bool two_seen = false;
        uint64_t seq1 = 0;
        uint64_t seq2 = 0;
    };

    auto build_loopback_pair = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<IpcHarness>();
        fx->first.body = "one";
        fx->second.body = "two";
        return fx;
    };
    auto run_two_notifies = [](Fx& fx) {
        ipc::notify(*fx.h->ip, fx.h->peer, fx.first);
        ipc::notify(*fx.h->ip, fx.h->peer, fx.second);
        fx.two_seen = fx.h->box.wait_count(2, ms(3000));
        auto e1 = fx.h->find(kTypeIpcNotify);
        auto e2 = fx.h->find(kTypeIpcNotify, 1);
        if (e1) fx.seq1 = std::any_cast<IpcMessageView>(e1->payload).head.seq;
        if (e2) fx.seq2 = std::any_cast<IpcMessageView>(e2->payload).head.seq;
    };
    auto expect_seq_increments_one_by_one = [](const Fx& fx) {
        REQUIRE(fx.two_seen);
        REQUIRE(fx.seq1 == 1u);
        REQUIRE(fx.seq2 == 2u);
    };

    auto fx = build_loopback_pair();
    run_two_notifies(*fx);
    expect_seq_increments_one_by_one(*fx);
}

TEST_CASE("02：断线后按退避自动重连，PeerId 复用并可继续通信", "[02]") {
    struct Fx {
        std::unique_ptr<IpcHarness> h;
        std::vector<Backoff> rows{{0, kFastBackoffStep0Ns}, {1, kFastBackoffStep1Ns}};
        PeerId original = 0;
        bool broken_seen = false;
        bool reconnected = false;
        bool peer_id_stable = false;
        IpcMessage probe{};
        bool notify_seen = false;
    };

    auto build_loopback_with_fast_backoff = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<IpcHarness>();
        fx->original = fx->h->peer;
        fx->probe.body = "after-reconnect";
        ipc::set_backoff_rows(*fx->h->ip, fx->rows);
        return fx;
    };
    auto run_kill_then_wait_reconnect = [](Fx& fx) {
        ipc::kill_peer(*fx.h->ip, fx.original);
        fx.broken_seen = fx.h->box.wait_type(kTypeIpcBroken, ms(2000));
        fx.reconnected = wait_until(
            [&] {
                const auto ids = ipc::peer_ids(*fx.h->ip);
                if (ids.size() != 2) return false;
                return std::find(ids.begin(), ids.end(), fx.original) != ids.end();
            },
            ms(3000));
        if (fx.reconnected) {
            const auto ids = ipc::peer_ids(*fx.h->ip);
            fx.peer_id_stable = std::find(ids.begin(), ids.end(), fx.original) != ids.end();
            ipc::notify(*fx.h->ip, fx.original, fx.probe);
            fx.notify_seen = fx.h->box.wait_type(kTypeIpcNotify, ms(2000));
        }
    };
    auto expect_reconnect_reuses_peer_and_delivers = [](const Fx& fx) {
        REQUIRE(fx.h->peers_up);
        REQUIRE(fx.broken_seen);
        REQUIRE(fx.reconnected);
        REQUIRE(fx.peer_id_stable);
        REQUIRE(fx.notify_seen);
    };

    auto fx = build_loopback_with_fast_backoff();
    run_kill_then_wait_reconnect(*fx);
    expect_reconnect_reuses_peer_and_delivers(*fx);
}
