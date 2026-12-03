#pragma once

// tests/common：LLM 事件注入器——P3 退役 LlmTransport 后，测试直接往 AI inbox 投 03 事件。
// 仅测试用；生产装配走 03 客户端桩（net::open_client）。
#include <string>
#include <utility>

#include "disp.h"
#include "net.h"

namespace doll::test {

struct LlmInjector {
    Dispatcher* d = nullptr;
    PipeId      events = kNoPipe;
    ConnId      conn = 1;

    void push(std::string text) {
        disp::post(*d, Event{kTypeNetText, 0, events, clock_ns(),
                             NetText{conn, std::move(text)}, &kTypeNetText});
    }
    void head(int32_t status) {
        disp::post(*d, Event{kTypeNetHttpHead, 0, events, clock_ns(),
                             HttpHead{conn, status, {}}, &kTypeNetHttpHead});
    }
    void end(int32_t why) {
        disp::post(*d, Event{kTypeNetTextEnd, 0, events, clock_ns(),
                             NetTextEnd{conn, why, 0}, &kTypeNetTextEnd});
    }
    void down(int32_t why = int32_t(NetErr::kBroken)) {
        disp::post(*d, Event{kTypeNetDown, 0, events, clock_ns(),
                             NetConnInfo{conn, 0, why}, &kTypeNetDown});
    }
};

}  // namespace doll::test
