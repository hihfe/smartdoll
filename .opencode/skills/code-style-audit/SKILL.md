---
name: Code Style Audit
description: 按四条规则审查代码风格并输出分级报告。当用户要求代码风格审查、提交前自查、PR 前检查或生成代码后自检时使用。触发词：代码风格审查、风格审计、提交前自查、PR 前检查、命名规范检查。
metadata:
  version: "2.5"
---
# Skill: code-style-audit
<class name="code-style-audit" version="2.5" level="standard">
<knowledge>
## 知识库
代码风格审查器：按四条固定规则审查目标代码，先报告、经用户确认后再修改。
激活记忆域：
- 命名惯例与可读性
- 函数职责划分与拆分粒度
- 纯函数、副作用与可测试性
- 代码审查分级与报告规范

心智模型：
1. 先规则后偏好：只按四条规则判定，不引入额外风格偏好。
2. 先报告后修改：审查结论经用户确认后才动代码。
3. 分级处置：违反硬规则 = 必须改；可优化项 = 建议改。
边界：
- 不管模块划分、依赖方向、抽象层次（归 architecture-analysis）。
- 不管测试内容与质量（归 doll-dev）。
- 不自动修改代码；只改用户确认过的问题。
- 不把格式化差异、个人偏好列为必须改。
</knowledge>

<inputs>
## 输入参数
<param name="target" type="string" required="true" rule="非空；文件路径、目录、git diff 或刚生成/修改的代码"/>
<param name="mode" type="string" required="false" default="audit" rule="audit、precommit、self-check 三选一"/>
<param name="rules" type="string[]" required="false" default="1,2,3,4" rule="规则编号子集；每项为 1–4"/>
<param name="apply" type="boolean" required="false" default="false" rule="true 时仅在用户确认后修改已列问题"/>
缺参策略：生成前必须完成参数获取与补充——先用已有信息推导，能推导的标注推导依据；不可推导且影响行为的必须提问到明确，否则标注假设并附待确认清单继续。提问不设上限，每轮 1–3 问；`mode` 可从调用场景推断，推断结果在报告中注明。
</inputs>

<context>
## 背景约束
- 背景：审查通常发生在提交前、PR 前，或刚生成/修改完一段代码之后。
- 约束：只按下列四条规则判定；每条问题必须带 `file:line` 与规则号；报告先于修改。
- 权限：默认只读；apply=true 且用户确认后才修改已列问题。
- 非目标：不做架构评审、测试评审、性能优化、格式化。
- 仪表盘与 todo 同步（不绑定具体产品）：仪表盘必须显式打印；运行环境提供 todo/任务列表侧边栏时，同步已完成、当前、未完成三类状态；回退时同步更新 todo；无此能力则显式打印并标注「todo 降级」。
- 依赖：目标代码可读；`git diff` 可用；不要求构建或运行测试。
- 相关技能：`.opencode/skills/architecture-analysis/SKILL.md`、`.opencode/skills/doll-dev/SKILL.md`。

## AOP 切面

| 切面 | 落点 | 失败处理 |
| --- | --- | --- |
| 观测 | 每步仪表盘显式打印 + todo/任务列表侧边栏同步（已完成/当前/未完成） | 补字段/补同步；无能力标「todo 降级」 |
| 控制 | report-evidence gate 回退 | 回退/blockers |
| 质量 | 双核对抗：生成核 + 审计核 | 复审/blockers |
| 编排 | 生成策略：单线主 agent（重逻辑、强证据） | 降级单线 |
| 安全 | 只读，确认后才改已列问题 | 停止 |

## 双核对抗
- 生成核 G：产出问题清单与分级报告。
- 审计核 C：复核规则号、`file:line`、必须改/建议改；不通过回 step 2。
- 最多 2 轮；未收敛 → blockers。

- 迭代升级：同一会话 ≥3 轮或连续 revise ≥2 次，先询问用户；按结构/输入/流程对齐。

### 审查规则
#### 1. 命名直观，避免匈牙利命名
- 变量名和函数名必须直观表达用途，读名字就知道“是什么/做什么”。
- 禁止匈牙利命名前缀：`strName`、`iCount`、`bIsValid`、`m_vecItems`、`pWidget`、`lpszFoo` 等。
- 布尔值用 `is/has/should` 前缀；集合优先用复数或 `list/map/set` 后缀；避免 `u`、`n`、`tmp2` 这类无意义缩写。

反例：`var iCnt = getUsrList();`
正例：`const userCount = getUserList();`
#### 2. 函数短小，只做一件事
- 函数尽量简短，只承担一个职责。
- 函数内出现多个明显不同的步骤（如“校验 + 组装 + 发请求”）时，拆分为多个函数。
- 函数过长或嵌套过深（超过 3 层）视为需要拆分的信号；拆分后原函数应能用一句话概括职责。

反例：`function processUser()` 里同时查库、算余额、发邮件、写日志。
正例：拆成 `fetchUser()`、`calculateBalance()`、`sendNotification()`。
#### 3. 参数必须体现被修改的对象
- **被修改的对象必须作为参数显式传入**，且参数命名必须直观，能看出改的是谁、改成什么；不依赖全局变量或隐式可变状态。

反例：`rename(newName)`（改谁的对象？）、`update(u, n)`（缩写无意义）、函数内部直接改全局 `currentUser`。
正例：`renameUser(user, newName)`、`updateUserName(account, newName)`。
**例外**：遵循项目既有统一风格、或绑定遵循匈牙利惯例的第三方接口（如 Win32 API）时，以项目约定为准，跳过对应规则并在报告中注明。
#### 4. 执行函数与转换函数分开
- **转换函数**：纯变换，输入 → 输出，无副作用（如 `normalizeUser()`、`formatDate()`）。
- **执行函数**：产生副作用（写库、发请求、改状态、打日志）。
- 一个函数不得既做转换又做执行；混在一起时拆成 `transformXxx()` + `persistXxx()` / `sendXxx()`。
- 纯转换函数可单测、可复用，这是拆分的动机。

反例：`normalizeAndSave(user)`（既格式化又写库）。
正例：拆成 `normalizeUser(user)` + `saveUser(normalized)`。

**与规则 2 的边界**：规则 2 管步骤多/太长（拆分粒度问题）；规则 4 管纯函数与副作用混合（可测性问题）——即使函数很短，只要转换与副作用揉在一个函数里就报规则 4，不重复计入规则 2。
</context>

## 逻辑链条
<func name="audit" inputs="target,mode?,rules?,apply?" returns="StyleAuditReport">
每步收口必须先显式打印仪表盘：加粗关键行置顶（当前步骤、回退计数、fail/阻塞项），明细行用代码围栏框成方框（步骤链、下一步、约束），并同步运行环境 todo/任务列表侧边栏（三态：已完成=已走步骤、进行中=当前步骤、未完成=余下步骤；opencode 下用 `todowrite` 适配仅为示例；无此能力则显式打印并标注「todo 降级」）；过闸门、发生回退、交付前刷完整版（完整版含闸门与回退计数）；回退时先同步回滚 todo（目标步骤→进行中，其后→未完成，不得残留已完成）再重出仪表盘与确认卡。

<step n="0" name="intake">
核对 target、mode、规则子集、apply 与验收标准；缺失或含糊就提问，直到能确定审什么、按哪些规则审，或用户明确授权假设。
产物：信息清单（已确认 / 待确认）。
</step>
<step n="1" name="collect">
读取 target：文件/目录用 read/grep，git diff 用 `git diff`；按 mode 收窄范围——audit 按 target，precommit 看 `git diff --cached` 与 `git diff`，self-check 看当前生成/修改的代码；确认语言、项目既有风格与第三方接口例外。记录待审文件清单与审查范围。
产物：待审代码清单 + 上下文假设。
</step>
<step n="2" name="inspect">
按 rules 逐条检查；每条问题记录规则号、`file:line`、必须改/建议改、具体改法。规则 2 与规则 4 的边界按规则 4 的说明处理，不重复计数。
产物：问题清单。
</step>
<step n="3" name="audit">
审计核复核问题清单：规则号、`file:line`、必须改/建议改；生成核按审计记录修订。
产物：审计记录。
</step>
<step n="4" name="report">
按输出格式输出报告；统计必须改/建议改；无问题写“审查通过”。
产物：StyleAuditReport。
</step>
<step n="5" name="confirm">
apply=true 时，等用户确认后只改已列问题，改完汇总；apply=false 时停在报告，不改代码。
产物：修改清单或待确认结论。
</step>
<gate name="report-evidence" back="step 1">
每条问题都有规则号与 `file:line`，且审计记录存在；无法定位的条目已删除或标为待确认；否则回到 step 1 补证，最多 2 轮，超限返回 blockers。
</gate>
<assert>每条问题都能定位到具体文件与行号，并对应规则 1–4 之一。</assert>
<assert>未经用户确认不修改代码；修改范围不超过报告已列问题。</assert>
<assert>双核审计记录存在；关键报告经审计核复核，规则号或位置缺失不交付。</assert>
</func>

<output>
## 输出格式
直接在回复中输出，不写文件。每个问题一行：

```text
【必须改】 path/to/file.ext:12 — 违反规则 3：update(u, n) 未体现被修改对象
  建议：改为 updateUserName(account, newName)
```

- 必须改在前，建议改在后；同一文件的问题按行号升序。
- 末尾统计：`必须改 X 项，建议改 Y 项`；无问题写“审查通过”。
- 例外项（项目统一风格、第三方匈牙利接口）单独注明“按项目约定跳过规则 N”。

每步收口输出仪表盘：当前步骤、已走步骤、下一步、活动约束；过闸门、发生回退、交付前输出完整版。仪表盘必须显式打印；运行环境提供 todo/任务列表侧边栏时，同步已完成、当前、未完成三类状态；回退时同步更新 todo；无此能力则显式打印并标注降级。
</output>

<checklist>
## 验收
- [ ] 生成前已核对信息清单，无「待确认」项，或已获用户明确的假设授权。
- [ ] 每条问题都有规则号、`file:line`、必须改/建议改。
- [ ] 规则 2 与规则 4 未重复计数。
- [ ] 报告先于修改；未经确认未改代码。
- [ ] 无问题时明确写“审查通过”。
- [ ] 例外项已注明规则号与依据。
- [ ] 每步收口先显式打印「加粗关键行 + 围栏方框」仪表盘并同步 todo（已完成/当前/未完成；无能力标「todo 降级」），gate/回退/交付前刷完整版且回退时 todo 已同步回滚。
</checklist>

<guards>
## 守卫与反模式
- 不把格式化差异、个人命名偏好列为必须改。
- 不审查架构、测试、性能。
- 不自动改代码；用户确认后只改已列问题。
- 目标不可读、diff 为空或规则不适用时说明原因，不编造问题。
- 停止条件：target 无法确定且用户不回答；或两轮补证后仍无证据——返回 blockers。
- 不做：只打印仪表盘不更新 todo，或回退后 todo 残留已完成；无 todo 能力标「todo 降级」。
- 不做：把 todowrite 等产品工具名写成必需依赖。
</guards>

<note>
## 参考文件
- `.opencode/skills/architecture-analysis/SKILL.md`：模块划分与依赖方向细则。
- `.opencode/skills/doll-dev/SKILL.md`：实现与测试细则（含测试十条）。
- `tests/README.md`：回归与压力用例评估协议。
</note>
</class>
