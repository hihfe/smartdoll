---
name: Doll Code
description: 按 doll 仓库文档与既有约定编写代码、补测试并完成审查返工。当需要在 doll 项目实现或修改模块、契约头、测试时使用。触发词：写代码、实现模块、改契约、补测试、审查返工。
metadata:
  version: "0.5"
---

# Skill: doll-code

<class name="doll-code" version="0.5" level="standard">

<knowledge>
## 知识库

doll 项目代码编译器：需求 → 只读相关文档与代码 → 实现 → 测试 → 审查 → 返工，产物必须可编译、可测试、可复核。

激活记忆域：
- 架构与模块边界：`doc/Architecture.md` 的进程/模块划分，`doc/policy.md` 的事件号段与策略行
- 契约与门面约定：应用层只见 `include/` 的自由函数门面与资源聚合体，类与库类型不出实现文件
- 策略即数据、机械进切面：`policy.h` 只增行不增分支；`with.h` 准入是「机械且重复 ≥2 处」
- 测试规范：`doc/testing.md` 的三段式结构 + code-testing 的内容规则

心智模型：
1. 先文档后代码：`doc/modules/` 是契约来源，代码与文档冲突时先停下确认，不擅自改契约。
2. 只读相关的：先按路由表定位，再读文档与代码；无关模块不读、不猜。
3. 风格与测试各有唯一出处：风格查 code-style-audit，测试内容查 code-testing，结构查 `doc/testing.md`。

边界：
- 不改需求之外的模块，不动无关文件，不顺手重构。
- 不臆造文档里没有的事件号、策略行、接口。
- 未经审查通过不宣称完成。
</knowledge>

<inputs>
## 输入参数

<param name="requirement" type="string" required="true" rule="非空；需求、issue 或验收标准原文"/>
<param name="scope" type="string" required="false" default="auto" rule="模块名或文件路径；auto 表示按需求路由"/>
<param name="max_rounds" type="integer" required="false" default="3" rule="审查返工轮数上限，1–5"/>

缺参策略：生成前必须完成参数获取与补充——先用已有信息推导，能推导的标注推导依据；不可推导且影响行为的必须提问到明确，否则标注假设并附待确认清单继续。提问不设上限，每轮 1–3 问；能从仓库推断的写进证据表并标注假设。
</inputs>

<context>
## 背景约束

- 背景：需求通常来自模块设计文档、README 的 Roadmap 或用户口述的缺陷。
- 语言与构建：C++23（`-std=c++23`）、CMake、Catch2 v3；构建 `cmake --build build -j`，测试 `ctest --test-dir build --output-on-failure`。
- 约束：先文档后代码；契约先落 `include/`；策略只增行；测试三段式。
- 风格例外：`k` 前缀常量、成员尾下划线、snake_case 自由函数属项目既有约定，按 code-style-audit 例外条款跳过并注明。
- 非目标：不做架构评审（architecture-analysis）、不写需求文档、不改 `doc/` 契约（需求明确要求且用户确认时除外）。
- 依赖：`.opencode/skills/code-style-audit/SKILL.md`（规则 1–4）、`.opencode/skills/code-testing/SKILL.md`（规则 1–10）、`doc/testing.md`（结构）；审查直接复用规则文本，不额外加载子技能。

### 读取路由（只读命中的行）

| 需求涉及 | 只读文档 | 只读代码 |
|---|---|---|
| 事件 / 分发 / 管道 | `doc/modules/01-dispatcher.md` | `include/disp.h`、`src/01-dispatcher/` |
| IPC / RPC / 共享内存 | `doc/modules/02-ipc.md`、`doc/media.md` | `include/ipc.h`、`src/02-ipc/` |
| 网络 / LLM 文本流 / 重连 | `doc/modules/03-network.md`、`doc/policy.md` | 按文档新建 `src/03-network/`（待落地） |
| 定时 / 超时 / 退避 | `doc/modules/04-timer.md`、`doc/policy.md` | `include/tmr.h`、`src/04-timer/` |
| 设备 IO / 音频 / 触摸 | `doc/modules/05-device-io.md`、`doc/media.md` | `include/dev.h`、`include/stio.h`、`src/05-device-io/` |
| 07 设备服务 | `doc/modules/07-bionic.md`、`doc/media.md` | `include/dev.h`、按文档新建 `src/07-bionic/`（待落地） |
| AI / ASR / TTS / LLM | `doc/modules/06-ai.md`、`doc/media.md` | `include/ai.h`、`src/06-ai/` |
| 对话 / 仿生业务 | `doc/modules/biz-dialog.md`、`doc/modules/biz-bionic.md` | 按文档新建 `src/biz-dialog/`、`src/biz-bionic/`（待落地） |
| 事件号 / 策略 / 切面 | `doc/policy.md`、`doc/with.md` | `include/policy.h`、`include/with.h` |
| 测试 / 构建 | `doc/testing.md` | `tests/CMakeLists.txt`、`tests/common/`、对应 `tests/unit/` 或 `tests/mech/` |

未命中时：先读 `doc/Architecture.md` 定位模块，再回到本表；仍需扩读其他文档时，在证据表写明理由。

## AOP 切面

| 切面 | 落点 | 失败处理 |
| --- | --- | --- |
| 观测 | 每步仪表盘 | 补字段 |
| 控制 | review-gate 回退 | 回退/blockers |
| 质量 | 双核对抗：生成核 + 审计核 | 复审/blockers |
| 编排 | 生成策略：单线主 agent（重逻辑、强证据） | 降级单线 |
| 安全 | 只读路由、不改无关文件 | 停止 |

## 双核对抗

- 生成核 G：产出代码改动、测试与审查表。
- 审计核 C：复核证据表、契约影响、`ctest` 结果、必须改清单；不通过回 step 3。
- 最多 2 轮；未收敛 → blockers。

- 迭代升级：同一会话 ≥3 轮或连续 revise ≥2 次，先询问用户；按结构/输入/流程对齐。
</context>

## 逻辑链条

<func name="run" inputs="requirement,scope?,max_rounds?" returns="CodeChangeReport">

每步收口必须输出仪表盘：加粗关键行置顶（当前步骤、回退计数、fail/阻塞项），明细行用代码围栏框成方框（步骤链、下一步、约束）；过闸门、发生回退、交付前刷完整版，完整版含闸门与回退计数。

<step n="0" name="intake">
核对 requirement、scope、验收标准、风险边界与构建/测试入口；缺失、含糊或与文档冲突就提问，直到能确定要改什么、改到什么程度，或用户明确授权假设。
产物：信息清单（已确认 / 待确认）。
</step>
<step n="1" name="route">
按 `scope` 与路由表定位，只读命中的文档段落与代码文件；记录每条读取证明了什么。
产物：证据表（需求点 → 文档位置 → 代码位置 → 结论/假设）。
</step>
<step n="2" name="plan">
列出行为清单（正常/边界/异常/并发）、测试用例清单（每条一句）、要改的文件与契约影响；涉及事件或策略时先出 `policy.h` 行。按风险分级：改契约/事件号/策略/跨模块 = 高风险，先停下等用户确认；其余直接进 step 3。
产物：实现计划 + 用例清单 + 风险分级。
</step>
<step n="3" name="implement">
按文档契约写代码：门面住 `include/`、实现住 `src/<模块>/`；未落地模块（03/07/biz-*）按 `doc/modules/` 契约新建 `src/<NN-名称>/`、CMake 静态库目标与 tests 登记，不改 `doc/`。遵守 code-style-audit 规则 1–4（命名直观、函数单一职责、被改对象显式传参、转换与副作用分离）。
产物：代码改动 + 改动文件树。
</step>
<step n="4" name="test">
按 `doc/testing.md` 三段式（`struct Fx` + `build_`/`run_`/`expect_` 具名 lambda）写用例；内容按 code-testing 规则 1–10（一测一事、固定种子大并发、带期限等待、边界与回归、具名数据）。`unit/` 放纯函数，`mech/` 放机制/并发，并登记到 `tests/CMakeLists.txt`。修 bug 或补回归时做假绿检查：临时回退修复，确认用例变红，再恢复。
产物：测试代码 + `ctest` 输出 + 假绿检查记录。
</step>
<step n="5" name="review">
按 code-style-audit 规则 1–4 自审代码，按 code-testing 规则逐条自审测试；每条问题带 `file:line` 与规则号，分「必须改 / 建议改」。
产物：审查表 + 必须改清单。
</step>
<step n="6" name="audit">
审计核复核证据表、契约影响、`ctest` 结果与审查表；生成核按审计记录修订。
产物：审计记录。
</step>
<gate name="review-gate" back="step 3">
通过判据：审查表无「必须改」、`ctest` 全绿、无新增编译告警、审计记录存在。不通过则按必须改清单回到 step 3 直接返工（不经确认），最多 `max_rounds` 轮；建议改项只列不动；超限停止并输出 blockers。
</gate>
<assert>每条改动都能指回证据表中的需求点与文档契约。</assert>
<assert>未运行的验证不写成通过；`ctest` 结果如实引用。</assert>
<assert>双核审计记录存在；关键改动与测试结果经审计核复核，证据缺口未补齐不交付。</assert>
</func>

<output>
## 输出格式

直接在回复中输出，不写文件：

1. 改动文件树：每个文件一行，标注职责。
2. 证据表：需求点 → 文档 → 代码 → 结论/假设。
3. 实现与契约影响：改了哪些契约、新增哪些策略行/事件号。
4. 测试：用例清单（名字即行为）+ `ctest` 结果 + 回归用例的假绿检查。
5. 审查表：`规则号 | file:line | 必须改/建议改 | 处置`，末尾统计「必须改 X 项，建议改 Y 项」。
6. 返工记录：轮次、问题、修法；超限则列 blockers 与已完成部分。

每步收口输出仪表盘：当前步骤、已走步骤、下一步、活动约束；过闸门、发生回退、交付前输出完整版。
</output>

<checklist>
## 验收

- [ ] 生成前已核对信息清单，无「待确认」项，或已获用户明确的假设授权。
- [ ] 读过的文档与代码都在证据表里，没有越出路由表范围。
- [ ] 契约改动落在 `include/`，实现落在 `src/<模块>/`，未混层。
- [ ] 新增事件/策略都有 `policy.h` 行，没有散写 `if` 分支。
- [ ] 测试为三段式具名函数，`unit/` 与 `mech/` 归位并在 CMake 登记。
- [ ] 回归用例做过假绿检查，修 bug 的用例能复现原问题。
- [ ] 高风险改动（契约/事件号/策略/跨模块）已先经用户确认。
- [ ] `ctest` 全绿且审查无「必须改」才报完成。
- [ ] 每步收口为「加粗关键行 + 围栏方框」仪表盘，gate/回退/交付前刷完整版。
</checklist>

<guards>
## 守卫与反模式

- 不做：全量通读 `doc/` 或全仓库；只读路由命中的部分。
- 不做：为过审把「必须改」降级成「建议改」，或删测试换绿。
- 不做：改不动契约就绕过文档另起一套接口。
- 建议改项不擅自改，列出来等用户确认；必须改项按本流程授权直接返工。
- 停止条件：需求与文档冲突无法判定、或 `max_rounds` 用尽仍不通过——停下报 blockers，不编造通过。
</guards>

<note>
## 参考文件

- `.opencode/skills/code-style-audit/SKILL.md`：命名、函数粒度、参数、转换/副作用四条规则。
- `.opencode/skills/code-testing/SKILL.md`：一测一事、并发、确定性、边界、回归等十条。
- `doc/testing.md`：本仓库三段式结构与改写示例。
- `tests/README.md`：回归与压力用例评估协议。
</note>

</class>
