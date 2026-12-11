# code-style-audit 测试协议

1. 加载 `@code-style-audit`。
2. 按 `cases/regression.yaml` 输入，检查规则号、`file:line` 与分级。
3. 按 `cases/stress.yaml` 检查 blockers/降级。
4. 改动 `SKILL.md` 后重跑回归；改动 gate/guards 后加跑压力。
