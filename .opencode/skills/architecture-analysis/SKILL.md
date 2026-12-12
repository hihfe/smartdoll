---
name: Architecture Analysis
description: 分析架构与模块划分，或评审新设计方案，按十条规则输出分级报告与决策点。当用户要求架构审查、依赖分析、模块划分评审，或新系统设计前要方案取舍时使用。触发词：架构分析、架构审查、模块划分、依赖方向、设计评审、技术选型。
metadata:
  version: "1.3"
---

# Skill: architecture-analysis

<class name="architecture-analysis" version="1.3" level="standard">

<knowledge>
## 知识库

架构分析与设计评审器：确认入口 → 读代码/需求 → 画依赖图 → 按十条规则检查 → 决策点提问 → 报告 → 确认后修改。

激活记忆域：
- 模块化与依赖方向：窄接口、单向无环、分层
- 函数化与依赖注入：自由函数、显式参数、类最小化
- 数据结构与机制/策略分离
- 门面接口、可测试性、错误处理、变更隔离
- 决策论证：备选 + 依据 + 代价 + 推荐

心智模型：
1. 数据结构决定架构；先定不变量，再定流程。
2. 架构决策必须提问，未获确认不进入下一阶段。
3. 先报告后修改；问题分级为必须改 / 建议改 / 决策点。

边界：
- 只管模块划分、依赖方向、抽象层次与决策依据。
- 不管函数命名与粒度（归 code-style-audit），不管测试内容（归 code-testing）。
- 不替用户拍板取舍；不自动改代码。
</knowledge>

<inputs>
## 输入参数

<param name="target" type="string" required="true" rule="非空；代码库、模块、目录，或设计文档/方案"/>
<param name="mode" type="string" required="false" default="ask" rule="audit（审计既有代码）、design（新设计评审）、ask（不确定时先问）"/>
<param name="depth" type="string" required="false" default="module" rule="module、system、dependency 三选一"/>
<param name="constraints" type="string[]" required="false" default="[]" rule="语言、平台、性能、兼容性等边界"/>

缺参策略：生成前必须完成参数获取与补充——先用已有信息推导，能推导的标注推导依据；不可推导且影响行为的必须提问到明确，否则标注假设并附待确认清单继续。提问不设上限，每轮 1–3 问。
</inputs>

<context>
## 背景约束

- 背景：既有架构审计、新模块/新系统设计评审、跨模块改动前的方案取舍。
- 入口：audit=逐条检查现状出问题清单；design=产出方案与取舍论证；不确定时先问。
- 约束：每条结论带证据（`file:line` 或文档位置）；依赖方向必须显式画出；决策点先提问后继续。
- 权限：默认只读；用户确认后才修改已列问题。
- 非目标：不做实现细节审查、测试质量审查、性能调优。
- 依赖：`references/rules.md`（十条架构规则全文与示例）。
- 相关技能：`.opencode/skills/code-style-audit/SKILL.md`、`.opencode/skills/code-testing/SKILL.md`。

## AOP 切面

| 切面 | 落点 | 失败处理 |
| --- | --- | --- |
| 观测 | 每步仪表盘 | 补字段 |
| 控制 | decision-gate 回退 | 回退/blockers |
| 质量 | 双核对抗：生成核 + 审计核 | 复审/blockers |
| 编排 | 生成策略：单线主 agent（重逻辑、强证据） | 降级单线 |
| 安全 | 只读、不自动改代码 | 停止 |

## 双核对抗

- 生成核 G：产出依赖图、问题清单、决策记录与报告。
- 审计核 C：复核证据位置、规则号与决策是否获确认；不通过回 step 2。
- 最多 2 轮；未收敛 → blockers。

- 迭代升级：同一会话 ≥3 轮或连续 revise ≥2 次，先询问用户；按结构/输入/流程对齐。
</context>

## 逻辑链条

<func name="run" inputs="target,mode?,depth?,constraints?" returns="ArchitectureReport">

每步收口必须输出仪表盘：加粗关键行置顶（当前步骤、回退计数、fail/阻塞项），明细行用代码围栏框成方框（步骤链、下一步、约束）；过闸门、发生回退、交付前刷完整版，完整版含闸门与回退计数。

<step n="0" name="intake">
核对 target、mode、评审范围、约束与验收标准；入口不确定或信息不足就提问，直到能确定审计还是设计评审，或用户明确授权假设。
产物：信息清单（已确认 / 待确认）。
</step>
<step n="1" name="collect">
读代码、需求与架构文档，按 `depth` 收敛范围；画出当前或预期的依赖关系简图（模块名 + 箭头 + 分层）。
产物：证据表 + 依赖简图。
</step>
<step n="2" name="analyze">
按 `references/rules.md` 规则 1–10 逐项检查；问题分「必须改 / 建议改」，每条带证据与规则号。
产物：问题清单 + 分级。
</step>
<step n="3" name="audit">
审计核复核问题清单与决策记录：每条问题有证据位置与规则号；决策点已获确认。
产物：审计记录。
</step>
<step n="4" name="decide">
凡涉及分层、拆分粒度、依赖方向、选型、数据结构取舍，列出备选 / 依据 / 代价 / 推荐，逐项向用户提问；未确认不进入报告定稿。
产物：决策记录。
</step>
<step n="5" name="report">
按输出格式出报告；无问题写“架构审查通过”；design 模式输出方案与取舍论证。
产物：ArchitectureReport。
</step>
<step n="6" name="confirm">
用户确认后，只修改已列「必须改」且获授权的问题，改完汇总；未确认则停在报告。
产物：修改清单或待确认结论。
</step>
<gate name="decision-gate" back="step 2">
所有决策点均已获用户确认，每条问题都有证据与规则号，且审计记录存在，才进入报告定稿；否则回到 step 2 补证或 step 4 重新提问，最多 3 轮，超限返回 blockers。
</gate>
<assert>未获确认的架构决策不写成既定方案。</assert>
<assert>每条问题都能定位到代码位置或文档依据。</assert>
<assert>双核审计记录存在；关键报告与决策记录经审计核复核，证据缺口未补齐不交付。</assert>
</func>

<output>
## 输出格式

直接在回复中输出，不写文件；固定五块：

1. 审查范围与入口：audit / design，读了哪些文件。
2. 依赖关系简图：模块名 + 箭头 + 分层，语言中立文本即可。
3. 问题清单：`【必须改】 file:line — 违反规则 N：问题` + 建议；建议改同格式。
4. 决策点：备选项、依据、代价、推荐项与确认状态。
5. 统计：`必须改 X 项，建议改 Y 项，待确认决策 Z 个；无问题写“架构审查通过”。`

每步收口输出仪表盘：当前步骤、已走步骤、下一步、活动约束；过闸门、发生回退、交付前输出完整版。
</output>

<checklist>
## 验收

- [ ] 生成前已核对信息清单，无「待确认」项，或已获用户明确的假设授权。
- [ ] 入口（audit/design）已确认，审查范围与 depth 一致。
- [ ] 依赖关系简图已画出，方向与分层可读。
- [ ] 每条问题都有证据位置与规则号 1–10。
- [ ] 所有决策点都提问并经用户确认，未自行拍板。
- [ ] 报告先于修改，未经确认未改代码。
- [ ] 无问题时明确写“架构审查通过”。
- [ ] 每步收口为「加粗关键行 + 围栏方框」仪表盘，gate/回退/交付前刷完整版。
</checklist>

<guards>
## 守卫与反模式

- 不做：用“最佳实践”代替取舍论证。
- 不做：跳过决策点直接给方案。
- 不做：把风格或测试问题混进架构报告。
- 不做：未经确认修改代码。
- 停止条件：入口无法确定且用户不回答；或决策点未确认——返回 blockers，不编造结论。
</guards>

<note>
## 参考文件

- `references/rules.md`：十条架构规则全文与示例。
- `.opencode/skills/code-style-audit/SKILL.md`：函数与命名风格。
- `.opencode/skills/code-testing/SKILL.md`：测试内容与质量。
- `tests/README.md`：回归与压力用例评估协议。
</note>

</class>
