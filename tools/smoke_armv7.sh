#!/usr/bin/env bash
# 板上冒烟（plan-asr-tts-lite T3.3 前置）：不加载模型，只验证「二进制 → 动态库 → libm 版本需求」
# 这条链路能否解析——到板第一天就能确认 sherpa/glibc 兼容性，而不必先拷模型。
#
# 检查项：
#   1. 每个可执行文件架构与 glibc 版本上限（应 ≤ 2.28）；
#   2. sherpa 动态库无 GLIBC_2.29 版本需求（官方 armv7 库需在 fetch 阶段改写为 GLIBC_2.4）；
#   3. ldd 无 "not found" 与 --help 能真跑（arm 宿主；进程启动即加载 NEEDED 库）。
#
# 用法：
#   tools/smoke_armv7.sh [--bin-dir build-arm/tools] [--lib-dir DIR]...
#   --lib-dir 可多次给：动态库目录（默认 vendor/sherpa/lib-armv7 与 build-arm）。
#   env：DOLL_SMOKE_LD_PATH 追加库搜索目录（冒号分隔）。
# 非 arm 宿主（如 x64 开发机）只做静态检查，跳过 ldd/运行。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BIN_DIR="$ROOT/build-arm/tools"
LIB_DIRS=("$ROOT/vendor/sherpa/lib-armv7" "$ROOT/build-arm")
BINARIES=(doll-hub doll-ai doll-net doll-stio doll-dialog doll-asr-bench)

while [[ $# -gt 0 ]]; do
    case "$1" in
        --bin-dir)  BIN_DIR="${2:?--bin-dir 需要参数}"; shift 2 ;;
        --lib-dir)  LIB_DIRS+=("${2:?--lib-dir 需要参数}"); shift 2 ;;
        -h|--help)  sed -n '2,17p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *)          echo "未知参数：$1" >&2; exit 2 ;;
    esac
done

HOST_ARCH="$(uname -m)"
IS_ARM=0
[[ "$HOST_ARCH" == arm* ]] && IS_ARM=1
HAVE_READELF=0
command -v readelf >/dev/null 2>&1 && HAVE_READELF=1

LD_PATH=""
for dir in "${LIB_DIRS[@]}"; do
    [[ -d "$dir" ]] && LD_PATH="${LD_PATH:+$LD_PATH:}$dir"
done
if [[ -n "${DOLL_SMOKE_LD_PATH:-}" ]]; then
    LD_PATH="${LD_PATH:+$LD_PATH:}${DOLL_SMOKE_LD_PATH}"
fi
export LD_LIBRARY_PATH="${LD_PATH}${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

# 架构识别：优先 file（binutils 的 readelf 兜底，板上最小镜像可能没有 file）。
bin_arch() {
    local bin="$1"
    if command -v file >/dev/null 2>&1; then
        if file -L "$bin" | grep -q "ELF 32-bit.*ARM"; then echo ARM; return; fi
        if file -L "$bin" | grep -q "ELF 64-bit.*x86-64"; then echo x86-64; return; fi
        echo unknown; return
    fi
    if (( HAVE_READELF )) && readelf -h "$bin" 2>/dev/null | grep -q "Machine:.*ARM"; then
        echo ARM
    else
        echo unknown
    fi
}

max_glibc() {
    (( HAVE_READELF )) || return 0
    readelf --version-info "$1" 2>/dev/null | grep -oE 'GLIBC_[0-9.]+' | sort -uV | tail -1 || true
}

echo "host     = $HOST_ARCH（$( ((IS_ARM)) && echo 'arm 宿主：全量检查' || echo '非 arm 宿主：仅静态检查' )）"
echo "bin_dir  = $BIN_DIR"
echo "lib_path = ${LD_LIBRARY_PATH:-（空）}"
echo

rc=0

echo "== 1. 产物与 glibc 上限 =="
for name in "${BINARIES[@]}"; do
    bin="$BIN_DIR/$name"
    if [[ ! -x "$bin" ]]; then
        echo "  FAIL  $name 不存在或不可执行：$bin"
        rc=1
        continue
    fi
    arch="$(bin_arch "$bin")"
    maxg="$(max_glibc "$bin")"
    if [[ "$arch" != "ARM" ]]; then
        echo "  FAIL  $name 不是 ARM 32 位：$arch"
        rc=1
        continue
    fi
    if [[ -n "$maxg" ]] && ! printf '%s\n' GLIBC_2.26 GLIBC_2.27 GLIBC_2.28 | grep -qx "$maxg"; then
        echo "  WARN  $name glibc 上限 $maxg > 2.28（板上可能缺符号）"
    else
        echo "  OK    $name  ARM  glibc≤${maxg:-未知}"
    fi
done

echo
echo "== 2. libm 版本需求（官方 armv7 库需 GLIBC_2.29，应已改指 GLIBC_2.4） =="
found_lib=0
for dir in "${LIB_DIRS[@]}"; do
    for lib in "$dir/libsherpa-onnx-c-api.so" "$dir/libonnxruntime.so"; do
        [[ -f "$lib" ]] || continue
        found_lib=1
        if (( ! HAVE_READELF )); then
            echo "  SKIP  无 readelf，无法校验：$lib"
        elif readelf --version-info "$lib" 2>/dev/null | grep -q "GLIBC_2\.29"; then
            echo "  FAIL  $lib 仍要求 GLIBC_2.29（buster 2.28 板无法运行）"
            echo "        修复：tools/fetch_sherpa.sh --arch armv7（获取时自动改写）"
            rc=1
        else
            echo "  OK    $lib 无 GLIBC_2.29 需求"
        fi
    done
done
(( found_lib )) || echo "  WARN  未找到 sherpa 动态库（用 --lib-dir 指向放置目录）"

echo
echo "== 3. 动态库解析 =="
if (( IS_ARM )); then
    for name in doll-ai doll-dialog doll-asr-bench; do
        bin="$BIN_DIR/$name"
        [[ -x "$bin" ]] || continue
        missing="$(ldd "$bin" 2>/dev/null | grep 'not found' || true)"
        if [[ -n "$missing" ]]; then
            echo "  FAIL  $name：$missing"
            rc=1
        else
            echo "  OK    $name ldd 全解析"
        fi
    done
    echo
    echo "== 4. 进程启动（不加载模型，--help 即验证 NEEDED 库加载） =="
    for name in doll-ai doll-asr-bench; do
        bin="$BIN_DIR/$name"
        [[ -x "$bin" ]] || continue
        if "$bin" --help >/dev/null 2>&1; then
            echo "  OK    $name --help 启动成功"
        else
            echo "  FAIL  $name 启动失败（常见：libsherpa/libonnxruntime 未找到、libm 版本需求未改写）"
            rc=1
        fi
    done
else
    echo "  SKIP  ldd/启动检查需在 arm 板上运行（当前 $HOST_ARCH）"
fi

echo
if (( rc == 0 )); then
    echo "冒烟通过"
else
    echo "冒烟失败：见上方 FAIL" >&2
fi
exit "$rc"
