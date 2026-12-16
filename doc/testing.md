# 测试规范（Arrange-Act-Assert 三段式）

> `tests/` 下**所有** `TEST_CASE` 一律三段式：Arrange（造夹具）→ Act（驱动被测实现）→ Assert（断言），且**每段由一个具名函数承载**——函数名必须点出该段的实际用途，`build_` / `run_` / `expect_` 取向即三段次序，不另写段标记注释。换实现只改 Act，读用例先看三行调用。

## 范式模板

三个具名函数依次承载三段（Arrange = `build_*`、Act = `run_*`、Assert = `expect_*`），段的性质由名字承载，**不写 `// Arrange` 之类段标记注释**；模板保持无注释骨架，语义说明见下方规则：

```cpp
TEST_CASE("用例名", "[tag]") {
    struct Fx { /* 输入与输出集中一处 */ };

    auto build_xxx = [] {
        auto fx = std::make_unique<Fx>();
        fx->输入 = …;
        return fx;
    };
    auto run_xxx = [](Fx& fx) {
        fx.输出 = 被测实现(fx.输入);
    };
    auto expect_xxx = [](const Fx& fx) {
        REQUIRE(fx.输出 == …);
    };

    auto fx = build_xxx();
    run_xxx(*fx);
    expect_xxx(*fx);
}
```

## 规则

1. **每段恰好一个具名函数（用例内 lambda），用例体 = 三段定义 + 三行调用**，不夹带其他语句。
2. **名字必须表现实际用途并承载段的性质**，不用 `arrange` / `act` / `assert_results` 这类泛化名——例如 `build_b_rejecting_chain`、`run_with_three_probes`、`expect_outer_to_inner_order`。命名取向：Arrange 段 `build_/prepare_/make_`，Act 段动词点名被测行为，Assert 段 `expect_/verify_`；名字即段标记，不另写 `// Arrange` 注释。
3. **Arrange 只造不测**：夹具构造、数据配置、订阅注册都在这里；不得出现 `REQUIRE`——唯一例外是**夹具自身的系统调用自检**（`eventfd_create` / `timerfd_settime` 失败 = 造不出夹具，不是被测行为，就地 `REQUIRE` 快速失败，不必记进夹具再断言）。
4. **Act 是唯一允许调用被测实现的段**：返回值、异常、事件盒计数等一切可观察结果写回夹具（`fx->…`）；段内不得出现 `REQUIRE` / `CHECK`。**每个要在 Assert 读的观察，Act 必须真的采样一次**——漏记会让字段停在哨兵初值（哨兵按「期望相反」设计时漏记当场报错，初值与期望同向的会静默通过，写完自查：expect 里 `fx.` 的每个读点在 build/act 都有写点）。多步时序用例（暂停/恢复、迟到拒绝等）把「步骤 + 每步观察」整体放 Act，中间观察记进夹具，Assert 一次性断言。
5. **Assert 只断言，零行为**：不得再调被测实现。允许带期限等待（`wait_type` / `wait_until`）——等待是为了观察 Act 的结果，等待本身不是行为。
6. **夹具统一 `std::make_unique` 出来，构造后不再移动**：夹具可能含捕获 `this` 的对象（`LoopFixture` / `EventBox` 的回调注册）、或探针指向自身成员（`Probe::log` / `Probe::exit_count`），按值返回会随移动悬垂/错指；堆上构造一次到位，三个函数按引用收 `Fx&` / `const Fx&`。
7. **异常路径不写 `REQUIRE_THROWS`**（它要触发被测行为，属 Act）：Act 用 `try/catch` 把「是否抛」记进夹具（`fx.threw = true`），Assert 断言它。
8. **编译期断言（`static_assert`）与运行期 `REQUIRE` 同属 Assert 段**，写在 `expect_*` 里；被审查的 `constexpr` 表放**用例作用域的 `constexpr` 局部变量**（`struct Fx` 上方）——lambda 内 `static_assert` 引用它是非 odr 使用，无需捕获（局部类禁有 `static` 数据成员，别往 Fx 里塞 `static constexpr`）。
9. **数据只经夹具流转**，段与段之间不共享用例级局部变量（也就没有捕获顺序问题）。
10. **纯结构重构不改语义**：测试名、标签、断言内容与数量一条不减；改写前后测试数与通过数一致。
11. **注释只留语义**：解释 why 与原理的留（哨兵初值为何反置、断言值的来历、时序/白盒步骤、原测试的业务注释、编译器规则的取舍依据）；与函数名、代码重复的说明删——名字和结构说得清的不写。
12. **外部依赖用例**：真机引擎、模型文件、网络等外部依赖用例打 `[integration]` 标签，未配置环境时 `SKIP`；无外部依赖的机器上整套测试必须全绿，集成用例不得成为默认构建的硬门槛。

## 集成测试（真机 / 真 LLM）

真机与真 LLM 用例在 CTest 里打 `integration` 标签，未配置环境时 SKIP：Catch2 目标设 `SKIP_RETURN_CODE 4`（全 skip 时 Catch2 返回 4），shell e2e 脚本用 77；环境给齐但运行失败按失败处理，不得静默回落到 mock。

| 环境变量 | 用途 | 说明 |
|---|---|---|
| `DOLL_SHERPA_ASR_DIR` | 真机 ASR | paraformer 模型目录 |
| `DOLL_SHERPA_TTS_DIR` | 真机 TTS | VITS 模型目录 |
| `DOLL_LLM_URL` | 真 LLM | 已可访问的 OpenAI 兼容地址 |
| `DOLL_LLM_MODEL` | 真 LLM | 默认 `deepseek-flash` |
| `DOLL_LLM_API_KEY` | 真 LLM | 由 06 填入 `Authorization`；反代注入时可缺省 |
| `DOLL_LLM_UPSTREAM` | 真 LLM | 不给 `DOLL_LLM_URL` 时，脚本自动拉起 `tools/caddy/run_llm_proxy.sh`（需 Caddy 与 `DOLL_LLM_API_KEY`） |
| `DOLL_E2E_ENGINE` | 真 LLM 冒烟 | 默认 `real`；`mock` 只隔离验证 LLM |
| `DOLL_E2E_TIMEOUT` | 真 LLM 冒烟 | hub 超时秒数，默认 240 |
| `DOLL_CADDY_BIN` | 板端反代 e2e | 不给时找 `vendor/caddy/<arch>/caddy` 或 PATH；都没有则 SKIP |
| `DOLL_LLM_CA_FILE` | 真 LLM 自动反代 | 上游 CA bundle，默认 `data/ca/cacert.pem` |

```bash
# 默认/CI：无外部依赖，集成用例自动 SKIP
ctest --test-dir build -LE integration --output-on-failure

# 只真 ASR/TTS
ctest --test-dir build -L sherpa --output-on-failure

# 确定性 LLM 线格式：本地假上游，真实 HTTP/SSE，不需要外网
ctest --test-dir build -R e2e_dialog_llm_wire --output-on-failure

# 真 LLM（默认同时跑真 sherpa）
ctest --test-dir build -R e2e_dialog_llm_real --output-on-failure
```

`e2e_dialog_llm_wire` 用 `tests/e2e/fake_llm_server.py` 校验 Authorization、model 与最后一条 user 消息，并断言脚本回复的字节数确实进入 `turn_archived`，从而证明 06→02→03 走的是真实 HTTP/SSE，而不是 03 进程内 mock。

## 改写示例（改前 → 改后）

```cpp
// 改前：三段挤在用例体里，行为与断言混排
TEST_CASE("with：拒绝——后续切面与本体不进，已进切面照常 exit", "[with]") {
    std::vector<std::string> log;
    Probe p1{&log}, p2{&log}, p3{&log};
    p2.enter_result = Outcome::kReject;

    bool body_ran = false;
    with(probe(p1, "a"), probe(p2, "b"), probe(p3, "c"),
         [&] { body_ran = true; });

    REQUIRE_FALSE(body_ran);
    REQUIRE(log == std::vector<std::string>{"enter:a", "enter:b", "exit:a"});
}

// 改后：三段各有具名函数，夹具承载全部数据流
TEST_CASE("with：拒绝——后续切面与本体不进，已进切面照常 exit", "[with]") {
    struct Fx {
        std::vector<std::string> log;
        Probe p1{&log}, p2{&log}, p3{&log};
        bool body_ran = false;
    };

    auto build_b_rejecting_chain = [] {
        auto fx = std::make_unique<Fx>();
        fx->p2.enter_result = Outcome::kReject;
        return fx;
    };
    auto run_with_rejecting_b = [](Fx& fx) {
        with(probe(fx.p1, "a"), probe(fx.p2, "b"), probe(fx.p3, "c"),
             [&fx] { fx.body_ran = true; });
    };
    auto expect_body_skipped_a_exited = [](const Fx& fx) {
        REQUIRE_FALSE(fx.body_ran);
        REQUIRE(fx.log == std::vector<std::string>{"enter:a", "enter:b", "exit:a"});
    };

    auto fx = build_b_rejecting_chain();
    run_with_rejecting_b(*fx);
    expect_body_skipped_a_exited(*fx);
}
```
