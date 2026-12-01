// 02 跨进程数据面机制测：父进程建环，fork 后子进程 adopt 继承的 fd；
// 验证父写子读、子写父读、DataReady 零拷贝、take_data 优先 rx 环、seq 跳号 DataLost、断连收尾。
// fork 编排在 Act 内完成；子进程不跑 Catch2 断言，用退出码回报结果，父进程统一断言。
// 全部用例为 Arrange-Act-Assert 三段式，每段一个具名函数（规范见 doc/testing.md）。
#include <catch2/catch_test_macros.hpp>

#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <csignal>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "common/fixture.h"
#include "ipc_internal.h"

using namespace doll::test;

namespace {

std::atomic<int> g_sock{0};

constexpr int kWaitMs = 5000;                       // 父/子每步等待上限
constexpr int kConnectRetryMs = 3000;               // 子进程等父进程 listen 的上限
constexpr uint64_t kTakeTimeoutNs = 3'000'000'000ull;

// 子进程退出码：父进程据此定位失败步骤（子进程内不做 Catch2 断言）
enum ChildExit : int {
    kChildOk = 0,
    kChildConnectFailed = 10,
    kChildAdoptFailed = 11,
    kChildInstallFailed = 12,
    kChildNoBlock = 13,
    kChildWriteFailed = 14,
    kChildNoAck = 15,
    kChildNoLost = 16,
    kChildNoReady = 17,
};

enum class ChildMode { kEvents, kPull, kSeqGap };

std::string unique_sock_path() {
    return "/tmp/doll-ipc-xproc-" + std::to_string(::getpid()) + "-" +
           std::to_string(g_sock.fetch_add(1)) + ".sock";
}

std::vector<std::byte> bytes_of(const std::string& text) {
    std::vector<std::byte> out(text.size());
    for (size_t i = 0; i < text.size(); ++i) out[i] = std::byte{uint8_t(text[i])};
    return out;
}

std::string text_of(const DataBlockView& block_view) {
    return std::string(static_cast<const char*>(block_view.data), block_view.len);
}

std::optional<Event> find_event(const EventBox& box, EventType type, size_t skip = 0) {
    size_t matched = 0;
    for (auto& ev : box.all()) {
        if (ev.type == type && matched++ == skip) return ev;
    }
    return std::nullopt;
}

size_t count_events(const EventBox& box, EventType type) {
    size_t matched = 0;
    for (auto& ev : box.all())
        if (ev.type == type) ++matched;
    return matched;
}

std::optional<IpcMessageView> find_notify(const EventBox& box, const std::string& prefix,
                                          size_t skip = 0) {
    size_t matched = 0;
    for (auto& ev : box.all()) {
        if (ev.type != kTypeIpcNotify) continue;
        auto view = std::any_cast<IpcMessageView>(ev.payload);
        if (view.body.rfind(prefix, 0) == 0 && matched++ == skip) return view;
    }
    return std::nullopt;
}

bool wait_notify(const EventBox& box, const std::string& prefix, int timeout_ms = kWaitMs) {
    return wait_until([&] { return find_notify(box, prefix).has_value(); }, ms(timeout_ms));
}

bool wait_data(const EventBox& box, size_t skip = 0) {
    return wait_until([&] { return count_events(box, kTypeIpcDataReady) > skip; }, ms(kWaitMs));
}

void send_text(Ipc& ip, PeerId to, const std::string& text) {
    IpcMessage msg{};
    msg.body = text;
    ipc::notify(ip, to, msg);
}

PeerId connect_with_retry(Ipc& ip, const std::string& path, PipeId events) {
    PeerId peer = 0;
    const auto deadline = Clock::now() + ms(kConnectRetryMs);
    while (Clock::now() < deadline && peer == 0) {
        peer = ipc::connect(ip, path, events);
        if (peer == 0) std::this_thread::sleep_for(ms(2));
    }
    return peer;
}

bool reap_within(pid_t child, int& status) {
    const bool exited = wait_until([&] {
        pid_t got = ::waitpid(child, &status, WNOHANG);
        return got == child || (got < 0 && errno == ECHILD);
    }, ms(kWaitMs));
    if (!exited) {
        ::kill(child, SIGKILL);
        ::waitpid(child, &status, 0);
    }
    return exited;
}

// ===== 子进程侧：connect → adopt/install → 按模式收发 =====

int run_child_events(Ipc& ip, EventBox& box, PeerId hub) {
    send_text(ip, hub, "ready");
    if (!wait_data(box)) return kChildNoBlock;
    auto ready = find_event(box, kTypeIpcDataReady);
    if (!ready) return kChildNoBlock;
    DataBlockView received = std::any_cast<DataBlockView>(ready->payload);
    const std::string received_text = text_of(received);
    ipc::release(ip, received);

    if (!ipc::write_data(ip, hub, bytes_of("child-block"))) return kChildWriteFailed;
    send_text(ip, hub, "report:" + received_text);
    if (!wait_notify(box, "ack")) return kChildNoAck;
    return kChildOk;
}

int run_child_pull(Ipc& ip, EventBox& box, PeerId hub, ipc::ShmRing&& tx, ipc::ShmRing&& rx) {
    // 拉取态与事件路按环二选一：rx 不挂读单，父进程先写、子进程再拉
    if (ipc::install_ring(ip, hub, ipc::RingDir::kTx, std::move(tx), box.pipe(), false) == 0)
        return kChildInstallFailed;
    if (ipc::install_ring(ip, hub, ipc::RingDir::kRx, std::move(rx), box.pipe(), false) == 0)
        return kChildInstallFailed;
    send_text(ip, hub, "ready");
    if (!wait_notify(box, "written")) return kChildNoReady;

    auto block = ipc::take_data(ip, hub, kTakeTimeoutNs);
    if (!block) return kChildNoBlock;
    const std::string received_text = text_of(*block);
    ipc::release(ip, *block);
    send_text(ip, hub, "report:" + received_text);
    if (!wait_notify(box, "ack")) return kChildNoAck;
    return kChildOk;
}

int run_child_seq_gap(Ipc& ip, EventBox& box, PeerId hub) {
    send_text(ip, hub, "ready");
    if (!wait_data(box)) return kChildNoBlock;
    auto first = find_event(box, kTypeIpcDataReady);
    if (!first) return kChildNoBlock;
    DataBlockView first_block = std::any_cast<DataBlockView>(first->payload);
    ipc::release(ip, first_block);
    send_text(ip, hub, "consumed");

    const bool lost_seen = wait_until([&] {
        return find_event(box, kTypeIpcDataLost).has_value() &&
               count_events(box, kTypeIpcDataReady) >= 2;
    }, ms(kWaitMs));
    if (!lost_seen) return kChildNoLost;
    auto lost = find_event(box, kTypeIpcDataLost);
    auto lost_payload = std::any_cast<IpcLostPayload>(lost->payload);

    auto second = find_event(box, kTypeIpcDataReady, 1);
    if (!second) return kChildNoBlock;
    DataBlockView second_block = std::any_cast<DataBlockView>(second->payload);
    const std::string received_text = text_of(second_block);
    ipc::release(ip, second_block);

    send_text(ip, hub, "report:lost=" + std::to_string(lost_payload.from) + "-" +
                             std::to_string(lost_payload.to) + ";body=" + received_text);
    if (!wait_notify(box, "ack")) return kChildNoAck;
    return kChildOk;
}

int run_child(ChildMode mode, const std::string& path, int parent_to_child_memfd,
              int parent_to_child_efd, int child_to_parent_memfd, int child_to_parent_efd) {
    LoopFixture loop;
    TimerPtr timer = tmr::create(*loop.d);
    IpcPtr ip = ipc::create(*loop.d, *timer);
    EventBox box(*loop.d);

    PeerId hub = connect_with_retry(*ip, path, box.pipe());
    if (hub == 0) return kChildConnectFailed;

    int result = kChildOk;
    if (mode == ChildMode::kPull) {
        ipc::ShmRing tx(child_to_parent_memfd, child_to_parent_efd);
        ipc::ShmRing rx(parent_to_child_memfd, parent_to_child_efd);
        result = run_child_pull(*ip, box, hub, std::move(tx), std::move(rx));
    } else {
        if (!ipc::adopt_data_rings(*ip, hub, child_to_parent_memfd, child_to_parent_efd,
                                   parent_to_child_memfd, parent_to_child_efd)) {
            return kChildAdoptFailed;
        }
        result = mode == ChildMode::kEvents ? run_child_events(*ip, box, hub)
                                            : run_child_seq_gap(*ip, box, hub);
    }
    ipc::stop(*ip);
    return result;
}

// ===== 父进程侧：listen → 装环 → 按模式驱动子进程 → 收尾 =====

struct ParentOutcome {
    bool peer_up = false;
    bool rings_installed = false;
    bool saw_ready = false;
    bool saw_child_block = false;
    std::string child_block_text;
    bool saw_report = false;
    std::string report;
    bool child_reaped = false;
    int child_status = -1;
    bool saw_broken = false;
    bool write_after_close_rejected = false;
    bool peer_gone_after_stop = false;
};

bool wait_child_ready(const EventBox& box) { return wait_notify(box, "ready"); }

std::string first_report(const EventBox& box) {
    auto view = find_notify(box, "report:");
    return view ? view->body : std::string{};
}

void drive_events_mode(Ipc& ip, EventBox& box, PeerId child, ParentOutcome& out) {
    ipc::write_data(ip, child, bytes_of("parent-block"));
    out.saw_child_block = wait_data(box);
    auto ev = find_event(box, kTypeIpcDataReady);
    if (ev) out.child_block_text = text_of(std::any_cast<DataBlockView>(ev->payload));
    if (ev) {
        DataBlockView view = std::any_cast<DataBlockView>(ev->payload);
        ipc::release(ip, view);
    }
    out.saw_report = wait_until([&] { return find_notify(box, "report:").has_value(); }, ms(kWaitMs));
    out.report = first_report(box);
    send_text(ip, child, "ack");
}

void drive_pull_mode(Ipc& ip, EventBox& box, PeerId child, ParentOutcome& out) {
    ipc::write_data(ip, child, bytes_of("pull-block"));
    send_text(ip, child, "written");
    out.saw_report = wait_until([&] { return find_notify(box, "report:").has_value(); }, ms(kWaitMs));
    out.report = first_report(box);
    send_text(ip, child, "ack");
}

void drive_seq_gap_mode(Ipc& ip, EventBox& box, PeerId child, ParentOutcome& out) {
    ipc::write_data(ip, child, bytes_of("block-0"));
    out.saw_ready = out.saw_ready && wait_notify(box, "consumed");
    ipc::skip_ring_seq(ip, child, 2);                    // 下一 seq 直接跳到 3（丢 1、2）
    ipc::write_data(ip, child, bytes_of("block-3"));
    out.saw_report = wait_until([&] { return find_notify(box, "report:").has_value(); }, ms(kWaitMs));
    out.report = first_report(box);
    send_text(ip, child, "ack");
}

ParentOutcome run_parent(ChildMode mode, const std::string& path, pid_t child,
                         ipc::ShmRing parent_to_child, ipc::ShmRing child_to_parent) {
    LoopFixture loop;
    TimerPtr timer = tmr::create(*loop.d);
    IpcPtr ip = ipc::create(*loop.d, *timer);
    EventBox box(*loop.d);
    ipc::listen(*ip, path, box.pipe());

    ParentOutcome out;
    out.peer_up = wait_until([&] { return !ipc::peer_ids(*ip).empty(); }, ms(kWaitMs));
    if (!out.peer_up) {
        out.child_reaped = reap_within(child, out.child_status);
        ipc::stop(*ip);
        return out;
    }
    const PeerId child_peer = ipc::peer_ids(*ip).front();

    const RingId tx = ipc::install_ring(*ip, child_peer, ipc::RingDir::kTx,
                                        std::move(parent_to_child), box.pipe(), false);
    const RingId rx = ipc::install_ring(*ip, child_peer, ipc::RingDir::kRx,
                                        std::move(child_to_parent), box.pipe(), true);
    out.rings_installed = tx != 0 && rx != 0;
    if (!out.rings_installed) {
        out.child_reaped = reap_within(child, out.child_status);
        ipc::stop(*ip);
        return out;
    }

    out.saw_ready = wait_child_ready(box);
    if (out.saw_ready) {
        if (mode == ChildMode::kEvents) drive_events_mode(*ip, box, child_peer, out);
        else if (mode == ChildMode::kPull) drive_pull_mode(*ip, box, child_peer, out);
        else drive_seq_gap_mode(*ip, box, child_peer, out);
    }

    out.child_reaped = reap_within(child, out.child_status);
    out.saw_broken = wait_until([&] { return find_event(box, kTypeIpcBroken).has_value(); },
                                ms(kWaitMs));
    out.write_after_close_rejected =
        !ipc::write_data(*ip, child_peer, bytes_of("after-close"));
    ipc::stop(*ip);
    out.peer_gone_after_stop = ipc::peer_ids(*ip).empty();
    return out;
}

struct XprocOutcome {
    ParentOutcome parent;
    bool forked = false;
};

XprocOutcome run_xproc(ChildMode mode) {
    const std::string path = unique_sock_path();
    ipc::ShmRing parent_to_child(ipc::kRingBytes);
    ipc::ShmRing child_to_parent(ipc::kRingBytes);
    const pid_t child = ::fork();
    if (child == 0) {
        const int code = run_child(mode, path, parent_to_child.memfd_fd(),
                                   parent_to_child.wake_fd(), child_to_parent.memfd_fd(),
                                   child_to_parent.wake_fd());
        ::_exit(code);                                  // 跳过父进程侧对象析构与缓冲
    }
    XprocOutcome out;
    out.forked = child > 0;
    if (!out.forked) {
        ::unlink(path.c_str());
        return out;
    }
    out.parent = run_parent(mode, path, child, std::move(parent_to_child),
                            std::move(child_to_parent));
    ::unlink(path.c_str());
    return out;
}

}  // namespace

TEST_CASE("02：fork 继承环——父写子读、子写父读（双向 DataReady + 干净收尾）", "[02][xproc]") {
    struct Fx {
        XprocOutcome outcome;
        std::string expected_report = "report:parent-block";
        std::string expected_child_block = "child-block";
    };

    auto build_forked_ring_pair = [] { return std::make_unique<Fx>(); };
    auto run_event_roundtrip = [](Fx& fx) { fx.outcome = run_xproc(ChildMode::kEvents); };
    auto expect_bidirectional_delivery_and_clean_shutdown = [](const Fx& fx) {
        REQUIRE(fx.outcome.forked);
        REQUIRE(fx.outcome.parent.peer_up);
        REQUIRE(fx.outcome.parent.rings_installed);
        REQUIRE(fx.outcome.parent.saw_ready);
        REQUIRE(fx.outcome.parent.saw_child_block);
        REQUIRE(fx.outcome.parent.child_block_text == fx.expected_child_block);
        REQUIRE(fx.outcome.parent.saw_report);
        REQUIRE(fx.outcome.parent.report == fx.expected_report);
        REQUIRE(fx.outcome.parent.child_reaped);
        REQUIRE(WIFEXITED(fx.outcome.parent.child_status));
        REQUIRE(WEXITSTATUS(fx.outcome.parent.child_status) == kChildOk);
        REQUIRE(fx.outcome.parent.saw_broken);
        REQUIRE(fx.outcome.parent.write_after_close_rejected);
        REQUIRE(fx.outcome.parent.peer_gone_after_stop);
    };

    auto fx = build_forked_ring_pair();
    run_event_roundtrip(*fx);
    expect_bidirectional_delivery_and_clean_shutdown(*fx);
}

TEST_CASE("02：fork 继承环——take_data 优先从 rx 环拉取块", "[02][xproc]") {
    struct Fx {
        XprocOutcome outcome;
        std::string expected_report = "report:pull-block";
    };

    auto build_forked_ring_pair = [] { return std::make_unique<Fx>(); };
    auto run_pull_receive = [](Fx& fx) { fx.outcome = run_xproc(ChildMode::kPull); };
    auto expect_pulled_from_rx_ring = [](const Fx& fx) {
        REQUIRE(fx.outcome.forked);
        REQUIRE(fx.outcome.parent.peer_up);
        REQUIRE(fx.outcome.parent.rings_installed);
        REQUIRE(fx.outcome.parent.saw_ready);
        REQUIRE(fx.outcome.parent.saw_report);
        REQUIRE(fx.outcome.parent.report == fx.expected_report);
        REQUIRE(fx.outcome.parent.child_reaped);
        REQUIRE(WIFEXITED(fx.outcome.parent.child_status));
        REQUIRE(WEXITSTATUS(fx.outcome.parent.child_status) == kChildOk);
    };

    auto fx = build_forked_ring_pair();
    run_pull_receive(*fx);
    expect_pulled_from_rx_ring(*fx);
}

TEST_CASE("02：fork 继承环——seq 跳号投 kTypeIpcDataLost 且后续块继续送达", "[02][xproc]") {
    struct Fx {
        XprocOutcome outcome;
        std::string expected_report = "report:lost=1-3;body=block-3";
    };

    auto build_forked_ring_pair = [] { return std::make_unique<Fx>(); };
    auto run_seq_gap_delivery = [](Fx& fx) { fx.outcome = run_xproc(ChildMode::kSeqGap); };
    auto expect_gap_reported_and_flow_continues = [](const Fx& fx) {
        REQUIRE(fx.outcome.forked);
        REQUIRE(fx.outcome.parent.peer_up);
        REQUIRE(fx.outcome.parent.rings_installed);
        REQUIRE(fx.outcome.parent.saw_ready);
        REQUIRE(fx.outcome.parent.saw_report);
        REQUIRE(fx.outcome.parent.report == fx.expected_report);
        REQUIRE(fx.outcome.parent.child_reaped);
        REQUIRE(WIFEXITED(fx.outcome.parent.child_status));
        REQUIRE(WEXITSTATUS(fx.outcome.parent.child_status) == kChildOk);
    };

    auto fx = build_forked_ring_pair();
    run_seq_gap_delivery(*fx);
    expect_gap_reported_and_flow_continues(*fx);
}
