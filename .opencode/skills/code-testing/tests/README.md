# code-testing 测试协议

1. 加载 `@code-testing`。
2. 按 `cases/regression.yaml` 输入，检查用例清单、运行结果与假绿记录。
3. 按 `cases/stress.yaml` 检查 blockers/降级。
4. 改动 `SKILL.md` 后重跑回归；改动 gate/guards 后加跑压力。
