# 板端 LLM 反代（Caddy）

板端不保证 Python/Caddy；本目录提供可随程序带的 Caddy 静态包。TLS 在板端反代终结，
`03`/`06` 仍然只连 `http://127.0.0.1:8080`，契约不变。

> 第 1 节在开发机源码树执行；板端只需要第 2 节。打出的
> `out/llm-proxy-board/README.md` 与本文件相同。

## 1. 取 Caddy 与 CA

```bash
tools/fetch_caddy.sh --arch aarch64      # 默认 v2.11.9 -> vendor/caddy/arm64/caddy
tools/package_llm_proxy.sh --arch aarch64
```

升级版本用 `DOLL_CADDY_VERSION=... DOLL_CADDY_SHA256=... tools/fetch_caddy.sh`；
未知版本不内置校验和，必须显式给 sha256。

CA 使用仓库内 `data/ca/cacert.pem`（Mozilla 根证书包），打包时复制为
`ca-certificates.crt`。更新 CA：

```bash
curl -fsSL https://curl.se/ca/cacert.pem -o data/ca/cacert.pem
```

Caddy 通过 `tls_trust_pool file` 读取该文件；`SSL_CERT_FILE` 不是追加而是替换根池，
所以文件应是完整 bundle，不是单个站点根证书。

## 2. 部署到板子

```bash
# 板端目录约定
mkdir -p /opt/doll
cp -a out/llm-proxy-board /opt/doll/llm-proxy

# 环境文件（key 只给反代，不要给 doll-hub / doll-ai）
cp /opt/doll/llm-proxy/etc/llm-proxy.env.example /etc/doll-llm-proxy.env
chmod 600 /etc/doll-llm-proxy.env
vi /etc/doll-llm-proxy.env

# 可选：Buildroot init
cp /opt/doll/llm-proxy/etc/init.d/S99doll-llm-proxy /etc/init.d/
/etc/init.d/S99doll-llm-proxy start
```

手工启动：

```bash
set -a
. /etc/doll-llm-proxy.env
set +a
/opt/doll/llm-proxy/bin/run_llm_proxy.sh
```

健康检查只走本地回环：

```bash
wget -qO- http://127.0.0.1:8080/healthz
```

## 3. 启动玩偶链路

`doll-hub` 不要设置 `DOLL_LLM_API_KEY`；否则 `hub_main.cc` 会把完整 environ
透传给 `doll-ai` 等子进程。反代统一注入 `Authorization`。

```bash
export LD_LIBRARY_PATH=/opt/doll/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
./doll-hub --in data/hello.wav --out out/reply.wav \
    --engine real --turns 1 --once \
    --llm-url http://127.0.0.1:8080/v1/chat/completions \
    --llm-model deepseek-flash
```

## 4. 配置与故障排查

- 监听地址默认 `127.0.0.1:8080`；`Caddyfile` 里的 `bind 127.0.0.1` 才是实际监听面，
  只改站点地址里的 host 不会收窄监听。不要去掉 `bind`，否则明文反代会暴露到局域网。
- 上游 host / SNI：默认从 `DOLL_LLM_UPSTREAM` 推导；非标准端点用
  `DOLL_LLM_UPSTREAM_HOST` 明确指定。
- `flush_interval -1` 是 SSE 必须项；缺了会攒包，首 token 计时和打断都会失真。
- `Accept-Encoding: identity` 避免上游压缩影响增量流。
- Caddy 数据目录默认落 `/tmp/doll-caddy`；只读 rootfs 板子可用
  `XDG_DATA_HOME` / `XDG_CONFIG_HOME` 指到可写分区。
- 日志：init 默认写 `/var/log/doll-llm-proxy.log`；手工启动写 stderr。
- 反代只监听回环，不代替防火墙；不要把它当成公网服务。

## 5. 回归测试

```bash
# 需要 caddy（vendor/caddy/<arch>/caddy 或 PATH），否则 CTest 自动 SKIP
ctest --test-dir build -R e2e_llm_proxy_caddy --output-on-failure
```

测试会生成临时 CA/服务端证书，起本地 TLS SSE 上游，验证 key 注入、Host/SNI、
SSE 首增量与 `[DONE]`；默认集成测试不跑。
