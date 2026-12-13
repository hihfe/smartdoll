#!/usr/bin/env bash
# 板上冒烟（RK3568 / aarch64）：不加载模型，只验证「二进制 → 动态库 → glibc」链路。
#
# 检查项：
#   1. 每个可执行文件是 AArch64，且 GLIBC 版本上限 ≤ 2.35（板上 glibc 2.35）；
#   2. sherpa 动态库存在，GLIBC ≤ 2.35、GLIBCXX ≤ 3.4.28（板上 libstdc++ 6.0.28）；
#   3. 板上用 LD_TRACE_LOADED_OBJECTS=1 验证 NEEDED 全解析（Buildroot 无 ldd/readelf/file）；
#   4. doll-ai / doll-asr-bench --help 能启动（验证 sherpa/onnxruntime 装载）。
#
# 用法：
#   tools/smoke_arm64.sh [--bin-dir build-arm64/tools] [--lib-dir DIR]...
#   --lib-dir 可多次给：动态库目录（默认 vendor/sherpa/lib-aarch64 与 build-arm64）。
#   env：DOLL_SMOKE_LD_PATH 追加库搜索目录（冒号分隔）。
# 非 aarch64 宿主（如 x64 开发机）只做静态检查，跳过装载/运行。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BIN_DIR="$ROOT/build-arm64/tools"
LIB_DIRS=("$ROOT/vendor/sherpa/lib-aarch64" "$ROOT/build-arm64")
BINARIES=(doll-hub doll-ai doll-net doll-stio doll-dialog doll-asr-bench)

while [[ $# -gt 0 ]]; do
    case "$1" in
        --bin-dir)  BIN_DIR="${2:?--bin-dir 需要参数}"; shift 2 ;;
        --lib-dir)  LIB_DIRS+=("${2:?--lib-dir 需要参数}"); shift 2 ;;
        -h|--help)  sed -n '2,14p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *)          echo "未知参数：$1" >&2; exit 2 ;;
    esac
done

HOST_ARCH="$(uname -m)"
IS_TARGET=0
[[ "$HOST_ARCH" == "aarch64" ]] && IS_TARGET=1
HAVE_READELF=0
command -v readelf >/dev/null 2>&1 && HAVE_READELF=1
HAVE_FILE=0
command -v file >/dev/null 2>&1 && HAVE_FILE=1

LD_PATH=""
for dir in "${LIB_DIRS[@]}"; do
    [[ -d "$dir" ]] && LD_PATH="${LD_PATH:+$LD_PATH:}$dir"
done
if [[ -n "${DOLL_SMOKE_LD_PATH:-}" ]]; then
    LD_PATH="${LD_PATH:+$LD_PATH:}${DOLL_SMOKE_LD_PATH}"
fi
export LD_LIBRARY_PATH="${LD_PATH}${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

# 版本比较：$1 <= $2
ver_le() { [[ "$(printf '%s\n%s\n' "$1" "$2" | sort -V | tail -1)" == "$2" ]]; }

bin_arch() {
    local bin="$1"
    if (( HAVE_FILE )) && file -L "$bin" 2>/dev/null | grep -q 'ELF 64-bit LSB.*ARM aarch64'; then
        echo AARCH64; return
    fi
    if (( HAVE_READELF )) && readelf -h "$bin" 2>/dev/null | grep -q 'Machine:.*AArch64'; then
        echo AARCH64; return
    fi
    echo unknown
}

max_ver() {
    local bin="$1" prefix="$2"
    (( HAVE_READELF )) || return 0
    readelf --version-info "$bin" 2>/dev/null \
        | grep -oE "${prefix}_[0-9.]+" \
        | sed "s/^${prefix}_//" \
        | sort -uV | tail -1 || true
}

echo "host     = $HOST_ARCH（$( ((IS_TARGET)) && echo 'aarch64 宿主：全量检查' || echo '非 aarch64 宿主：仅静态检查' )）"
echo "bin_dir  = $BIN_DIR"
echo "lib_path = ${LD_LIBRARY_PATH:-（空）}"
echo

rc=0

echo "== 1. 产物架构与 glibc 上限（应 ≤ 2.35） =="
for name in "${BINARIES[@]}"; do
    bin="$BIN_DIR/$name"
    if [[ ! -x "$bin" ]]; then
        echo "  FAIL  $name 不存在或不可执行：$bin"
        rc=1
        continue
    fi
    arch="$(bin_arch "$bin")"
    maxg="$(max_ver "$bin" GLIBC)"
    if [[ "$arch" != "AARCH64" && "$arch" != "unknown" ]]; then
        echo "  FAIL  $name 不是 AArch64：$arch"
        rc=1
        continue
    fi
    if [[ -n "$maxg" ]] && ! ver_le "$maxg" 2.35; then
        echo "  FAIL  $name GLIBC 上限 $maxg > 2.35（板上加载会报 version not found）"
        rc=1
    else
        echo "  OK    $name  ${arch}  GLIBC≤${maxg:-未知}"
    fi
done

echo
echo "== 2. sherpa 动态库版本需求（GLIBC ≤ 2.35，GLIBCXX ≤ 3.4.28） =="
found_lib=0
for dir in "${LIB_DIRS[@]}"; do
    for lib in "$dir/libsherpa-onnx-c-api.so" "$dir/libonnxruntime.so"; do
        [[ -f "$lib" ]] || continue
        found_lib=1
        if (( ! HAVE_READELF )); then
            echo "  SKIP  无 readelf，无法静态校验：$lib"
            continue
        fi
        maxg="$(max_ver "$lib" GLIBC)"
        maxcxx="$(max_ver "$lib" GLIBCXX)"
        if [[ -n "$maxg" ]] && ! ver_le "$maxg" 2.35; then
            echo "  FAIL  $lib GLIBC 上限 $maxg > 2.35"
            rc=1
        elif [[ -n "$maxcxx" ]] && ! ver_le "$maxcxx" 3.4.28; then
            echo "  FAIL  $lib GLIBCXX 上限 $maxcxx > 3.4.28（板上 libstdc++ 6.0.28）"
            rc=1
        else
            echo "  OK    $lib  GLIBC≤${maxg:-未知}  GLIBCXX≤${maxcxx:-无}"
        fi
    done
done
(( found_lib )) || echo "  WARN  未找到 sherpa 动态库（用 --lib-dir 指向放置目录）"

echo
echo "== 3. 动态库解析 =="
if (( IS_TARGET )); then
    for name in doll-ai doll-dialog doll-asr-bench; do
        bin="$BIN_DIR/$name"
        [[ -x "$bin" ]] || continue
        # Buildroot 最小镜像通常没有 ldd；用动态装载器的 trace 模式。
        loaded="$(LD_TRACE_LOADED_OBJECTS=1 "$bin" 2>&1 || true)"
        missing="$(printf '%s\n' "$loaded" | grep 'not found' || true)"
        if [[ -n "$missing" ]]; then
            echo "  FAIL  $name：$missing"
            rc=1
        else
            echo "  OK    $name 动态库全解析"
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
            echo "  FAIL  $name 启动失败（常见：sherpa/onnxruntime 未找到、GLIBC/GLIBCXX 版本不足）"
            rc=1
        fi
    done
else
    echo "  SKIP  装载/启动检查需在 aarch64 板上运行（当前 $HOST_ARCH）"
fi

echo
if (( rc == 0 )); then
    echo "冒烟通过"
else
    echo "冒烟失败：见上方 FAIL" >&2
fi
exit "$rc"
