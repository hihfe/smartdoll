#!/usr/bin/env bash
# aarch64 交叉构建一键复现（目标板：RK3568 EVB1 / Linux 4.19 / glibc 2.35）
#   1) sysroot  ：Debian bullseye arm64 deb 解到 sysroot-aarch64/（glibc 2.31，前向兼容板上 2.35）
#   2) binutils ：binutils 2.42 交叉工具链 → out/gcc-cross-aarch64/
#   3) toolchain：GCC 13.3.0 + 该 sysroot 一体构建 → out/gcc-cross-aarch64/
#   4) build    ：cmake -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-aarch64.cmake → build-arm64/
#
# 用法：
#   tools/build_arm64.sh            # 全流程（已存在的步骤自动跳过，可断点重跑）
#   tools/build_arm64.sh sysroot    # 只补 sysroot
#   tools/build_arm64.sh binutils   # 只补 binutils（依赖 sysroot）
#   tools/build_arm64.sh toolchain  # 只补 GCC（依赖 binutils）
#   tools/build_arm64.sh build      # 只构建（依赖前两步）
#   --force 置于步骤前：删掉对应已有产物强制重建（sysroot → 删 sysroot-aarch64/；
#   binutils → 删 out/binutils-build-aarch64；toolchain → 删 out/gcc-cross-aarch64
#   out/gcc-build-aarch64；build → 删 build-arm64/）
#
# 产物：build-arm64/tools/doll-{hub,ai,net,stio,dialog,asr-bench}
#       AArch64，静态 libstdc++/libgcc，max GLIBC ≤ 2.31（板上 2.35 可运行）。
# 说明：板上内核 4.19 无 io_uring，交叉构建不链 liburing，01 自动走 epoll。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SYSROOT="$ROOT/sysroot-aarch64"
SRC_DIR="$ROOT/out/gcc-src"
GCC_SRC="$SRC_DIR/gcc-13.3.0"
BINUTILS_SRC="$SRC_DIR/binutils-2.42"
GCC_BUILD="$ROOT/out/gcc-build-aarch64"
BINUTILS_BUILD="$ROOT/out/binutils-build-aarch64"
GCC_PREFIX="$ROOT/out/gcc-cross-aarch64"
DEB_DIR="$ROOT/out/sysroot-debs-aarch64"
DEBIAN="http://archive.debian.org/debian"
JOBS="$(nproc)"
FORCE=0
if [[ "${1:-}" == "--force" ]]; then FORCE=1; shift; fi
STEP="${1:-all}"

# bullseye arm64 必需 deb（glibc 2.31 + ALSA；Boost/nlohmann 用宿主头，见 fetch_sysroot）
BULLSEYE_DEBS=(
    pool/main/g/glibc/libc6_2.31-13+deb11u11_arm64.deb
    pool/main/g/glibc/libc6-dev_2.31-13+deb11u11_arm64.deb
    pool/main/l/linux/linux-libc-dev_5.10.223-1_arm64.deb
    pool/main/a/alsa-lib/libasound2_1.2.4-1.1_arm64.deb
    pool/main/a/alsa-lib/libasound2-dev_1.2.4-1.1_arm64.deb
)

fetch_src() {
    local url="$1" out="$2"
    if [[ -f "$out" ]] && tar -tf "$out" >/dev/null 2>&1; then
        return 0
    fi
    echo "[src] 下载 $(basename "$out")"
    rm -f "$out"
    curl -fL --retry 8 --retry-delay 2 --retry-all-errors -C - -o "$out" "$url"
}

repair_symlinks() {
    local fixed=0 l t target
    # dpkg 解出的绝对符号链接在宿主悬空 → ld 会退回静态库；按 sysroot 根重算相对路径。
    while IFS= read -r l; do
        t="$(readlink "$l")"
        case "$t" in
            /*) target="$SYSROOT$t"
                [[ -e "$target" ]] || continue
                ln -snf "$(realpath -ms --relative-to="$(dirname "$l")" "$target")" "$l"
                fixed=$((fixed+1)) ;;
        esac
    done < <(find "$SYSROOT" -type l)
    # 兼容旧版本脚本生成的悬空相对链接（../../../../lib → sysroot 内 3 层）。
    while IFS= read -r l; do
        t="$(readlink "$l")"
        case "$t" in
            ../../../../*)
                target="$SYSROOT/${t#../../../../}"
                [[ -e "$target" ]] || continue
                ln -snf "$(realpath -ms --relative-to="$(dirname "$l")" "$target")" "$l"
                fixed=$((fixed+1)) ;;
        esac
    done < <(find "$SYSROOT" -xtype l)
    echo "[sysroot] 修复符号链接 $fixed 处"
}

fetch_sysroot() {
    [[ "$FORCE" == 1 && -d "$SYSROOT" ]] && { echo "[sysroot] --force：删旧重建"; rm -rf "$SYSROOT"; }
    [[ -d "$SYSROOT" ]] && repair_symlinks
    if [[ -f "$SYSROOT/usr/include/stdio.h" \
          && -f "$SYSROOT/usr/lib/aarch64-linux-gnu/libasound.so" \
          && -d "$SYSROOT/usr/include/boost" \
          && -f "$SYSROOT/usr/include/nlohmann/json.hpp" ]]; then
        echo "[sysroot] 已存在，跳过"; return 0
    fi
    echo "[sysroot] 下载 bullseye arm64 deb → 解到 sysroot-aarch64/"
    mkdir -p "$DEB_DIR" "$SYSROOT"
    for f in "${BULLSEYE_DEBS[@]}"; do
        local b; b="$(basename "$f")"
        if [[ -f "$DEB_DIR/$b" ]] && ! dpkg-deb --info "$DEB_DIR/$b" >/dev/null 2>&1; then
            echo "[sysroot] 删除损坏 deb：$b"; rm -f "$DEB_DIR/$b"
        fi
        [[ -f "$DEB_DIR/$b" ]] || curl -sfL -C - --retry 8 --retry-delay 2 --retry-all-errors \
            -o "$DEB_DIR/$b" "$DEBIAN/$f"
        dpkg-deb -x "$DEB_DIR/$b" "$SYSROOT/"
    done
    repair_symlinks
    # Boost / nlohmann 为 header-only；用宿主版本，避免发行版旧头与 C++23 不兼容。
    if [[ ! -d /usr/include/boost || ! -f /usr/include/nlohmann/json.hpp ]]; then
        echo "错误：宿主缺少 Boost/nlohmann 头（sudo apt install libboost-dev nlohmann-json3-dev）" >&2
        exit 1
    fi
    rm -rf "$SYSROOT/usr/include/boost"
    cp -r /usr/include/boost "$SYSROOT/usr/include/"
    cp -r /usr/include/nlohmann "$SYSROOT/usr/include/"
    echo "[sysroot] 完成"
}

fetch_binutils() {
    [[ "$FORCE" == 1 ]] && { echo "[binutils] --force：删旧重建"; rm -rf "$BINUTILS_BUILD" "$GCC_PREFIX"; }
    if [[ -x "$GCC_PREFIX/bin/aarch64-linux-gnu-as" && -x "$GCC_PREFIX/bin/aarch64-linux-gnu-ld" ]]; then
        echo "[binutils] 已存在，跳过"; return 0
    fi
    mkdir -p "$SRC_DIR" "$BINUTILS_BUILD"
    fetch_src "https://ftpmirror.gnu.org/binutils/binutils-2.42.tar.xz" \
              "$SRC_DIR/binutils-2.42.tar.xz"
    [[ -d "$BINUTILS_SRC" ]] || tar -xf "$SRC_DIR/binutils-2.42.tar.xz" -C "$SRC_DIR"
    echo "[binutils] 构建 aarch64 汇编器/链接器 → $GCC_PREFIX"
    if [[ ! -f "$BINUTILS_BUILD/Makefile" ]]; then
        (cd "$BINUTILS_BUILD" && "$BINUTILS_SRC/configure" \
            --target=aarch64-linux-gnu \
            --prefix="$GCC_PREFIX" \
            --disable-nls --disable-werror --disable-gdb --disable-sim)
    fi
    (cd "$BINUTILS_BUILD" && make -j"$JOBS" MAKEINFO=true && make install MAKEINFO=true)
    echo "[binutils] 完成"
}

fetch_toolchain() {
    [[ "$FORCE" == 1 ]] && {
        echo "[toolchain] --force：删旧 GCC（保留 binutils）"
        rm -rf "$GCC_BUILD" "$GCC_PREFIX/lib/gcc" "$GCC_PREFIX/libexec/gcc" "$GCC_PREFIX/include/c++"
        rm -f "$GCC_PREFIX"/bin/aarch64-linux-gnu-g++* \
              "$GCC_PREFIX"/bin/aarch64-linux-gnu-gcc* \
              "$GCC_PREFIX"/bin/aarch64-linux-gnu-cpp*
    }
    if [[ -x "$GCC_PREFIX/bin/aarch64-linux-gnu-g++" ]]; then
        echo "[toolchain] 已存在，跳过"; return 0
    fi
    mkdir -p "$SRC_DIR" "$GCC_BUILD"
    fetch_src "https://ftpmirror.gnu.org/gcc/gcc-13.3.0/gcc-13.3.0.tar.xz" \
              "$SRC_DIR/gcc-13.3.0.tar.xz"
    [[ -d "$GCC_SRC" ]] || tar -xf "$SRC_DIR/gcc-13.3.0.tar.xz" -C "$SRC_DIR"
    echo "[toolchain] 构建 GCC 13.3.0 交叉工具链（bullseye arm64 sysroot）"
    if [[ ! -f "$GCC_BUILD/Makefile" ]]; then
        (cd "$GCC_BUILD" && "$GCC_SRC/configure" \
            --target=aarch64-linux-gnu \
            --prefix="$GCC_PREFIX" \
            --with-sysroot="$SYSROOT" \
            --with-as="$GCC_PREFIX/bin/aarch64-linux-gnu-as" \
            --with-ld="$GCC_PREFIX/bin/aarch64-linux-gnu-ld" \
            --disable-bootstrap --disable-multilib --disable-nls \
            --enable-languages=c,c++ \
            --with-arch=armv8-a \
            --disable-libgomp \
            --disable-libquadmath --disable-libssp --disable-libsanitizer)
    fi
    # libstdc++/libgcc 必须按 sysroot（glibc 2.31）重建，避免宿主预编译库引入
    # __isoc23_* / arc4random 等板上没有的符号。
    (cd "$GCC_BUILD" && make -j"$JOBS" MAKEINFO=true all-gcc all-target-libstdc++-v3 all-target-libgcc \
        && make MAKEINFO=true install-gcc install-target-libstdc++-v3 install-target-libgcc)
    echo "[toolchain] 完成 → $GCC_PREFIX"
}

do_build() {
    [[ "$FORCE" == 1 && -d "$ROOT/build-arm64" ]] && { echo "[build] --force：删旧重建"; rm -rf "$ROOT/build-arm64"; }
    echo "[build] cmake configure + build → build-arm64/"
    cmake -S "$ROOT" -B "$ROOT/build-arm64" \
        -DCMAKE_TOOLCHAIN_FILE="$ROOT/cmake/toolchain-aarch64.cmake" \
        -DCMAKE_BUILD_TYPE=Release
    cmake --build "$ROOT/build-arm64" -j"$JOBS"
    echo "[build] 产物："
    for f in doll-hub doll-ai doll-net doll-stio doll-dialog doll-asr-bench; do
        file "$ROOT/build-arm64/tools/$f" | sed 's/^/  /'
    done
    echo "[build] glibc 版本上限（应 ≤ 2.31，板上 2.35 可运行）："
    for f in doll-hub doll-ai doll-net doll-stio doll-dialog doll-asr-bench; do
        printf '  %-12s %s\n' "$f" \
            "$(readelf --version-info "$ROOT/build-arm64/tools/$f" 2>/dev/null \
                | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1)"
    done
}

case "$STEP" in
    sysroot)   fetch_sysroot ;;
    binutils)  fetch_sysroot; fetch_binutils ;;
    toolchain) fetch_sysroot; fetch_binutils; fetch_toolchain ;;
    build)     do_build ;;
    all)       fetch_sysroot; fetch_binutils; fetch_toolchain; do_build ;;
    *) echo "用法: $0 [--force] [all|sysroot|binutils|toolchain|build]" >&2; exit 2 ;;
esac
