# 云端 ASR/TTS 接入计划（阿里云 NLS · 句级 HTTP · 端侧回退）

> 状态：**搁置 · 2026-12-11**——需求改为「语音纯本地、意图本地拦截」，见
> [plan-local-kws-intent.md](plan-local-kws-intent.md)。本文件保留备查，不再作为实施依据。
> 草案 v0.1 · 2026-12-06
> 背景：i.MX6ULL 板上实测端侧 sherpa 无法满足 T3.3（ASR RTF 3.17、TTS 首块 66.8s），见
> [plan-asr-tts-lite.md](plan-asr-tts-lite.md) §0.2。本计划把 ASR/TTS 迁到云端，端侧保留降级。
> 约束变更：放弃「ASR/TTS 必须全离线」（用户已确认），隐私/合规代价见 D8。

---

## 0. 摘要

1. **形态**：端侧只做采集/播放/VAD 切句；每句 PCM 经 03 HTTP 上传阿里云 NLS 做识别；
   LLM 回复按句请求 NLS 语音合成，取回 PCM 后走现有 02 数据面播放。
2. **不改 06 契约**：云端能力实现为 `AsrEngine`/`TtsEngine` 的另一种实现，`include/ai.h`
   只增装配类型与工厂；现有 sherpa 引擎保留为断网/超时降级。
3. **TLS 外挂**：板端独立 `stunnel4` 进程终结 HTTPS，03 仍只说明文（与仓库既有分层一致）。
4. **凭据**：设备上放 RAM 子账号 AK/SK（仅 NLS 权限），06 内用 HMAC-SHA1 换 24h token，
   到期前 5 分钟刷新；凭据只走环境变量/本地配置，不入库。
5. **预估**：约 4~5 人日（不含阿里云账号开通与真机联调等待）。

---

## 1. 已定决策

| # | 决策点 | 选择 | 依据 | 代价 | 影响面 |
|---|---|---|---|---|---|
| D1 | 离线约束 | **允许上云 + 端侧回退** | 板端算力实测不达标（RTF 3.17 / TTS 66.8s） | 语音出设备 | 需求层面 |
| D2 | 供应商 | **阿里云 NLS**（一句话识别 REST + 语音合成 REST） | 句级 HTTP 原生支持；ASR 收 `pcm/16k`、TTS 可出 `pcm`，与 06 现有 PCM 规格零转换 | 按量计费；厂商锁定 | 06 引擎实现 |
| D3 | 接口形态 | **句级 HTTP**（第一期） | 复用 03 HTTP 客户端，改动最小；流式 WS 留二期 | 比流式多约 0.3~0.6s | 03/06 |
| D4 | TLS 承载 | **板端独立 stunnel4**，03 说明文到 `127.0.0.1` | 保持「TLS 归本地反代」的既有分层；03 不引 OpenSSL | 多一个常驻进程 + 配置 | 部署 |
| D5 | 凭据方式 | **AK/SK 自动换 token**（RAM 子账号，最小权限） | token 24h 过期，无人值守必须自动刷新 | 设备上有密钥，需保护 | 06 鉴权模块 |
| D6 | 回退策略 | `auto` 模式：云端优先，超时/网络错切 sherpa；**sherpa 懒加载** | 端侧双引擎常驻会让启动仍等 107s、RSS 已 179MB | 首次回退慢（一次性） | 06 装配 |
| D7 | 超时预算 | 云端单请求 3s（可配 `DOLL_CLOUD_TIMEOUT_MS`） | 云端正常 0.1~0.8s，3s 足够判死 | 抖动时多等 3s 再降级 | 06 |
| D8 | 隐私/合规 | 产品侧告知 + 监护人同意；不做声纹/身份留存 | 儿童语音出设备是固有风险 | 合规成本 | 产品 |
| D9 | 配置注入 | `--asr-mode cloud\|local\|auto`、`--tts-mode …`、`--cloud-*`；env 兜底 | 与 `--asr-dir`/`DOLL_LLM_*` 风格一致 | 无 | 装配 |

---

## 2. 架构与依赖

### 2.1 依赖图

```text
05 采集 ──► M2 编排 ──► 06 前端（normalize / VAD / 切句，现有）
                          │  整句 PCM（16k/mono/16bit，≤8s/256KB）
                          ▼
                   CloudAsrEngine（实现 AsrEngine::decode）
                          │ 同步等待（代跑线程）
                          ▼
                   CloudWaiter ──02 RPC──► 03 HTTP 客户端（kHttpStream）
                                               │ 明文
                                               ▼
                                          stunnel4（板端，TLS 终结）
                                               │ HTTPS
                                               ▼
                                     nls-gateway-cn-shanghai.aliyuncs.com
                                               ▲
                   CloudTtsEngine ──同上──► 03 ──┘   （TTS 返回裸 PCM）
                          │ 语义：文本 → PCM 块
                          ▼
                   现有 TTS 出口归一化 / period 重切块 → 02 数据面 → 05 播放

回退：with_fallback(cloud, sherpa, timeout) —— 云端超时/断连 → 端侧 sherpa（懒加载）
鉴权：nls_auth（AK/SK → HMAC-SHA1 签名 → CreateToken）──03──► nls-meta（stunnel 第二路）
```

分层不变：**M2 策略 → 06 契约/编排 → 引擎薄壳 → 03 传输 → 外部服务**；依赖单向。

### 2.2 关键机制：同步引擎缝 × 异步 03

`AsrEngine::decode()`/`TtsEngine::synthesize()` 是同步接口，跑在 01 线程池的代跑线程；
而 03 是「请求 + 事件回 06 inbox」的异步模型。桥接方式：

1. 引擎发起 03 请求前，把 `ConnId → Waiter{mutex, cv, head, body, done, err}` 登记到 06 的
   请求表（由 `ai::create` 持有）；
2. 06 的 inbox 消费者在 `on_ai_event` 里把 `kTypeNetHttpHead / kTypeNetText /
   kTypeNetTextEnd / kTypeNetDown` 按 `ConnId` 路由给对应 Waiter；
3. 代跑线程在 cv 上等待，超时/断连返回 `AiErr::kTimeout/kBroken`；
4. 连接复用：每引擎一条长连接，`kTypeNetDown` 后重建；请求间串行（同引擎任务已由账本串行）。

不变量：inbox 由事件循环线程独占消费，代跑线程只碰 Waiter（锁保护），无死锁路径。

### 2.3 数据流（一轮）

```text
ASR: 切句 → CloudAsrEngine.decode(pcm) → 03 POST /stream/v1/asr → JSON.result
TTS: M2 拼句 → CloudTtsEngine.synthesize(text) → 03 POST /stream/v1/tts → PCM 流 → 出块
回退: decode/synthesize 返回 kTimeout|kBroken → 同一调用内切 sherpa 重试一次
```

---

## 3. 接口与配置

### 3.1 阿里云请求（第一期只用这两个）

```text
# 一句话识别
POST http://127.0.0.1:18443/stream/v1/asr?appkey={appkey}&format=pcm&sample_rate=16000
     &enable_punctuation_prediction=true&enable_inverse_text_normalization=true
X-NLS-Token: {token}
Content-Type: application/octet-stream
Body: 16k/mono/16bit 裸 PCM（06 的整句缓冲）
Resp: {"task_id":"…","result":"你好我是小玩偶","status":20000000,"message":"SUCCESS"}

# 语音合成
POST http://127.0.0.1:18443/stream/v1/tts
Content-Type: application/json
Body: {"appkey":"…","token":"…","text":"你好","format":"pcm","sample_rate":16000,"voice":"xiaoyun"}
Resp: 成功 = 裸 PCM（Content-Type: audio/*）；失败 = JSON（按 Content-Type 区分并解析 status）
```

> 请求里的 `Host` 头需保留为 `nls-gateway-cn-shanghai.aliyuncs.com`（stunnel 只搬 TCP/终结 TLS）。
> 03 目前自动补 `Host`，需确认「06 显式给了就不覆盖」，否则在 03 增加一个显式 Host 透传开关（T0.2）。

### 3.2 配置项

| 项 | CLI | env | 默认 |
|---|---|---|---|
| 识别模式 | `--asr-mode cloud\|local\|auto` | `DOLL_ASR_MODE` | `auto` |
| 合成模式 | `--tts-mode cloud\|local\|auto` | `DOLL_TTS_MODE` | `auto` |
| ASR 地址 | `--cloud-asr-url` | `DOLL_CLOUD_ASR_URL` | `http://127.0.0.1:18443/stream/v1/asr` |
| TTS 地址 | `--cloud-tts-url` | `DOLL_CLOUD_TTS_URL` | `http://127.0.0.1:18443/stream/v1/tts` |
| token 地址 | `--cloud-meta-url` | `DOLL_CLOUD_META_URL` | `http://127.0.0.1:18444` |
| appkey | `--cloud-appkey` | `DOLL_NLS_APPKEY` | 空（缺失则 cloud 模式置死） |
| AK/SK | — | `DOLL_NLS_AK` / `DOLL_NLS_SK` | 空 |
| 单请求超时 | — | `DOLL_CLOUD_TIMEOUT_MS` | 3000 |
| 音色 | `--cloud-voice` | `DOLL_NLS_VOICE` | `xiaoyun` |

### 3.3 板端 stunnel（两路：ASR/TTS 与 token）

```ini
; /etc/stunnel/nls.conf
[nls-gateway]
client = yes
accept = 127.0.0.1:18443
connect = nls-gateway-cn-shanghai.aliyuncs.com:443
verifyChain = yes
CAfile = /etc/ssl/certs/ca-certificates.crt
checkHost = nls-gateway-cn-shanghai.aliyuncs.com

[nls-meta]
client = yes
accept = 127.0.0.1:18444
connect = nls-meta.cn-shanghai.aliyuncs.com:443
verifyChain = yes
CAfile = /etc/ssl/certs/ca-certificates.crt
checkHost = nls-meta.cn-shanghai.aliyuncs.com
```

### 3.4 `include/ai.h` 增量（只增不改）

```cpp
struct CloudAsrConfig {
    std::string url;          // 完整 URL（含 query）
    std::string appkey;
    std::string token_url;    // nls-meta 明文地址（换 token 用）
    std::string ak, sk;
    uint32_t    timeout_ms = 3000;
};
struct CloudTtsConfig {
    std::string url, appkey, token_url, ak, sk, voice;
    uint32_t    timeout_ms = 3000;
};

std::expected<std::shared_ptr<AsrEngine>, int32_t> make_cloud_asr(const CloudAsrConfig&,
                                                                  CloudTransport&);
std::expected<std::shared_ptr<TtsEngine>, int32_t> make_cloud_tts(const CloudTtsConfig&,
                                                                  CloudTransport&);
// CloudTransport 由 ai.cc 提供：request(url, headers, body, timeout) → {status, head, body}
```

---

## 4. 任务表

### P0 传输与鉴权底座（先立可测的纯函数与 03 能力）

| ID | 任务 | 文件 | 验收 |
|---|---|---|---|
| T0.1 | 03 二进制 body/响应单测 | `tests/unit/test_http*.cc` | 含 NUL 的请求体与响应体逐字节一致；Content-Length 正确 |
| T0.2 | Host 头可显式指定（如需） | `src/03-net/http.cc` | 06 给 Host 时不被覆盖；未给时行为不变 |
| T0.3 | NLS 签名与 token 解析 | `src/06-ai/nls_auth.cc` | 固定 AK/SK/时间戳的签名与官方示例一致（单测向量） |
| T0.4 | token 刷新策略 | 同上 | 启动即取；到期前 5 分钟刷新；失败重试退避，cloud 模式置死、auto 模式降级 |

### P1 云端引擎 + 回退（核心）

| ID | 任务 | 文件 | 验收 |
|---|---|---|---|
| T1.1 | CloudWaiter（ConnId → cv 路由） | `src/06-ai/ai.cc`（内部） | 与 03 事件联调；超时/断连返回 AiErr；无泄漏 |
| T1.2 | CloudAsrEngine | `src/06-ai/cloud_asr.cc` | PCM 上传、JSON 解析、`status==20000000` 判定；错码映射 AiErr |
| T1.3 | CloudTtsEngine | `src/06-ai/cloud_tts.cc` | 按句合成、PCM 流 → 现有出口重切块；JSON 错误识别 |
| T1.4 | 回退装饰器 + 懒加载 | `src/06-ai/fallback.cc` | 云端失败/超时切 sherpa 一次；sherpa 首次回退才加载 |
| T1.5 | 装配与配置 | `tools/apps/ai_main.cc`、`ai_options.*` | `cloud/local/auto` 三模式；缺 appkey/AK 时明确报错 |

### P2 测试

| ID | 任务 | 文件 | 验收 |
|---|---|---|---|
| T2.1 | 假 NLS 服务 | `tools/fake_nls_server.py`（新增） | 返回固定 JSON/PCM，可注入延迟与错误 |
| T2.2 | 云端 e2e（无外网） | `tests/e2e/` 新增脚本 | 全链跑通：ASR→LLM mock→TTS→reply.wav；断开启回退流程可测 |
| T2.3 | 单元测试 | `tests/unit/`、`tests/mech/` | 签名向量、JSON、回退、超时、双模式装配 |

### P3 板端部署与实测

| ID | 任务 | 验收 |
|---|---|---|
| T3.1 | 板端安装 stunnel4 + 配置 + 开机自启 | 两路 `openssl s_client` 通；stunnel 日志无证书错 |
| T3.2 | 真机联调 | 一句话识别正确；TTS 出 PCM |
| T3.3 | T3.3 指标复测 | ASR 往返 ≤1s、TTS 首块 ≤1.5s、说完→首播 ≤5s、`doll-ai` RSS 下降（不再常驻 sherpa） |
| T3.4 | 回退演练 | `systemctl stop stunnel4` → ≥1 句走 sherpa，进程不崩；恢复后回云端 |

### P4 文档

| ID | 任务 | 文件 |
|---|---|---|
| T4.1 | 模块文档补云端引擎与回退语义 | `doc/modules/06-ai.md` |
| T4.2 | 选型表补阿里云 NLS、stunnel | `doc/tech-stack.md` |
| T4.3 | 运行/部署片段 | `README.md`、`vendor/` 或新 `doc/cloud-nls.md` |
| T4.4 | 本计划状态与实测回填 | 本文件 §7 |

---

## 5. 文件改动清单

| 文件 | 类型 | 说明 |
|---|---|---|
| `include/ai.h` | 改（只增） | CloudAsr/TtsConfig、工厂、CloudTransport |
| `src/06-ai/cloud_asr.cc` / `cloud_tts.cc` / `nls_auth.cc` / `fallback.cc` | 新增 | 云端引擎、鉴权、回退 |
| `src/06-ai/ai.cc` | 改 | CloudWaiter 路由 + 装配（cloud/local/auto） |
| `src/03-net/http.cc` | 可能改 | Host 显式透传（T0.2 结论决定） |
| `tools/apps/ai_main.cc`、`ai_options.*` | 改 | CLI/env 配置 |
| `tools/apps/asr_bench.cc`、`tools/bench_sherpa.sh` | 改 | 支持云端引擎同尺测量 |
| `tools/fake_nls_server.py` | 新增 | 离线联调 |
| `tests/unit/*`、`tests/mech/*`、`tests/e2e/*` | 新增/改 | 签名、JSON、回退、e2e |
| 板端 `/etc/stunnel/nls.conf` | 新增（部署件） | 不入库，文档给模板 |
| `doc/...`、`README.md` | 改 | 见 P4 |

---

## 6. 风险与回退

| 风险 | 触发信号 | 回退/处置 |
|---|---|---|
| 板载 WiFi 抖动（本次传模型每 ~40MB 断一次） | 云端请求超时率升高 | 3s 超时切 sherpa；建议实测交互小包丢包率；必要时换有线/换 AP |
| token 刷新失败（AK/SK 错/被禁用） | 401 / CreateToken 非 200 | cloud 模式置死并告警；auto 模式降级 sherpa |
| 供应商限流/欠费 | 429/403 | 退避 + 降级；运维侧配额告警 |
| Host/SNI 不匹配导致 4xx | 首次联调 404/400 | T0.2 显式 Host；stunnel `checkHost` |
| 儿童语音出设备（合规） | 产品审查 | D8 告知与同意；最小化上传（只传整句、不存） |
| AK/SK 泄露 | 设备被拆/固件被读 | RAM 子账号仅 NLS 权限；可随时轮换；长期考虑厂商 STS 临时凭证 |
| 云端不可用 | 大面积超时 | 端侧 sherpa 兜底（慢但可用），产品提示"网络不佳" |

---

## 7. 里程碑与验收

| 里程碑 | 内容 | 出口条件 |
|---|---|---|
| M0 | P0 完成 | 03 二进制与 Host 用例绿；签名单测通过 |
| M1 | P1 完成 | fake 服务下 cloud/local/auto 三模式跑通 |
| M2 | P2 完成 | 无外网 e2e 绿（含断连回退） |
| M3 | P3 完成 | 板上 T3.3：ASR ≤1s、TTS 首块 ≤1.5s、全链 ≤5s、回退演练通过 |
| M4 | P4 完成 | 文档与配置一致，可交付 |

**板上实测回填（待 P3 后更新）**：

| 指标 | 端侧（已测） | 云端（待测） |
|---|---|---|
| ASR | RTF 3.17（7.2s/句） | — |
| TTS 首块 | 66.8s | — |
| 说完→首播 | 不达标 | — |
| `doll-ai` RSS | 179MB（双引擎常驻） | —（云端模式不常驻 sherpa） |

---

## 8. 待确认

1. **Region/endpoint**：默认 `cn-shanghai`；若账号在其它 region，需改 token 与 gateway 域名（配置项已留）。
2. **音色**：默认 `xiaoyun`；儿童向可换更活泼音色，需在阿里云控制台试听后定。
3. **计费**：一句话识别按次、TTS 按字符；上线前用月活估算配额与预算。
4. **是否二期上流式 WS**：本计划按句级 HTTP 验收；若首响仍不达标，再立流式计划（03 增 WS/二进制双向流）。
