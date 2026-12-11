# architecture-analysis 测试协议

1. 加载 `@architecture-analysis`。
2. 按 `cases/regression.yaml` 输入，检查五块输出、证据位置与决策点。
3. 按 `cases/stress.yaml` 检查 blockers 或降级。
4. 改动 `SKILL.md` 后重跑回归；改动 gate/guards 后加跑压力。
