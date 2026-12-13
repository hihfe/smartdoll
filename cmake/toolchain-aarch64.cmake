# aarch64 交叉编译工具链（目标板：RK3568 EVB1 / Linux 4.19 / glibc 2.35）
# 用法：
#   cmake -B build-arm64 -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-aarch64.cmake -DCMAKE_BUILD_TYPE=Release
# 前置：tools/build_arm64.sh sysroot binutils toolchain
#
# 目标板：aarch64（4×Cortex-A55），Buildroot glibc 2.35，内核 4.19（无 io_uring，01 走 epoll）。
# sysroot：Debian bullseye arm64（glibc 2.31），低于板上 2.35，前向兼容。
# 工具链：自建 GCC 13.3.0 + binutils 2.42，--with-sysroot=sysroot-aarch64。
# 注意：不能用 Ubuntu 24.04 的 g++-13-aarch64-linux-gnu——其预编译 libstdc++
# 按 glibc 2.39 构建，会引入 GLIBC_2.36/2.38 符号，板上 2.35 无法装载。

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

# sysroot：Debian bullseye arm64（glibc 2.31）
set(DOLL_AARCH64_SYSROOT "${CMAKE_CURRENT_LIST_DIR}/../sysroot-aarch64")
if(NOT EXISTS "${DOLL_AARCH64_SYSROOT}/usr/include/stdio.h")
    message(FATAL_ERROR
        "aarch64 sysroot 缺失或不完整: ${DOLL_AARCH64_SYSROOT}\n"
        "先运行 tools/build_arm64.sh sysroot。")
endif()
set(CMAKE_SYSROOT "${DOLL_AARCH64_SYSROOT}")

# 编译器：自建 toolchain（GCC 13.3.0 + binutils 2.42）
set(DOLL_AARCH64_TOOLCHAIN_PREFIX "${CMAKE_CURRENT_LIST_DIR}/../out/gcc-cross-aarch64")
if(NOT EXISTS "${DOLL_AARCH64_TOOLCHAIN_PREFIX}/bin/aarch64-linux-gnu-g++")
    message(FATAL_ERROR
        "aarch64 交叉工具链缺失: ${DOLL_AARCH64_TOOLCHAIN_PREFIX}/bin/aarch64-linux-gnu-g++\n"
        "先运行 tools/build_arm64.sh binutils toolchain。")
endif()
set(CMAKE_C_COMPILER ${DOLL_AARCH64_TOOLCHAIN_PREFIX}/bin/aarch64-linux-gnu-gcc)
set(CMAKE_CXX_COMPILER ${DOLL_AARCH64_TOOLCHAIN_PREFIX}/bin/aarch64-linux-gnu-g++)

# 自建工具链的 as/ld 在 prefix/bin；用 -B 烤进编译/链接命令，
# 避免 cmake --build 新进程丢掉 PATH 后调到宿主 x86 as/ld。
set(DOLL_AARCH64_BIN_PREFIX_FLAG "-B${DOLL_AARCH64_TOOLCHAIN_PREFIX}/bin")

# RK3568：4×Cortex-A55（ARMv8.2-A）。-mcpu 让 GCC 选对调度与指令集。
set(CMAKE_C_FLAGS_INIT "-mcpu=cortex-a55 ${DOLL_AARCH64_BIN_PREFIX_FLAG}")
set(CMAKE_CXX_FLAGS_INIT "-mcpu=cortex-a55 -fvisibility=hidden -fvisibility-inlines-hidden ${DOLL_AARCH64_BIN_PREFIX_FLAG}")

# glibc 2.31 的 pthread 仍是独立库（2.34 才并入 libc），链接须显式 -lpthread。
# 放 STANDARD_LIBRARIES（链接行末尾），避免 --as-needed 丢弃。
set(CMAKE_C_STANDARD_LIBRARIES_INIT "-lpthread -ldl")
set(CMAKE_CXX_STANDARD_LIBRARIES_INIT "-lpthread -ldl")

# 静态链 libstdc++/libgcc：板上 libstdc++ 是 GCC 10.3（6.0.28），不提供 C++23 运行时；
# 静态链后板上无需升级 libstdc++，也不会影响板上其它程序。
# --exclude-libs,ALL：不把静态 libstdc++ 符号导出到动态符号表，避免对 sherpa/onnxruntime
# 自带的 libstdc++.so.6 产生符号插桩（C API 边界不交换 C++ 对象）。
# rpath-link：libasound.so 间接依赖 libdl.so.2，交叉链接时需显式告诉 ld 去 sysroot 找。
set(CMAKE_EXE_LINKER_FLAGS_INIT
    "-static-libstdc++ -static-libgcc -Wl,--exclude-libs,ALL ${DOLL_AARCH64_BIN_PREFIX_FLAG} -Wl,-rpath-link,${DOLL_AARCH64_SYSROOT}/usr/lib/aarch64-linux-gnu:${DOLL_AARCH64_SYSROOT}/lib/aarch64-linux-gnu -L${DOLL_AARCH64_SYSROOT}/usr/lib/aarch64-linux-gnu -L${DOLL_AARCH64_SYSROOT}/lib/aarch64-linux-gnu")

# 只在 sysroot 里找库/头/包，防止误链宿主 x86 库；程序仍走宿主（cmake、nm 等）。
set(CMAKE_FIND_ROOT_PATH "${DOLL_AARCH64_SYSROOT}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
