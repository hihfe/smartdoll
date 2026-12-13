# CA bundle

`cacert.pem` 是 Mozilla 根证书包，来源：

```bash
curl -fsSL https://curl.se/ca/cacert.pem -o data/ca/cacert.pem
```

用途：板端 LLM 反代在上游 TLS 校验时随程序带一份根证书，不依赖 Buildroot
镜像是否安装 `ca-certificates`。

- 打包时会复制成 `llm-proxy-board/ca-certificates.crt`。
- Caddy 用 `tls_trust_pool file` 读取，`SSL_CERT_FILE` 是替换而非追加根池。
- 定期随上游证书链更新；更新后重跑 `tools/package_llm_proxy.sh`。
