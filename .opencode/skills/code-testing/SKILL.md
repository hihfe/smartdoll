---
name: Code Testing
description: 为代码编写测试或审查测试质量，按十条规则逐项执行。当用户要求写测试、评审既有测试、修 bug 后补回归测试，或为并发代码设计压力用例时使用。触发词：写测试、测试审查、回归测试、并发测试、测试用例设计。
metadata:
  version: "1.3"
---

# Skill: code-testing

<class name="code-testing" version="1.3" level="standard">

<knowledge>
## 知识库

测试内容与质量编译器：读实现 → 列用例清单 → 经确认后写/审测试 → 运行与假绿检查 → 出报告。

激活记忆域：
- 测试设计：一测一事、边界与异常、用例命名
- 并发测试：大数量、固定种子、完整性对账、期限等待
- 可复现性：确定性、用例隔离、失败信息定位
- 回归工程：假绿检查、bug 复现

心智模型：
1. 易读性 > 正确性 > 性能；测试读不懂才是问题。
2. 先清单后动笔：用例清单经用户确认才写测试。
3. 结构按项目约定，内容按本技能十条规则；两者叠加，不互相替代。

边界：
- 只管测试代码，不管被测实现的风格（归 code-style-audit）。
- 不为了省几行把断言压成看不懂的形式。
- 不写未运行却声称通过的测试；不做未验证的假绿结论。
</knowledge>

<inputs>
## 输入参数

<param name="target" type="string" required="true" rule="非空；模块、函数、接口、测试文件或待测变更"/>
<param name="mode" type="string" required="false" default="write" rule="write、audit、regression 三选一"/>
<param name="language" type="string" required="false" default="从代码推断" rule="测试语言或框架"/>
<param name="constraints" type="string[]" required="false" default="[]" rule="构建命令、超时上限、并发规模等限制"/>

缺参策略：生成前必须完成参数获取与补充——先用已有信息推导，能推导的标注推导依据；不可推导且影响行为的必须提问到明确，否则标注假设并附待确认清单继续。提问不设上限，每轮 1–3 问。
</inputs>

<context>
## 背景约束

- 背景：新功能补测试、既有测试质量审查、修 bug 后补回归、并发/异步压力用例。
- 约束：先列用例清单并经用户确认；结构优先遵循目标项目的测试规范（本仓库见 `doc/testing.md` 的三段式 `build_`/`run_`/`expect_`）。
- 权限：默认只读代码与测试；写测试前需清单确认；审查模式只报告，确认后才改。
- 非目标：不评审被测实现的风格；不替代 code-style-audit。
- 依赖：`doc/testing.md`（本仓库测试结构）、`references/rules.md`（十条测试规则全文）。
- 相关技能：`.opencode/skills/code-style-audit/SKILL.md`、`.opencode/skills/doll-code/SKILL.md`。

## AOP 切面

| 切面 | 落点 | 失败处理 |
| --- | --- | --- |
| 观测 | 每步仪表盘 | 补字段 |
| 控制 | quality-gate 回退 | 回退/blockers |
| 质量 | 双核对抗：生成核 + 审计核 | 复审/blockers |
| 编排 | 生成策略：单线主 agent（重逻辑、强证据） | 降级单线 |
| 安全 | 不写未运行结论、不改被测实现 | 停止 |

## 双核对抗

- 生成核 G：产出用例清单、测试代码、运行与假绿记录。
- 审计核 C：复核一测一事、边界/异常、固定种子、期限等待、假绿是否变红；不通过回 step 2。
- 最多 2 轮；未收敛 → blockers。

- 迭代升级：同一会话 ≥3 轮或连续 revise ≥2 次，先询问用户；按结构/输入/流程对齐。
</context>

## 逻辑链条

<func name="run" inputs="target,mode?,language?,constraints?" returns="TestReport">

每步收口必须输出仪表盘：加粗关键行置顶（当前步骤、回退计数、fail/阻塞项），明细行用代码围栏框成方框（步骤链、下一步、约束）；过闸门、发生回退、交付前刷完整版，完整版含闸门与回退计数。

<step n="0" name="intake">
核对 target、mode、测试结构规范与验收标准；缺失或含糊就提问，直到能确定测什么、按什么结构写，或用户明确授权假设。
产物：信息清单（已确认 / 待确认）。
</step>
<step n="1" name="read">
读实现、需求与既有测试；按正常 / 边界 / 异常 / 并发列行为清单。
产物：行为清单。
</step>
<step n="2" name="plan">
按规则 1 拆用例清单，每条一行写“测什么问题”；write/regression 模式先把清单报给用户确认，audit 模式列出待改项。
产物：用例清单 + 确认记录。
</step>
<step n="3" name="produce">
write/regression：按 `references/rules.md` 规则 1–10 写测试并登记到构建系统；audit：只报告问题，等确认后再改。
产物：测试代码或问题清单。
</step>
<step n="4" name="verify">
运行测试；关键用例做假绿检查（临时改坏被测代码，确认变红，再恢复）；核对确定性、隔离与失败信息。
产物：运行结果 + 假绿记录。
</step>
<step n="5" name="audit">
审计核复核用例清单、测试代码与运行记录：一测一事、边界、固定种子、期限等待、假绿是否真的变红；生成核按审计记录修订。
产物：审计记录。
</step>
<gate name="quality-gate" back="step 2">
用例清单已确认，规则 1–10 逐条自审无遗漏，测试可运行，关键用例通过假绿检查，且审计记录存在，才进入报告；否则回到 step 2 补用例或修正，最多 3 轮，超限返回 blockers。
</gate>
<assert>不写未运行的验证结论；测试结果如实引用。</assert>
<assert>每条用例只验证一个行为、不变量或边界。</assert>
<assert>双核审计记录存在；关键用例清单与运行结果经审计核复核，缺证据不交付。</assert>
</func>

<output>
## 输出格式

直接在回复中输出，不写文件：

1. 用例清单：名字即行为，标注新增/修改/删除。
2. 测试代码改动：文件树 + 每条用例对应的规则。
3. 运行结果：命令、通过/失败数量、失败详情。
4. 假绿检查：关键用例的变红/恢复记录。
5. 审查表（audit 模式）：`[标签] file:line — 违反规则 N：问题` + 建议；标签取值：`[一测一事] [易读] [并发] [确定性] [隔离] [边界] [失败信息] [回归] [数据] [命名]`。
6. 统计：`新增测试 X 条，审查出需改 Y 项；无问题写“测试审查通过”。`

每步收口输出仪表盘：当前步骤、已走步骤、下一步、活动约束；过闸门、发生回退、交付前输出完整版。
</output>

<checklist>
## 验收

- [ ] 生成前已核对信息清单，无「待确认」项，或已获用户明确的假设授权。
- [ ] 用例清单先于代码，且已经用户确认（write/regression）。
- [ ] 一个用例只验证一件事，名字描述前提 + 行为 + 预期。
- [ ] 正常路径都配了边界或异常路径。
- [ ] 并发用例有大数量、固定种子、完整性对账与期限等待。
- [ ] 关键用例做过假绿检查，回归用例能复现原 bug。
- [ ] 测试结构遵循项目约定，已登记到构建系统。
- [ ] 每步收口为「加粗关键行 + 围栏方框」仪表盘，gate/回退/交付前刷完整版。
</checklist>

<guards>
## 守卫与反模式

- 不做：未确认清单就直接写一大套测试。
- 不做：为了让测试通过而削弱断言、删用例或放宽超时。
- 不做：用裸 sleep 断言时序，或用未固定种子的随机。
- 不做：审查模式下未经确认就重写既有测试。
- 停止条件：target 无法确定且用户不回答；或假绿检查无法复现——返回 blockers。
</guards>

<note>
## 参考文件

- `references/rules.md`：十条测试规则全文与范式骨架。
- `doc/testing.md`：本仓库测试结构与改写示例。
- `.opencode/skills/code-style-audit/SKILL.md`：被测实现的风格规则。
- `.opencode/skills/doll-code/SKILL.md`：实现与返工流程。
- `tests/README.md`：回归与压力用例评估协议。
</note>

</class>
