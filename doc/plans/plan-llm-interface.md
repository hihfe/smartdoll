# LLM 接口层落地计划（云端 API · 本地反代 · 真 LlmTransport）

> 状态：草案 v0.1 · 2026-12-01 · **传输半边已落地**（2026-12-03，[plan-llm-http-boundary.md](./plan-llm-http-boundary.md) P3/P4）：`LlmTransport` 端口与 `llm_http.cc` 的 socket/线程半边已退役，06 改直连 03 的 `kHttpStream`/`send_http`；本计划的 SSE 断句与 `encode_llm_request` 部分继续有效
> 基线：P3/P4 完成后 `ctest --test-dir build` 317/317 通过
> 范围：**仅接口层**——把 `LlmTransport` 注入缝从脚本 mock 换成真 HTTP/SSE 客户端，打通「06 → 本地反代 → 云端 OpenAI 兼容 API」链路
> 非范围：长期记忆（SQLite FTS5，阶段 2）、03 网络模块落地、02 数据面跨进程、记忆提取、会话摘要、多方言、连接池

---

## 0. 摘要

1. **06 的 LLM 路径已全部就绪**：`encode_llm_request`（OpenAI 方言，`ai.cc:351`）、SSE 断句解析（`decode_llm_chunk`）、首增量超时（`kTypeLlmFstTimer`）、断连结案（`on_llm_down` → `kBroken`）、单发约束（`ai.cc:1126`）都在跑，测试覆盖中。
2. **唯一缺口是传输件**：`LlmTransport`（`ai.h:170`）目前只有脚本 mock 实现（`mock_engines.cc:83`），真机 `--engine real` 时 LLM 仍走脚本回包（`ai_main.cc:106`）。
3. **TLS 交给本地反代**：C++ 侧只对 `http://127.0.0.1:PORT` 说明文 HTTP，不引 OpenSSL/curl，`doc/tech-stack.md:22`「原生 socket + nlohmann/json」选型不变。
4. **改动收敛在三处**：新增传输件实现文件、`ai_main` 装配与参数、少量头文件声明——06 契约（`ai.h` 号段/门面）与 M2 对话层**零改动**。
5. 估算（单人顺序）：**约 4–6 人日**。

---

## 1. 已定决策

| # | 决策点 | 选择 | 依据 | 代价 | 影响面 |
|---|---|---|---|---|---|
| D1 | LLM 部署形态 | 云端 OpenAI 兼容 API | 零算力压力；dialect 0（OpenAI 形）已支持 | 断网不可用；隐私上云 | 06 反代前需网络通路 |
| D2 | TLS 终结 | **本地反代**（caddy/nginx 终结 TLS → 上游透传） | C++ 侧零 TLS 依赖，原生 socket 选型不变；key 由反代注入/透传 | 部署多一个进程 | 仅部署形态，代码只认 `http://127.0.0.1` |
| D3 | 记忆（阶段 2） | 跨会话事实记忆，SQLite FTS5 自研 | 纯 C++、零新依赖、离线可用（Hermes 式设计） | 语义检索弱于向量库 | **本计划不实施**，仅保证 06 无状态不被破坏 |
| D4 | 传输线程模型 | **专用 IO 线程**：`send_text` 入队即返，IO 线程连接/读流/投事件，`close()` 信号取消 | `send_text` 在 inbox 消费线程调用（`ai.cc:1146`）不可阻塞；SSE 长流占 01 池线程会饿死 ASR/TTS 代跑；单发约束使一 IO 线程足够 | 每传输件一个常驻线程（空闲阻塞在条件变量） | 只在新文件内，06 其余不知情 |
| D5 | 配置注入 | CLI 参数 `--llm-url/--llm-model` + env 兜底（`DOLL_LLM_API_KEY`） | 与 `ai_main` 既有 `--asr-dir/--tts-dir` 风格一致 | key 出现在 env 而非参数（更安全） | 只动 `ai_main.cc` |
| D6 | HTTP 传输归属 | **连接/传输帧归 03，报文语义归 06**（2026-12-02 追认，见 [plan-llm-http-boundary.md](./plan-llm-http-boundary.md)） | 03 是唯一网络 socket 出口；03 落地后 `llm_http.cc` 的 socket/线程半边即临时件 | 本计划 D4「专用 IO 线程」随之退役 | `LlmTransport` 端口、`llm_http.cc` 半边、`ai_main` 装配 |

---

## 2. 依赖关系简图（目标形态）

```
分层：

M2 biz-dialog ──(02 RPC，契约不变)──► 06 ai
                                        │
                    ┌───────────────────┼───────────────────┐
                    │ 既有（不动）        │ 本次新增            │ 既有（不动）
                    ▼                   ▼                   ▼
             encode_llm_request   HttpLlmTransport      decode_llm_chunk
             ai.cc:351            (新 src/06-ai/        on_llm_text/ai.cc:1023
             单发/超时/结案         llm_http.cc)          on_llm_down/ai.cc:1051
                                  ├─ 专用 IO 线程
                                  └─ 原生 socket（明文 HTTP）
                                        │
                                        ▼
                              本地反代 127.0.0.1:PORT（caddy/nginx，终结 TLS）
                                        │
                                        ▼
                              云端 OpenAI 兼容 API（/v1/chat/completions, stream）

依赖方向：llm_http.cc → ai.h（只用 LlmTransport/LlmText/kTypeAiLlmText 契约）
         06 其余部分 → 不感知 llm_http.cc（经 AiDeps.llm 注入缝，ai.h:181）
         反代 → 云端（部署层，代码不感知）
```

**规则核对**：改传输件只动一个模块（规则 1/10）；经既有注入缝注入、无新全局状态（规则 2/7）；SSE 解析纯函数已可单测（规则 8）。

---

## 3. 计划表

### P0 · 契约与头文件（0.5 人日）

| # | 任务 | 文件 | 内容 | 验收 |
|---|---|---|---|---|
| P0.1 | 传输件配置结构 | `include/ai.h` | `struct LlmHttpConfig { std::string url; std::string model; std::string api_key; uint32_t timeout_ms = 20000; }`（紧邻 `SherpaAsrConfig` 风格） | 编译通过 |
| P0.2 | 工厂声明 | `include/ai.h` | `std::shared_ptr<LlmTransport> make_http_llm(LlmHttpConfig, Dispatcher&);`（与 `make_scripted_llm` 同签名形，见 `ai_mock.h:27`） | 编译通过；mock 路径不受影响 |

### P1 · HTTP/SSE 传输件（2–2.5 人日）

| # | 任务 | 文件 | 内容 | 验收 |
|---|---|---|---|---|
| P1.1 | 请求编码（纯函数） | `src/06-ai/llm_http.cc` | `encode_http_request(cfg, body)` → `POST <path> HTTP/1.1` + `Host`/`Authorization: Bearer`/`Content-Type: application/json`/`Accept: text/event-stream` 头 + body | 单测：头字段齐全、key 缺省时不发 Authorization |
| P1.2 | 响应解析（纯函数） | `src/06-ai/llm_http.cc` | 状态行/头解析（≥400 → 报文错误）+ `Transfer-Encoding: chunked` 解帧 + SSE 行切分（`data: …\n\n`，`[DONE]` 透传） | 单测：200 流式、401/500、chunked 分片边界、半行缓冲 |
| P1.3 | 专用 IO 线程 | `src/06-ai/llm_http.cc` | `send_text` 加锁入队 + 唤醒即返；IO 线程：连接（`url` 解析 host/port/path）→ 写请求 → 循环读 socket → 每个完整文本段 `disp::post(kTypeAiLlmText{conn, text})` 到 `open()` 登记的管道（同 `mock_engines.cc:127` 投递形）；`close()` 置取消标志 + shutdown 唤醒 | 单测：mock TCP 服务端回脚本流，事件按序到达；close 后不再投递（同 ScriptedLlm generation 语义） |
| P1.4 | 断连/失败回流 | `src/06-ai/llm_http.cc` | 连接失败 / 读错误 / 对端关闭 → `disp::post(kTypeAiLlmDown)`（`ai_internal.h:29`）→ 既有 `on_llm_down` 全部 `kBroken` 结案（`ai.cc:1051`），**不新增错误路径** | 单测：拒连 → Down 事件；在飞任务收到 `LlmDone(kBroken)` |
| P1.5 | HTTP 错误状态映射 | `src/06-ai/llm_http.cc` | 4xx/5xx 状态行 → 投 `kTypeAiLlmDown`（对端拒绝与断连同归 `kBroken`，`AiErr::kRejected` 精细化留二阶段） | 单测：401 → Down；任务结案非超时 |

> **边界纪律**：P1 全部只用 `ai.h`/`ai_internal.h` 既有契约（`LlmText`/`LlmDown`/`kTypeAiLlmText`/`kTypeAiLlmDown`）；**不改** `ai.cc` 的解析、超时、账本一行。若发现必须改 06 主体，停下来报计划偏差。

### P2 · 装配与参数（0.5 人日）

| # | 任务 | 文件 | 内容 | 验收 |
|---|---|---|---|---|
| P2.1 | CLI/env 参数 | `tools/apps/ai_main.cc` | `Options` 增 `llm_url/llm_model`；`DOLL_LLM_API_KEY` env 兜底（`parse_args` 处，同现有参数风格 `ai_main.cc:29`） | `--help` 形参齐全；缺 key 可启动但 LLM 分件拒新单 |
| P2.2 | 装配分支 | `tools/apps/ai_main.cc` | `--llm-url` 给定 → `make_http_llm`；否则维持 `make_scripted_llm`（`ai_main.cc:106`），mock/CI 路径零变化 | 无 `--llm-url` 时 261 测试不破 |
| P2.3 | 反代部署样例 | `doc/`（本文件附录 A） | caddy 最小配置：`:PORT` 反代 `https://api.openai.com`（或兼容端点），注入/透传 key | 按附录手测一轮真对话 |

### P3 · 联调与回归（1 人日）

| # | 任务 | 内容 | 验收 |
|---|---|---|---|
| P3.1 | 机制测试 | `tests/mech/` 增 `test_llm_http_mech`：本进程起 mock TCP SSE 服务端，走完整 `llm_request → Delta* → Done` | 新测试通过；不依赖外网（规则 8：网络为注入点） |
| P3.2 | 端到端手测 | 反代 + 真 key：`--engine real --llm-url http://127.0.0.1:PORT` 跑 T3 链路 | 对话回复为云端模型真实内容；首增量超时 20 s 内不误杀（既有 G6 修复保持） |
| P3.3 | 回归 | `ctest --test-dir build` 全量 | 261 + 新增全绿 |

---

## 4. 验收命令（目标形态）

```bash
# 1. 起反代（现行配置见 tools/caddy/Caddyfile）
tools/caddy/run_llm_proxy.sh

# 2. 起链路（mock ASR/TTS 亦可，LLM 走真云端）
DOLL_LLM_API_KEY=sk-... ./build/tools/doll-hub \
  --in data/hello.wav --out out/reply.wav \
  --engine real --llm-url http://127.0.0.1:8080/v1/chat/completions \
  --llm-model gpt-4o-mini --turns 2 --once

# 3. 回归
ctest --test-dir build
```

通过标准：

| 项 | 标准 |
|---|---|
| 事件链 | `512 → 550* → 551 → 580* → 581`（同 T3 附录 B 形） |
| 真实性 | 回复内容随提问变化（非脚本固定 `--reply`） |
| 断连 | 反代中途 kill → 在飞任务 `LlmDone(kBroken)`，链路不挂死 |
| 打断 | 说话期 barge-in → `cancel(llm)` → IO 线程取消、不再投事件 |
| 回归 | 既有 261 测试零破坏；mock 装配路径行为不变 |

---

## 5. 风险与预留

| 风险 | 等级 | 处置 |
|---|---|---|
| chunked/SSE 解析边界情况（分片切在 UTF-8 中间） | 中 | P1.2 单测覆盖半行/多行/分片边界；按字节缓冲、行完整才解析 |
| IO 线程与 `close()`/`stop()` 竞态 | 中 | 沿用 ScriptedLlm 的 generation 取消语义（`mock_engines.cc:89`）：close 后迟到事件一律丢弃计数 |
| 反代超时短于 SSE 流时长 | 低 | 附录 A 配置写明 `flush_interval -1`（禁缓冲）与读超时放宽 |
| 首增量超时与真网延迟竞态 | 低 | 既有 `kTypeLlmFstTimer` 已挂（`ai.cc:1141`）；20 s 默认值可经 `llm_request` timeout 调 |
| 单发约束限制并发 | 已知 | 一期设计如此（`ai.cc:1126`）；连接池/多在飞为二阶段 |

**二阶段（不在本计划）**：① 长期记忆 SQLite FTS5（D3，M2 侧 `build_messages` 注入 + `kTypeDlgIdleTimer` 归档提取）；② `AiErr::kRejected` 精细化；③ 03 网络模块落地后 `LlmTransport` 换 net 桩（`ai.h:7` 既定路线）；④ keep-alive 连接复用。

---

## 附录 A · caddy 反代样例（历史；现行配置见 `tools/caddy/Caddyfile`）

```
:8080 {
    reverse_proxy https://api.openai.com {
        header_up Host api.openai.com
        header_up Authorization "Bearer {env.DOLL_LLM_API_KEY}"
        # SSE：禁响应缓冲，增量才能流到玩偶（flush_interval 是 reverse_proxy 子指令）
        flush_interval -1
        transport http {
            tls_server_name api.openai.com
        }
    }
}
```

> 兼容端点（DeepSeek/通义/本地 vLLM）只需改 `reverse_proxy` 目标与 `header_up`；玩偶侧 `--llm-url` 同步改即可，**代码零改动**——这就是 D2 反代形态的收益。

---

## 附录 B · 决策记录

| 日期 | 决策 | 结果 |
|---|---|---|
| 2026-12-01 | LLM 部署形态 | 云端 API（用户确认） |
| 2026-12-01 | 记忆需求 | 跨会话记住用户（用户确认） |
| 2026-12-01 | 记忆实现 | SQLite FTS5 自研轻量形（用户确认，**阶段 2**） |
| 2026-12-01 | TLS | 本地反代（用户确认，弃 OpenSSL/curl） |
| 2026-12-01 | 范围 | 先只做接口层（用户确认） |
| 2026-12-01 | 传输线程模型 | 专用 IO 线程（用户确认，弃 01 池代跑） |
| 2026-12-01 | 配置注入 | CLI 参数 + env 兜底（用户确认） |
| 2026-12-03 | 传输线程模型退役 | 06 直连 03 `kHttpStream`/`send_http`；`LlmTransport`/`llm_http.cc`/506/507 删除；`model` 仍归 06 `encode_llm_request`；03 客户端桩 + `doll-net` 落地（见 [plan-llm-http-boundary.md](./plan-llm-http-boundary.md) P3/P4） |
