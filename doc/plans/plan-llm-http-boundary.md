# LLM HTTP 传输归属迁移计划（03 网络 · 06 只留报文语义）

> 状态：已完成 · 2026-12-03（P0–P4；真 LLM 已用 DeepSeek + 本地 TLS 反代实测通过）
> 范围：**边界迁移**——把 `src/06-ai/llm_http.cc` 的 socket/连接/HTTP 传输半边收进 03 网络模块，06 只保留请求体语义、SSE 断句与增量解析
> 非范围：TLS（仍归本地反代）、连接池/多路复用、LLM 方言扩展、长期记忆、M2 重试策略、HTTP/2、重定向/1xx
> 关联：`doc/modules/03-network.md`、`doc/modules/06-ai.md`、`doc/plans/plan-llm-interface.md`（前序接口层计划）

---

## 0. 摘要

1. **归属结论**：HTTP 的**连接与传输帧**（DNS、socket、connect、读写、状态行/头、chunked、keep-alive、重连、读超时）归 **03 网络**；**报文语义**（请求体 JSON、SSE 断句、`[DONE]`、增量解析、错误映射）归 **06 AI**。
2. **现状问题**：`src/06-ai/llm_http.cc` 两半都做了。这不是“架构认为该归 AI”，而是 03 未落地时为了让真 LLM 先跑通而做的临时全栈件（`include/ai.h:5-7`、`doc/plans/plan-llm-interface.md:6,140`）。
3. **迁移路径**：先落 03 的 HTTP 客户端能力，再把 06 切到 03 的 net 门面，最后删除 06 的 socket/线程代码与 `LlmTransport` 端口。
4. **关键新契约**：03 新增 `kHttpStream` 连接形、`send_http` 门面原语、`206 HttpHead` 与 `207 TextEnd` 事件、`NetErr` 错误码。
5. **估算**：约 8–12 人日（03 落地 5–7，06 切换与测试改造 2–3，文档与回归 1–2）。

---

## 1. 已确认决策

| # | 决策点 | 选择 | 依据 | 代价 | 影响面 |
|---|---|---|---|---|---|
| D1 | 03 落地节奏 | **先落 03，再迁移 06** | 归属正确；06 的 `llm_http.cc` 冻结，不再加 socket 侧功能 | 03 范围从“待落地”变为本期交付 | 03 全部新文件、CMake、测试 |
| D2 | HTTP 帧归属 | **03 管状态行/头/chunked/keep-alive；06 管 SSE/JSON** | HTTP 传输帧是机制，SSE/JSON 是策略；避免 03 二期再实现 HTTP 导致重复 | 03 的“HTTP 二期”提前到一期；要实现三种体边界 | 03 文档与代码；06 只改错误映射 |
| D3 | 06 专用 IO 线程 | **仅临时，03 落地即删** | 06 的 inbox 不应有网络 IO；与 01 io_uring 事件模型一致 | 删除 `HttpLlmTransport` 的线程与 socket | `llm_http.cc` 半边删除 |
| S1 | HTTP 门面原语 | **`connect(kHttpStream)` + `send_http`；Up 前允许挂一个 pending** | 复用 `connect`/`close_conn`/`ConnId`/02 RPC/重连；连接与请求正交，支持 keep-alive；匹配现有 `LlmTransport`“立即返”语义 | 03 要维护每连接 HTTP 状态机 | `net.h`/`net.cc`、02 RPC、03 文档 |
| S2 | 响应结束事件 | **新增 `206 HttpHead` + 207 通用 `TextEnd`；203 所有断连照发** | 正常收尾与断连分离，自动重连不误触发；截断可判；03 只报事实，06 按“请求是否在飞”判定 | 03 要实现体边界；06 要接 `207` | `net.h` 事件表、03/06 文档 |
| S3 | 06 端口去留 | **退役 `LlmTransport`；06 直接消费 03 事件** | 03 是唯一网络门面；06 只有一套事件词汇；旧计划“接口退役”照做 | mock/测试缝要改造：5 个测试文件的 `MockLlm` 改为事件注入 | `ai.h`、`ai.cc`、5 个测试文件、`ai_main` |
| S3b | `model` 注入归属 | **06 的 `encode_llm_request` 注入请求体** | `model` 是 LLM 方言字段，HTTP 编码器不该认识它（`llm_http.cc:384-391` 是混层证据） | `LlmHttpConfig` 拆分：`model` 归 06，`url/api_key/timeout` 归 03 装配面 | `ai.h`、`ai.cc`、`ai_main` |
| S4 | 重试语义 | **03 不重放请求；06/M2 决定是否重试** | LLM POST 非幂等，自动重放会重复计费；机制（连接恢复）与策略（重试）分离 | 瞬时断网会失败一轮；未来重试需 `Idempotency-Key` | 03 重连状态机文档、06 错误映射 |
| S4b | 超时分工 | **03 读空闲超时 + 06 首增量/任务超时；`NetErr` 映射 `AiErr`** | SSE 可长跑，03 不设总时长；06 的业务超时独立；`kTimeout` 语义不丢 | 03/06 两层超时并存，需错误码表 | `net.h` `NetErr`、06 `on_net_down`/`on_net_text_end` |

---

## 2. 依赖关系简图

### 2.1 现状（偏移形态）

```text
M2 biz-dialog
   │ 02 RPC
   ▼
06 ai ──LlmTransport 注入缝──► HttpLlmTransport（src/06-ai/llm_http.cc）
                                   ├─ 自有 socket / DNS / connect / poll
                                   ├─ 自有 IO 线程
                                   └─ HTTP 头 + chunked + SSE 解析
                                         ▼
                                   本地反代 → 云端 LLM

03 net：设计完成，待落地（本链路未参与）
```

### 2.2 目标形态

```text
M2 biz-dialog
   │ 02 RPC
   ▼
06 ai（SSE/JSON、任务账本；无 socket、无 IO 线程）
   │ net::connect(kHttpStream) / send_http / close_conn
   ▼
03 net（TCP + HTTP/1.1 明文：请求序列化、状态/头解析、chunked、keep-alive、重连退避、读空闲超时）
   │ 01 io_uring 读写 + 04 定时
   ▼
本地反代（TLS 终结）→ 云端 OpenAI 兼容 API
```

依赖方向：06 → 03（客户端）；03 不依赖 06；TLS 仍归反代，03 不引 OpenSSL。

---

## 3. 契约变更

### 3.1 `include/net.h`（03）

```cpp
// ===== 连接形与请求/响应契约 =====
constexpr uint8_t kHttpStream = 3;   // 连接形：HTTP/1.1 客户端（新增）

struct HttpHeader     { std::string name; std::string value; };

struct HttpRequestSpec {
    std::string             method;   // "POST"
    std::string             path;     // "/v1/chat/completions"
    std::vector<HttpHeader> headers;  // Content-Type / Accept / Authorization（06 填）
    std::string             body;     // 06 组装好的 JSON
};

struct HttpHead {                     // 206 负载
    ConnId                  conn;
    int32_t                 status;   // 200 / 401 / 500 …
    std::vector<HttpHeader> headers;  // content-type / retry-after / x-request-id …
};

struct NetTextEnd {                   // 207 负载
    ConnId  conn;
    int32_t why;            // 0 = 按帧完整结束；非 0 = 截断/读错
    uint64_t bytes;         // 体字节数，观测用
};

inline constexpr EventDef kTypeNetHttpHead {206, kNet, Qos::kBlock}; // 响应头
inline constexpr EventDef kTypeNetTextEnd  {207, kNet, Qos::kBlock}; // 文本流结束

// ===== 传输错误码（203/207 的 why；不依赖 AiErr）=====
enum class NetErr : int32_t {
    kOk = 0, kBroken = -1, kTimeout = -2, kBadStream = -3, kTooLarge = -4, kClosed = -5,
};

// ===== 门面（客户端半边）=====
ConnId connect(Net&, const std::string& addr, uint8_t shape, PipeId events, uint64_t timeout_ns);
bool   send_http(Net&, ConnId, const HttpRequestSpec&);   // 本地入队即返
bool   close_conn(Net&, ConnId);
```

### 3.2 事件顺序（每连接串行）

```text
202 Up → 206 HttpHead → 200 Body* → 207 TextEnd
                            └─ 中途断：203 NetDown（可能没有 207）
```

- `206`：状态码 + 头；03 不判 4xx/5xx 是错误，只报事实。
- `207`：按 HTTP 帧完整结束（`why=0`）或截断（`why!=0`）。
- `203`：所有断连照发；06 只在有在飞任务时结案，空闲断连忽略。
- `send_http`：Up 前挂一个 pending；已有在飞请求/已关/背压返回 `false`。

### 3.3 `include/ai.h`（06）

- 删除 `LlmTransport`（`ai.h:170-176`）、`make_http_llm`（`ai.h:253`）、`LlmHttpConfig`（`ai.h:215-220`）。
- `AiDeps` 增：`Net* net`（空 = 测试事件注入模式）与 `LlmEndpoint { addr, path, api_key, model, timeout_ms }`。
- 内部事件 `506/507` 删除；`ai.cc` 直接注册 `200/203/206/207`。
- `encode_llm_request` 负责把 `model` 注入 JSON body；HTTP 头由 06 填 `Content-Type`/`Accept`/`Authorization`，03 补 `Host`/`Content-Length`。

### 3.4 错误映射（06 侧）

| 03 事实 | 06 结果 |
|---|---|
| `206` 非 2xx | `AiErr::kRejected`（最终结案优先级最高） |
| `207 why=0` 且没见 `[DONE]` | `AiErr::kBadStream` |
| `207 why!=0` / 在读 `203 NetErr::kBroken` | `AiErr::kBroken` |
| `203 NetErr::kTimeout` | `AiErr::kTimeout` |
| `[DONE]` 已到 | `AiErr::kOk`，后续事件忽略 |

---

## 4. 03 实施要点

- **新文件**：`src/03-net/net.cc`、`net_internal.h`、`http.cc`/`http_internal.h`；契约在 `include/net.h`。
- **纯函数**（先落，全部可单测）：URL 解析、请求序列化、状态行/头解析、chunked 解码、`Content-Length` 体结束判定。
- **HTTP 状态机**：`connecting → request_sent → reading_head → reading_body → done/idle`；每连接一份。
- **体边界**：`Content-Length`、`chunked`、`Connection: close` 三种都要支持；`Connection: close` 单发先跑通，keep-alive 作为同状态机第二步。
- **连接与 IO**：`getaddrinfo`/`connect` 走 `disp::submit` 代跑；socket 读写走 01 io_uring；退避与读空闲超时挂 04。
- **重连**：只恢复空闲连接，**绝不重放在飞请求**；在飞失败发 `203`；`close_conn` 停止重连。
- **限长**：头 16KB、单 chunk 16MB、体上限按行配置；超限断连并报 `NetErr::kTooLarge`。
- **不支持**：1xx、重定向、HTTP/2；按 `kBadStream`/`kRejected` 处理并写文档。
- **02 RPC**：门面调用编成 `request`，`send_http` op 的请求体为 JSON；响应/错误用 02 既有裁决；事件经 `notify` 信封回程。
- **非阻塞约束**：`send_http` 03 进程侧入队即返；客户端桩不等 TCP 建连/回包，避免卡住 06 的 inbox。

---

## 5. 06 实施要点

- `start_llm`：`encode_llm_request` 组 body → 填 `HttpRequestSpec` → `net::connect(kHttpStream)` → `net::send_http`。
- `TaskEntry` 增 `ConnId conn`（LLM 单发，也可用单个 `llm_conn` 字段）。
- 新增 inbox 处理：`on_net_http_head`、`on_net_text_end`、`on_net_down`；`on_net_text` 复用现有 SSE 解析。
- `on_llm_down` 现在硬编码 `kBroken`（`ai.cc:1046-1054`），必须改成按 `NetErr` 映射。
- `cancel`/`stop`：`net::close_conn`；已结案任务的迟到事件忽略。
- 删除 `llm_http.cc` 的 socket/线程半边；`line_is_done`/`feed_done_scan` 留 06；HTTP 纯函数迁 03。
- `ai.cc` 不再有 socket、线程、HTTP 编码；只剩 SSE/JSON 与任务账本。

---

## 6. mock 与测试缝（S3-B 的成本处置）

退役 `LlmTransport` 后，`ScriptedLlm` 与各测试里的 `MockLlm` 不再可用。处置：

- **生产/真机**：06 走真实 03 客户端桩。
- **`--engine mock`**：03 进程带 `--mock` 模式，对 `send_http` 回脚本 SSE；06 仍走真实 net 门面，不引入假 net。
- **06 单测**：`AiDeps.net = nullptr` 表示“不发送，事件由测试注入”；测试直接往 AI inbox 投 `200/203/206/207`。
- **需要改造的测试文件**：
  - `tests/mech/test_ai_mech.cc`（`MockLlm : LlmTransport`，`test_ai_mech.cc:133`）
  - `tests/mech/test_ai_ipc_mech.cc`（`test_ai_ipc_mech.cc:129`）
  - `tests/mech/test_ai_client_mech.cc`（`make_scripted_llm`，`test_ai_client_mech.cc:106`）
  - `tests/mech/test_dlg_mech.cc`（`test_dlg_mech.cc:119`）
  - `tests/unit/test_ai_pure.cc`、`tests/unit/test_ai_contracts.cc`（`AiDeps.llm`）
  - `tools/apps/ai_main.cc`（`test_llm_http_mech` 删除，`make_scripted_llm` 分支改 03 mock）
- **HTTP 纯函数测试**：`tests/unit/test_llm_http_pure.cc` 迁为 03 测试；SSE/`[DONE]` 测试留 06。

---

## 7. 计划表

### P0 · 契约与文档（0.5 人日）

| # | 任务 | 文件 | 内容 | 验收 |
|---|---|---|---|---|
| P0.1 | 03 契约 | `include/net.h` | `kHttpStream`、`HttpRequestSpec`/`HttpHead`/`NetTextEnd`、206/207、`NetErr`、`send_http` | 编译通过；策略行新增 |
| P0.2 | 06 契约 | `include/ai.h` | ~~删 `LlmTransport`/`make_http_llm`/`LlmHttpConfig`~~ **改为只增不删**（2026-12-02 用户确认）：增 `Net*`/`LlmEndpoint`；三件套退役推迟到 P3（删除会连带 P3 全部改造并打破测试，与 P0「编译通过」验收冲突） | 编译通过；既有测试零破坏 |
| P0.3 | 文档同步 | `doc/modules/03-network.md` | “HTTP 二期”改为“一期明文 HTTP 客户端”；补事件 206/207、`NetErr`、不重放规则 | 文档无矛盾 |
| P0.4 | 文档同步 | `doc/modules/06-ai.md`、`doc/plans/plan-llm-interface.md` | “经 03 文本流”改为“经 03 HTTP 文本流”；`LlmTransport` 退役；决策表补传输归属 | 文档无矛盾 |

### P1 · 03 纯函数与 HTTP 状态机（2–3 人日）

| # | 任务 | 文件 | 内容 | 验收 |
|---|---|---|---|---|
| P1.1 | URL/请求编码 | `src/03-net/http.cc` | `parse_http_url`、`encode_http_request`（无 model 注入） | 单测：头字段、Content-Length、缺省端口/path |
| P1.2 | 响应头解析 | `src/03-net/http.cc` | 状态行、头、`Transfer-Encoding: chunked`、`Content-Length`、16KB 头限 | 单测：200/chunked、401、头不完整、畸形 |
| P1.3 | chunked 解码 | `src/03-net/http.cc` | 尺寸行/数据/终止块/trailer；16MB 块限 | 单测：完整块、跨喂分片、非法尺寸行 |
| P1.4 | 体边界 | `src/03-net/http.cc` | `Content-Length`、chunked、EOF 三种结束 | 单测：三种结束形态 |

### P2 · 03 连接与客户端桩（2–3 人日）

| # | 任务 | 文件 | 内容 | 验收 |
|---|---|---|---|---|
| P2.1 | 连接状态机 | `src/03-net/net.cc` | `connect(kHttpStream)`、pending、Up/Head/Body/End/Down、keep-alive、退避重连、不重放 | mech：Up 前 pending、206→200→207、401 不重连、EOF 截断、读超时、空闲重连 |
| P2.2 | 02 RPC | `src/03-net/rpc.cc` | `send_http` op、事件 notify 信封回程 | 与 02 既有请求/响应语义一致 |
| P2.3 | mock TCP 服务端 | `tests/mech/test_net_http_mech.cc` | 本进程起 mock SSE 服务端，走 `send_http` 全链 | 新测试通过；不依赖外网 |

### P3 · 06 切换与测试改造（2–3 人日）

| # | 任务 | 文件 | 内容 | 验收 |
|---|---|---|---|---|
| P3.1 | 06 LLM 接 03 | `src/06-ai/ai.cc` | `start_llm` 组 `HttpRequestSpec`；`on_net_*`；`NetErr→AiErr`；删 506/507 | `ai.cc` 无 socket/线程/HTTP 编码 |
| P3.2 | 删临时件 | `src/06-ai/llm_http.cc` | 删 socket/线程半边；HTTP 纯函数迁 03；SSE 留 06 | 06 只剩 SSE/JSON |
| P3.3 | 装配与 mock | `tools/apps/ai_main.cc`、`hub_main.cc` | `net::create` 客户端桩；`LlmEndpoint`；03 `--mock` 分支 | `--engine mock` 走 03 mock；无 `--llm-url` 时测试不破 |
| P3.4 | 测试改造 | `tests/**` | 5 个 `MockLlm` 改事件注入；`test_llm_http_*` 拆分 | 全量 ctest 通过 |

### P4 · 联调与回归（1 人日）

| # | 任务 | 内容 | 验收 |
|---|---|---|---|
| P4.1 | 真反代 e2e | caddy 反代 + 真 key + `--engine real --llm-url` | 回复随提问变化；首增量 20s 内不误杀 |
| P4.2 | 断连/取消 | 反代中途 kill；说话期 barge-in | 在飞任务 `LlmDone(kBroken)`；取消后不再投事件 |
| P4.3 | 回归 | `ctest --test-dir build` 全量 | 既有测试零破坏；新增全绿 |
| P4.4 | 文档收尾 | README 进度、测试数、`doc/plans/plan-llm-interface.md` 决策记录 | 文档与代码一致 |

---

## 8. 验收命令与标准

```bash
# 03 纯函数 / 状态机
ctest --test-dir build -R "net_http" --output-on-failure

# 06 LLM 路径（事件注入 + 03 mock）
ctest --test-dir build -R "ai" --output-on-failure

# 全量
ctest --test-dir build --output-on-failure

# 真机反代链路（现行配置见 tools/caddy/Caddyfile）
tools/caddy/run_llm_proxy.sh
DOLL_LLM_API_KEY=sk-... ./build/tools/doll-hub \
  --in data/hello.wav --out out/reply.wav \
  --engine real --llm-url http://127.0.0.1:8080/v1/chat/completions \
  --llm-model gpt-4o-mini --turns 2 --once
```

通过标准：

| 项 | 标准 |
|---|---|
| 归属 | `grep` 06 源码无 `socket/connect/poll/getaddrinfo`；只剩 SSE/JSON |
| 事件链 | `512 → 550* → 551 → 580* → 581`（同 T3 形） |
| 03 状态机 | `202 → 206 → 200* → 207` 保序；401 不触发重连 |
| 截断 | 207 `why!=0` → `kBroken`；207 `why=0` 无 `[DONE]` → `kBadStream` |
| 超时 | 03 读空闲超时 → `NetErr::kTimeout` → `AiErr::kTimeout`；06 首增量超时独立 |
| 取消 | `cancel(llm)` → `close_conn`；结案后不再投事件 |
| 回归 | 既有测试零破坏；mock 装配路径行为不变 |

---

## 9. 风险与预留

| 风险 | 等级 | 处置 |
|---|---|---|
| 03 的 HTTP 从“二期”提前到“一期”，范围变大 | 中 | P1 独立验收纯函数；状态机分 `Connection: close` 与 keep-alive 两步 |
| S3-B 的 mock/测试改造成本（5 个测试文件） | 中 | 03 `--mock` + 06 事件注入；预算 P3.4 |
| 401 从 `kBroken` 变 `kRejected` | 低 | 属于语义修正；更新 `test_llm_http_mech` 断言与文档 |
| 长 SSE 被读超时误杀 | 低 | 03 只设“读空闲”30s，不设总时长；06 首增量 20s 独立 |
| keep-alive 状态机复杂 | 中 | 先单发 `Connection: close`，keep-alive 同状态机第二步 |
| 02 RPC 阻塞 06 inbox | 中 | `send_http` 本地入队即返；客户端桩不等 TCP/回包 |
| `NetErr` 与 `AiErr` 双错误码空间 | 低 | 明确映射表（第 3.4 节），03 不依赖 AI 错误码 |

**预留（不在本计划）**：连接池/多路复用、`Idempotency-Key` + M2 重试策略、HTTP/2、`retry-after` 驱动的退避、`206` 头进 06（如需 `retry-after`）、TLS。

---

## 附录 A · 决策记录

| 日期 | 决策 | 结果 |
|---|---|---|
| 2026-12-02 | HTTP 传输归属 | 连接/传输帧归 03；报文语义归 06（用户确认） |
| 2026-12-02 | 03 落地节奏 | 先落 03，再迁移 06（用户确认） |
| 2026-12-02 | 06 专用 IO 线程 | 仅临时，03 落地即删（用户确认） |
| 2026-12-02 | HTTP 门面 | `connect(kHttpStream)` + `send_http`；Up 前允许 pending（用户确认） |
| 2026-12-02 | 响应结束事件 | `206 HttpHead` + `207 TextEnd`；203 所有断连照发（用户确认） |
| 2026-12-02 | 06 端口 | 退役 `LlmTransport`；06 直接消费 03 事件（用户确认） |
| 2026-12-02 | `model` 注入 | 归 06 的 `encode_llm_request`（用户确认） |
| 2026-12-02 | 重试语义 | 03 不重放；06/M2 决定（用户确认） |
| 2026-12-02 | 超时分工 | 03 读空闲 + 06 首增量/任务；`NetErr→AiErr`（用户确认） |
| 2026-12-02 | P0.2 删除范围 | 改为只增不删：`LlmTransport` 三件套推迟到 P3 一并退役（用户确认） |
| 2026-12-03 | P3/P4 落地 | 06 直连 200/203/206/207；`LlmTransport`/`llm_http.cc`/506/507 退役；03 新增客户端桩 + `doll-net` + hub `role=net`；mock e2e 与「本地 mock SSE 服务端 + 03 真 HTTP」五进程链路通过 |
| 2026-12-03 | 真 LLM 联调 | DeepSeek（`api.deepseek.com` + `deepseek-chat`）经当时的 Python 本地 TLS 反代（已删除；现行 Caddy 反代见 `tools/caddy/`）跑通单轮：真 ASR 46ms、LLM 首 token ~170ms、整链 ~18.7s；`e2e_dialog_real` 与全量 320 测通过。真回复偏长时需调大 `--capture-gap-ms`，并等 TTS 队列排空 |
