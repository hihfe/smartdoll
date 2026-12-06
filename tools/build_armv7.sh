#!/usr/bin/env bash
# armv7 交叉构建一键复现（计划 plan-epoll-backend.md P5 / T7.3）：
#   1) sysroot   ：从 archive.debian.org 取 Debian buster armhf deb 解到 sysroot/（glibc 2.28）
#   2) toolchain ：GCC 13.3.0 源码 + 该 sysroot 一体构建交叉工具链到 out/gcc-cross/
#   3) build     ：cmake -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-armv7.cmake → build-arm/
#
# 用法：
#   tools/build_armv7.sh            # 全流程（已存在的步骤自动跳过，可断点重跑）
#   tools/build_armv7.sh sysroot    # 只补 sysroot
#   tools/build_armv7.sh toolchain  # 只补工具链（依赖 sysroot）
#   tools/build_armv7.sh build      # 只构建（依赖前两步）
#   --force 置于步骤前：删掉对应已有产物强制重建（sysroot → 删 sysroot/；toolchain →
#   删 out/gcc-cross out/gcc-build；build → 删 build-arm/）
#
# 产物：build-arm/tools/doll-{hub,ai,net,stio,dialog,asr-bench}（ARM EABI5 hard-float，max GLIBC_2.28）
# 说明：Ubuntu apt 的 g++-13-arm-linux-gnueabihf 不能直接用——其 C++ 头（c++config.h 按
# glibc 2.39 配置）与 buster sysroot 的 glibc 2.28 头不同源，故必须整套自建（详见
# cmake/toolchain-armv7.cmake 头注释）。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SYSROOT="$ROOT/sysroot"
GCC_SRC="$ROOT/out/gcc-src/gcc-13.3.0"
GCC_BUILD="$ROOT/out/gcc-build"
GCC_PREFIX="$ROOT/out/gcc-cross"
DEB_DIR="$ROOT/out/sysroot-debs"
DEBIAN="http://archive.debian.org/debian"
JOBS="$(nproc)"
FORCE=0
if [[ "${1:-}" == "--force" ]]; then FORCE=1; shift; fi
STEP="${1:-all}"

# buster armhf 必需 deb（glibc 2.28 + ALSA + Boost 头）
BUSTER_DEBS=(
    pool/main/g/glibc/libc6_2.28-10+deb10u1_armhf.deb
    pool/main/g/glibc/libc6-dev_2.28-10+deb10u1_armhf.deb
    pool/main/l/linux/linux-libc-dev_4.19.249-2_armhf.deb
    pool/main/a/alsa-lib/libasound2_1.1.8-1_armhf.deb
    pool/main/a/alsa-lib/libasound2-dev_1.1.8-1_armhf.deb
    pool/main/b/boost1.67/libboost1.67-dev_1.67.0-13+deb10u1_armhf.deb
)

fetch_sysroot() {
    [[ "$FORCE" == 1 && -d "$SYSROOT" ]] && { echo "[sysroot] --force：删旧重建"; rm -rf "$SYSROOT"; }
    if [[ -f "$SYSROOT/usr/include/stdio.h" && -f "$SYSROOT/usr/include/boost/heap/d_ary_heap.hpp" ]]; then
        echo "[sysroot] 已存在，跳过"; return 0
    fi
    echo "[sysroot] 下载 buster armhf deb → 解到 sysroot/"
    mkdir -p "$DEB_DIR" "$SYSROOT"
    for f in "${BUSTER_DEBS[@]}"; do
        local b; b="$(basename "$f")"
        [[ -f "$DEB_DIR/$b" ]] || curl -sfL -C - --retry 8 --retry-delay 2 --retry-all-errors \
            -o "$DEB_DIR/$b" "$DEBIAN/$f"
        dpkg-deb -x "$DEB_DIR/$b" "$SYSROOT/"
    done
    # dpkg 解出的绝对符号链接（/lib/arm-linux-gnueabihf/...）在宿主悬空 → ld 退回静态
    # libpthread.a 报 __libc_do_syscall 未定义；统一改为相对路径（sysroot 内自洽）
    local fixed=0 l t
    while IFS= read -r l; do
        t="$(readlink "$l")"
        case "$t" in
            /*) ln -snf "$(realpath -ms --relative-to="$(dirname "$l")" ".$t")" "$l"
                fixed=$((fixed+1)) ;;
        esac
    done < <(find "$SYSROOT" -type l)
    echo "[sysroot] 修复绝对符号链接 $fixed 处"
    # boost 1.67（buster）的 boost::heap 与 C++17+ 不兼容；header-only，引入宿主 1.83 头
    #（与 x64 构建同版本，消除行为差）。nlohmann/json 同法引入。
    rm -rf "$SYSROOT/usr/include/boost"
    cp -r /usr/include/boost "$SYSROOT/usr/include/"
    mkdir -p "$SYSROOT/usr/include"
    cp -r /usr/include/nlohmann "$SYSROOT/usr/include/"
    echo "[sysroot] 完成"
}

fetch_toolchain() {
    [[ "$FORCE" == 1 && -d "$GCC_PREFIX" ]] && { echo "[toolchain] --force：删旧重建"; rm -rf "$GCC_PREFIX" "$GCC_BUILD"; }
    if [[ -x "$GCC_PREFIX/bin/arm-linux-gnueabihf-g++" ]]; then
        echo "[toolchain] 已存在，跳过"; return 0
    fi
    echo "[toolchain] 构建 GCC 13.3.0 交叉工具链（buster sysroot + armv7 hard-float）"
    mkdir -p "$ROOT/out/gcc-src" "$GCC_BUILD"
    if [[ ! -d "$GCC_SRC" ]]; then
        [[ -f "$ROOT/out/gcc-src/gcc-13.3.0.tar.xz" ]] || \
            curl -sfL --retry 5 -o "$ROOT/out/gcc-src/gcc-13.3.0.tar.xz" \
            https://gcc.gnu.org/pub/gcc/releases/gcc-13.3.0/gcc-13.3.0.tar.xz
        tar -xf "$ROOT/out/gcc-src/gcc-13.3.0.tar.xz" -C "$ROOT/out/gcc-src"
    fi
    # 宿主依赖：gmp/mpfr/mpc（sudo apt install libgmp-dev libmpfr-dev libmpc-dev）
    if [[ ! -f "$GCC_BUILD/Makefile" ]]; then
        (cd "$GCC_BUILD" && "$GCC_SRC/configure" \
            --target=arm-linux-gnueabihf \
            --prefix="$GCC_PREFIX" \
            --with-sysroot="$SYSROOT" \
            --disable-bootstrap --disable-multilib --disable-nls \
            --enable-languages=c,c++ \
            --with-arch=armv7-a --with-fpu=neon --with-float=hard \
            --disable-libquadmath --disable-libssp --disable-libsanitizer)
    fi
    # stage1 + libstdc++ + libgcc 按 sysroot（glibc 2.28）构建——预编译 libstdc++ 引用
    # *_time64/__isoc23_* 等 2.28 没有的符号，必须重建
    (cd "$GCC_BUILD" && make -j"$JOBS" all-gcc all-target-libstdc++-v3 all-target-libgcc \
        && make install-gcc install-target-libstdc++-v3 install-target-libgcc)
    # 自建 gcc 的 -print-prog-name=as/ld 返回裸名（构建期 wrapper 安装时未带上），
    # toolchain 用 -B prefix/bin 解析 → 需要交叉版符号链接
    ln -sf "$(command -v arm-linux-gnueabihf-as)" "$GCC_PREFIX/bin/as"
    ln -sf "$(command -v arm-linux-gnueabihf-ld)" "$GCC_PREFIX/bin/ld"
    echo "[toolchain] 完成 → $GCC_PREFIX"
}

do_build() {
    [[ "$FORCE" == 1 && -d "$ROOT/build-arm" ]] && { echo "[build] --force：删旧重建"; rm -rf "$ROOT/build-arm"; }
    echo "[build] cmake configure + build → build-arm/"
    cmake -S "$ROOT" -B "$ROOT/build-arm" \
        -DCMAKE_TOOLCHAIN_FILE="$ROOT/cmake/toolchain-armv7.cmake"
    cmake --build "$ROOT/build-arm" -j"$JOBS"
    echo "[build] 产物："
    for f in doll-hub doll-ai doll-net doll-stio doll-dialog doll-asr-bench; do
        file "$ROOT/build-arm/tools/$f" | sed 's/^/  /'
    done
    echo "[build] glibc 版本上限（应 ≤ 2.28）："
    for f in doll-hub doll-ai doll-net doll-stio doll-dialog doll-asr-bench; do
        printf '  %-12s %s\n' "$f" \
            "$(readelf --version-info "$ROOT/build-arm/tools/$f" 2>/dev/null \
                | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1)"
    done
}

case "$STEP" in
    sysroot)   fetch_sysroot ;;
    toolchain) fetch_sysroot; fetch_toolchain ;;
    build)     do_build ;;
    all)       fetch_sysroot; fetch_toolchain; do_build ;;
    *) echo "用法: $0 [--force] [all|sysroot|toolchain|build]" >&2; exit 2 ;;
esac
