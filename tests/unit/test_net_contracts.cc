// 03 契约单测：事件号段/唯一性/Qos 行、连接形与 NetErr 码值、HTTP 契约结构字段。
// 全部用例为 Arrange-Act-Assert 三段式（规范见 doc/testing.md）。
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <memory>
#include <set>
#include <type_traits>

#include "net.h"
#include "policy.h"

namespace {

constexpr std::array<EventDef, 8> kNetEventRows{
    kTypeNetText,       kTypeNetMessage,     kTypeNetUp,         kTypeNetDown,
    kTypeNetReconnect,  kTypeNetConnectDone, kTypeNetHttpHead,   kTypeNetTextEnd,
};

}  // namespace

TEST_CASE("03：事件定义全部落在 200–299 且 id 唯一", "[03][contract]") {
    struct Fx {
        bool unique = false;      // 初值 false：Act 没跑到就过不了断言
        bool in_segment = false;  // 初值 false：同上
    };

    auto build_net_event_table = [] {
        return std::make_unique<Fx>();
    };
    auto run_row_audit = [](Fx& fx) {
        fx.unique = rows_unique(kNetEventRows);
        fx.in_segment = rows_in_segments(kNetEventRows);
    };
    auto expect_rows_valid = [](const Fx& fx) {
        static_assert(rows_unique(kNetEventRows));
        static_assert(rows_in_segments(kNetEventRows));
        REQUIRE(fx.unique);
        REQUIRE(fx.in_segment);
    };

    auto fx = build_net_event_table();
    run_row_audit(*fx);
    expect_rows_valid(*fx);
}

TEST_CASE("03：事件 Qos 行与文档一致（连接状态与 HTTP 收尾关键阻塞）", "[03][contract]") {
    struct Fx {
        Qos http_head = Qos::kDropCount;  // 初值故意与期望相反：Act 没跑到就过不了断言
        Qos text_end = Qos::kDropCount;
        Qos net_down = Qos::kDropCount;
        Qos net_text = Qos::kDropCount;
    };

    auto build_qos_rows = [] {
        return std::make_unique<Fx>();
    };
    auto run_read_qos_rows = [](Fx& fx) {
        fx.http_head = kTypeNetHttpHead.qos;
        fx.text_end = kTypeNetTextEnd.qos;
        fx.net_down = kTypeNetDown.qos;
        fx.net_text = kTypeNetText.qos;
    };
    auto expect_documented_qos = [](const Fx& fx) {
        static_assert(kTypeNetHttpHead.qos == Qos::kBlock);
        static_assert(kTypeNetTextEnd.qos == Qos::kBlock);
        REQUIRE(fx.http_head == Qos::kBlock);
        REQUIRE(fx.text_end == Qos::kBlock);
        REQUIRE(fx.net_down == Qos::kBlock);
        REQUIRE(fx.net_text == Qos::kBlock);
    };

    auto fx = build_qos_rows();
    run_read_qos_rows(*fx);
    expect_documented_qos(*fx);
}

TEST_CASE("03：连接形与 NetErr 码值与文档一致且互不相同", "[03][contract]") {
    struct Fx {
        uint8_t shapes[3] = {0, 0, 0};
        std::array<int32_t, 6> errs{};
        size_t unique_errs = 0;
    };

    auto build_shape_and_error_codes = [] {
        return std::make_unique<Fx>();
    };
    auto run_read_constants = [](Fx& fx) {
        fx.shapes[0] = kTextStream;
        fx.shapes[1] = kFramed;
        fx.shapes[2] = kHttpStream;
        fx.errs = {int32_t(NetErr::kOk),        int32_t(NetErr::kBroken), int32_t(NetErr::kTimeout),
                   int32_t(NetErr::kBadStream), int32_t(NetErr::kTooLarge), int32_t(NetErr::kClosed)};
        fx.unique_errs = std::set<int32_t>(fx.errs.begin(), fx.errs.end()).size();
    };
    auto expect_documented_values = [](const Fx& fx) {
        REQUIRE(fx.shapes[0] == 1);
        REQUIRE(fx.shapes[1] == 2);
        REQUIRE(fx.shapes[2] == 3);
        REQUIRE(fx.errs[0] == 0);
        REQUIRE(fx.errs[1] == -1);
        REQUIRE(fx.errs[2] == -2);
        REQUIRE(fx.errs[3] == -3);
        REQUIRE(fx.errs[4] == -4);
        REQUIRE(fx.errs[5] == -5);
        REQUIRE(fx.unique_errs == fx.errs.size());
    };

    auto fx = build_shape_and_error_codes();
    run_read_constants(*fx);
    expect_documented_values(*fx);
}

TEST_CASE("03：HTTP 契约结构字段齐全且可组装回读", "[03][contract]") {
    struct Fx {
        std::string method;         // Act 回读：HttpRequestSpec.method
        std::string path;           // Act 回读：HttpRequestSpec.path
        size_t      spec_headers = 0;
        std::string body;
        int32_t     status = 0;     // Act 回读：HttpHead.status
        size_t      head_headers = 0;
        int32_t     why = 1;        // 初值与期望（0）相反：Act 没跑到就过不了断言
        uint64_t    bytes = 1;
    };

    auto build_http_contract_samples = [] {
        auto fx = std::make_unique<Fx>();
        return fx;
    };
    auto run_assemble_and_read_back = [](Fx& fx) {
        HttpRequestSpec spec{.method = "POST",
                             .path = "/v1/chat/completions",
                             .headers = {HttpHeader{"Content-Type", "application/json"},
                                         HttpHeader{"Accept", "text/event-stream"}},
                             .body = "{\"model\":\"m\"}"};
        HttpHead head{.conn = 7, .status = 401, .headers = {HttpHeader{"retry-after", "1"}}};
        NetTextEnd end{.conn = 7, .why = 0, .bytes = 42};

        fx.method = spec.method;
        fx.path = spec.path;
        fx.spec_headers = spec.headers.size();
        fx.body = spec.body;
        fx.status = head.status;
        fx.head_headers = head.headers.size();
        fx.why = end.why;
        fx.bytes = end.bytes;
    };
    auto expect_fields_hold = [](const Fx& fx) {
        REQUIRE(fx.method == "POST");
        REQUIRE(fx.path == "/v1/chat/completions");
        REQUIRE(fx.spec_headers == 2u);
        REQUIRE(fx.body == "{\"model\":\"m\"}");
        REQUIRE(fx.status == 401);
        REQUIRE(fx.head_headers == 1u);
        REQUIRE(fx.why == 0);
        REQUIRE(fx.bytes == 42u);
    };

    auto fx = build_http_contract_samples();
    run_assemble_and_read_back(*fx);
    expect_fields_hold(*fx);
}
