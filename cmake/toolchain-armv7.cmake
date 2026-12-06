# armv7 交叉编译工具链（计划 plan-epoll-backend.md T5.3；规格合流 plan-asr-tts-lite.md T0.2）
# 用法：cmake --preset <交叉 preset> 或
#   cmake -B build-arm -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-armv7.cmake
# 前置：自建交叉工具链 out/gcc-cross（GCC 13.3.0，--with-sysroot=sysroot）+ buster
# armhf sysroot/（T5.2）。Ubuntu apt 的 g++-13-arm-linux-gnueabihf 不能直接用（见下方说明）。

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR armv7l)

# sysroot：Debian buster armhf（glibc 2.28，与目标板 Debian 10 一致）
set(DOLL_ARM_SYSROOT "${CMAKE_CURRENT_LIST_DIR}/../sysroot")
if(NOT EXISTS "${DOLL_ARM_SYSROOT}/usr/include/stdio.h")
    message(FATAL_ERROR
        "armv7 sysroot 缺失或不完整: ${DOLL_ARM_SYSROOT}\n"
        "先按 plan-epoll-backend.md T5.2 从 archive.debian.org 取 buster armhf deb 解包（glibc/libc6-dev 等）。")
endif()
set(CMAKE_SYSROOT "${DOLL_ARM_SYSROOT}")

# 编译器：用自建交叉工具链（GCC 13.3.0 + buster sysroot 一体构建，见 T5.2 说明），
# 不能用 Ubuntu 的 g++-13-arm-linux-gnueabihf——它的 C++ 头（c++config.h 按 glibc 2.39
# 配置）与 sysroot 的 glibc 2.28 头不同源，会引用 pthread_cond_clockwait/__PTHREAD_SPINS
# 等 2.28 没有的符号；其 glibc 头（/usr/arm-linux-gnueabihf/include）也会抢在 sysroot 前。
set(DOLL_ARM_TOOLCHAIN_PREFIX "${CMAKE_CURRENT_LIST_DIR}/../out/gcc-cross")
if(NOT EXISTS "${DOLL_ARM_TOOLCHAIN_PREFIX}/bin/arm-linux-gnueabihf-g++")
    message(FATAL_ERROR
        "armv7 交叉工具链缺失: ${DOLL_ARM_TOOLCHAIN_PREFIX}/bin/arm-linux-gnueabihf-g++\n"
        "先按 plan-epoll-backend.md T5.1/T5.2 构建（GCC 13.3.0 --with-sysroot=sysroot）。")
endif()
set(CMAKE_C_COMPILER ${DOLL_ARM_TOOLCHAIN_PREFIX}/bin/arm-linux-gnueabihf-gcc)
set(CMAKE_CXX_COMPILER ${DOLL_ARM_TOOLCHAIN_PREFIX}/bin/arm-linux-gnueabihf-g++)
# 自建 gcc 的 -print-prog-name=as/ld 返回裸名（构建期 wrapper 安装时未带上），会调到
# 宿主 x86 as/ld（报 invalid -march= armv7-a+simd）。用 -B 烤进编译/链接命令，优先命中
# prefix/bin 里的交叉版 as/ld 符号链接（PATH 注入只在 configure 进程内有效，cmake
# --build 是新进程会丢，故不采用）。
set(DOLL_ARM_BIN_PREFIX_FLAG "-B${DOLL_ARM_TOOLCHAIN_PREFIX}/bin")

# armv7-a + NEON + hard-float（i.MX6ULL Cortex-A7）
set(CMAKE_C_FLAGS_INIT "-march=armv7-a -mfpu=neon -mfloat-abi=hard ${DOLL_ARM_BIN_PREFIX_FLAG}")
set(CMAKE_CXX_FLAGS_INIT "-march=armv7-a -mfpu=neon -mfloat-abi=hard ${DOLL_ARM_BIN_PREFIX_FLAG}")
# glibc 2.28 的 pthread 住独立 libpthread.so.0（2.34 才并入 libc），交叉链接须显式 -lpthread。
# 放 STANDARD_LIBRARIES（链接行末尾）而非 EXE_LINKER_FLAGS：Ubuntu 默认 --as-needed，
# 早于目标文件的 -lpthread 会被丢弃。
set(CMAKE_CXX_STANDARD_LIBRARIES_INIT "-lpthread")
set(CMAKE_EXE_LINKER_FLAGS_INIT
    "-static-libstdc++ -static-libgcc ${DOLL_ARM_BIN_PREFIX_FLAG} -L${DOLL_ARM_SYSROOT}/usr/lib/arm-linux-gnueabihf -L${DOLL_ARM_SYSROOT}/lib/arm-linux-gnueabihf")

# 只在 sysroot 里找库/头/包，防止误链 x86 宿主库；程序仍走宿主（cmake、nm 等）
set(CMAKE_FIND_ROOT_PATH "${DOLL_ARM_SYSROOT}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

