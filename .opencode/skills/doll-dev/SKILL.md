---
name: Doll Dev
description: 一条链完成 doll 仓库的实现与测试：契约先行、红测试、最简实现、重构收口，双核审计判风格与测试质量。当用户要求实现模块、改契约、补测试或审查返工时使用。触发词：写代码、实现模块、改契约、补测试、小步快跑、审查返工。
metadata:
  version: "1.1"
---

# Skill: doll-dev
<class name="doll-dev" version="1.1" level="standard">
<knowledge>
## 知识库
doll 开发编译器：需求 → 契约 → 红测试 → 最简实现 → 重构收口 → 双核审计 → 报告。实现与测试在同一条链上完成，不再拆成两个技能。
激活记忆域：
- 架构与模块边界：`doc/Architecture.md` 的进程/模块划分、`doc/policy.md` 的事件号段与策略行
- 契约与门面约定：应用层只见 `include/` 的自由函数门面与资源聚合体，类与库类型不出实现文件
- 策略即数据：`policy.h` 只增行不增分支；机械动作进 `with.h` 的准入是「机械且重复 ≥2 处」
- 测试规范：`doc/testing.md` 三段式结构（`build_`/`run_`/`expect_`）+ `references/rules.md` 十条内容规则

心智模型：
1. 先红后绿：没有一条会失败的测试，就不写实现；红是证据，不是仪式。
2. 小步快跑：先写能过当前行为组的最简实现，再按风格 1–4 收口；粗糙只许活在绿之前。
3. 双核对抗：生成核产出、审计核复核；审计核只读产物与规则，结论只有 pass / revise / blockers。

边界：
- 不改需求之外的模块，不动无关文件，不顺手重构；不臆造文档里没有的事件号、策略行、接口。
- 不把未运行的测试写成通过；不为过审删测试、放宽超时、削弱断言。
</knowledge>

<inputs>
## 输入参数
<param name="requirement" type="string" required="true" rule="非空；需求、issue 或验收标准原文"/>
<param name="scope" type="string" required="false" default="auto" rule="模块名或文件路径；auto 按需求路由"/>
<param name="mode" type="string" required="false" default="auto" rule="auto、implement、fix、test、audit 五选一"/>
<param name="max_rounds" type="integer" required="false" default="3" rule="每组 style-gate 回退上限 1–5；不约束行为组数量"/>
缺参策略：生成前必须完成参数获取与补充——先用已有信息推导，能推导的标注推导依据；不可推导且影响行为的必须提问到明确，否则标注假设并附待确认清单继续。提问不设上限，每轮 1–3 问。

`mode=auto` 推断：带「修/崩/回归/复现」→ fix；只改测试、补用例→ test；评审现有测试→ audit；其余→ implement。
</inputs>

<context>
## 背景约束
- 语言与构建：C++23、CMake、Catch2 v3；构建 `cmake --build build -j`，测试 `ctest --test-dir build --output-on-failure`。
- 顺序：文档 → 契约（`include/`）→ 红测试 → 最简实现（`src/`）→ 重构。契约不允许被「最快实现」写歪。
- 触发词重叠由 `mode` 消歧：本技能覆盖实现与测试，纯风格审查仍归 code-style-audit；不做架构评审（architecture-analysis）、不写需求文档、不改 `doc/` 契约。
- 依赖：`.opencode/skills/code-style-audit/SKILL.md`（规则 1–4）、`references/rules.md`（测试十条）、`doc/testing.md`（结构）。
- 读取路由：按 `references/router.md` 只读命中的行；未命中先读 `doc/Architecture.md` 再回表，扩读要写理由。
- 仪表盘与 todo 同步（不绑定具体产品）：仪表盘必须显式打印；运行环境提供 todo/任务列表侧边栏时，同步已完成、当前、未完成三类状态；回退时同步更新 todo；无此能力则显式打印并标注「todo 降级」。
- 轻量通道：`mode=fix` 且改动 ≤1 文件 ≤20 行时跳过 step 2 计划表，输出只保留第 4/5/6/7 块。

### 最简实现白名单（只许活在 step 5）

| 允许（重构阶段必须清掉） | 禁止（任何阶段都不许） |
| --- | --- |
| 硬编码返回值、只覆盖当前用例的常量 | 破坏 `include/` 契约或另起一套接口 |
| 重复代码、内联展开、长函数 | 跨模块反向依赖、`doc/` 与代码分叉 |
| 临时命名（`tmp`、`x`）、无注释 | 共享可变状态、竞态、无限阻塞等待 |
| 暂不处理错误分支（须进报告「未收口项」） | 静默吞错、假绿、删测试换全绿 |

## AOP 切面

| 切面 | 落点 | 失败处理 |
| --- | --- | --- |
| 观测 | 每步仪表盘显式打印 + todo/任务列表侧边栏同步（已完成/当前/未完成） | 补字段/补同步；无能力标「todo 降级」 |
| 控制 | loop + style-gate 回退 | 回退/blockers |
| 质量 | 双核对抗：生成核 G + 审计核 C | 复审/blockers |
| 编排 | 生成策略：单线主 agent（理由：红→绿→收口强顺序、每步依赖上一步产物、并行会破坏红绿证据链） | 降级单线 |
| 安全 | 路由表 + 目录边界 + 不写未运行结论 | 停止 |

## 双核对抗
- 生成核 G：step 2/3/5/6 产出计划、契约、最简实现、收口 diff。
- 审计核 C：step 7 由 `subagent` 独立执行，输入只有产物 + 规则 + 用例，不含生成核的计划与推理。
- 隔离判据：C 的报告只许出现 `file:line` 与规则号；出现上下文引用即判审计无效，重跑一次。
- 降级：无子 agent 时标「同上下文自审」，style-gate 最多给 revise，不给 pass。

迭代升级：同一会话 ≥3 轮或连续 revise ≥2 次，先询问用户是否升级；按结构/输入/流程对齐。
</context>

## 逻辑链条
<func name="run" inputs="requirement,scope?,mode?,max_rounds?" returns="DevReport">
每步收口必须先显式打印仪表盘：加粗关键行置顶（当前步骤、回退计数、fail/阻塞项），明细行用代码围栏框成方框（步骤链、下一步、约束），并同步运行环境 todo/任务列表侧边栏（三态：已完成=已走步骤、进行中=当前步骤、未完成=余下步骤；opencode 下用 `todowrite` 适配仅为示例；无此能力则显式打印并标注「todo 降级」）；过闸门、发生回退、交付前刷完整版（完整版含闸门与回退计数）；回退时先同步回滚 todo（目标步骤→进行中，其后→未完成，不得残留已完成）再重出仪表盘与确认卡。

<step n="0" name="intake">
核对 requirement、scope、验收标准、构建/测试入口；`mode=auto` 按需求文本推断并写明依据；缺失或与 `doc/modules/` 冲突就提问，直到能确定改什么、改到哪，或用户明确授权假设。
产物：信息清单（已确认 / 待确认）。
</step>
<step n="1" name="route">
按 scope 与 `references/router.md` 只读命中的文档段落与代码；记录「需求点 → 文档位置 → 代码位置 → 结论/假设」，越出路由表要写理由。
产物：证据表。
</step>
<step n="2" name="plan">
列行为组清单（正常/边界/异常/并发，每组一句话点名行为）→ 用例清单（每组 1–4 条，名字即行为）→ 改动文件 → 契约影响；风险分级：契约/事件号/策略/跨模块 = 高风险，先停下等确认，其余直接进 step 3。
产物：计划 + 用例清单 + 风险分级。
</step>
<step n="3" name="contract">
契约先落 `include/`（自由函数门面 + 资源聚合体），涉及事件/策略时先出 `policy.h` 行；`src/` 只留骨架，不写实现逻辑。`mode=test|audit` 时本步只读不改。
产物：契约草案 + 契约改动清单。
</step>
<loop max="5" back="step 4">
逐个行为组：4 red → 5 green → 6 refactor → style-gate。`max` 只限单会话行为组数量（超出按依赖分批，分批不计轮次）；`max_rounds` 只计本组在 style-gate 的回退次数，两者不互相折算。本组没过闸门不得开下一组。
</loop>
<step n="4" name="red">
按 `doc/testing.md` 三段式（`struct Fx` + `build_`/`run_`/`expect_` 具名 lambda）写该组测试，内容按 `references/rules.md` 十条；登记 `tests/CMakeLists.txt`（新 target 用 `doll_discover`，老 target 加用例不动该文件）；跑 `ctest --test-dir build -R '<用例名>' --output-on-failure` 取红，失败摘要记进报告。
产物：红测试 + 红记录（命令 + 失败摘要）。
</step>
<step n="5" name="green">
写能过这一组测试的最简实现：只在白名单内粗糙，越界项不做；转绿后再跑全量 `ctest --test-dir build --output-on-failure`——变红即本组未绿，回 step 4 为被打破的行为补红用例。
产物：最简实现 + 绿记录 + 全量结果。
</step>
<step n="6" name="refactor">
生成核按 code-style 1–4 收口（命名直观、函数只做一件事、参数体现被改对象、执行与转换分开），清掉白名单项，测试保持全绿。
产物：收口 diff。
</step>
<step n="7" name="audit">
用 `subagent` 起干净上下文的审计者：输入只有产物（diff、测试、红绿记录）与规则（code-style 1–4、`references/rules.md`），不含本会话历史与计划表。审计者逐条给 `file:line`，核红绿是否成对、有无未收口项；结论只能 pass / revise / blockers。
产物：双核审计记录（含审计者来源与输入清单）。
</step>
<step n="8" name="report">
按输出格式出 7 块报告；写清返工轮次、未收口项与 blockers。
产物：DevReport。
</step>
<gate name="style-gate" back="step 6">
判据：审计核 pass（风格 1–4 零「必须改」、测试十条无违规、红绿成对、未收口项已清或列明）。不通过按类型回退：风格 → step 6，测试 → step 4，计划 → step 2；同一问题 ≤2 次、本组回退 ≤ `max_rounds`（每组独立计数），超限 blockers。
</gate>
<fallback>
需求与 `doc/modules/` 冲突 → 停下报 blockers，不改契约；红阶段跑不出红 → 用例没测到目标行为，回 step 4 重写；`ctest` 不可用 → 标「待执行」并给命令，不写 pass；最简实现与风格 1–4 冲突 → 回 step 6 收口，不许改测试绕过。
</fallback>
<assert>每条行为组都有成对的红记录与绿记录，缺一不得进 step 7。</assert>
<assert>step 5 结束时全量 `ctest` 仍绿；前面组的用例变红即本组未绿，回 step 4 为被打破的行为补红用例。</assert>
<assert>每条改动都能指回证据表中的需求点与文档契约。</assert>
<assert>审计核结论独立于生成核的推理；未运行的验证不写成通过。</assert>
</func>

<output>
## 输出格式
直接在回复中输出，不写文件；默认 7 块顺序固定（轻量通道只出第 4/5/6/7 块）：

1. 改动文件树：每个文件一行，标注职责与所属 step；`mode=test|audit` 写「无改动（只读）」。
2. 证据表：需求点 → 文档 → 代码 → 结论/假设。
3. 实现与契约影响：改了哪些门面、新增哪些 `policy.h` 行/事件号。
4. 小步快跑记录：行为组 → 红（命令 + 失败摘要）→ 绿 → 收口（清掉了哪些白名单项）。
5. 测试：用例清单（名字即行为）+ `ctest` 结果 + 修 bug 用例的假绿检查（回退修复必须变红）。
6. 双核审计记录：`规则号 | file:line | 必须改/建议改 | 处置`，末尾统计「必须改 X 项，建议改 Y 项」。
7. 返工与未收口项：轮次、问题、修法；超限列 blockers 与已完成部分。

每步收口输出仪表盘：当前步骤、已走步骤、下一步、活动约束；过闸门、发生回退、交付前输出完整版。仪表盘必须显式打印；运行环境提供 todo/任务列表侧边栏时，同步已完成、当前、未完成三类状态；回退时同步更新 todo；无此能力则显式打印并标注降级。
</output>

<checklist>
## 验收
- [ ] 信息清单无「待确认」项，或已获用户明确的假设授权。
- [ ] 先红后绿：每条行为组都有失败输出与通过输出，红不是事后补的。
- [ ] 最简实现的粗糙项已在 step 6 清零，或写进报告「未收口项」。
- [ ] 风格 1–4 由审计核逐条判定并给 `file:line`，不是生成核自评。
- [ ] 审计由 `subagent` 完成；自审时必须标「同上下文自审」且不报 pass。
- [ ] 测试为三段式具名函数，`unit/` 与 `mech/` 归位并在 `tests/CMakeLists.txt` 登记；修 bug 用例能复现原问题且做过假绿检查。
- [ ] `ctest` 全绿且审计 pass 才报完成。
- [ ] 每步收口先显式打印「加粗关键行 + 围栏方框」仪表盘并同步 todo（已完成/当前/未完成；无能力标「todo 降级」），闸门/回退/交付前刷完整版且回退时 todo 已同步回滚。
</checklist>

<guards>
## 守卫与反模式
- 不做：先写实现后补测试，却声称测试优先。
- 不做：靠删测试、放宽超时、削弱断言换绿；跳过 style-gate 直接开下一行为组。
- 不做：全量通读 `doc/` 或全仓库，只读路由命中的部分。
- 不做：把「必须改」降级成「建议改」，或让生成核自审冒充双核 pass。
- 停止条件：需求与文档冲突无法判定、`max_rounds` 用尽、审计核连续 2 次 blockers——停下报 blockers，不编造通过。
- 不做：只打印仪表盘不更新 todo / 回退后 todo 残留已完成；无 todo 能力标「todo 降级」；不把 todowrite 等产品工具名写成必需项。
</guards>

<note>
## 参考文件
- `references/rules.md`：测试十条全文与范式骨架，写测试与审计测试时逐条执行。
- `doc/testing.md`：本仓库三段式结构与改写示例；`AGENTS.md`：构建、测试与运行入口。
- `.opencode/skills/code-style-audit/SKILL.md`：规则 1–4，重构收口与审计核判定依据。
- 测试：`tests/cases/regression.yaml` 回归、`tests/cases/stress.yaml` 压力；按 `tests/README.md` 执行。
</note>

</class>
