cmake_minimum_required(VERSION 3.20)

# C++24 落地：g++-13 的 -std=c++23（要更新语言档时换 clang++-18 / -std=c++2c）
if(NOT DEFINED CMAKE_CXX_COMPILER AND NOT DEFINED ENV{CXX})
    set(CMAKE_CXX_COMPILER g++-13)
endif()

project(doll LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_compile_options(-Wall -Wextra)

# 测试：Catch2（系统包；无外网也能装）
# plan T5.5 决策：交叉构建跳过测试（CMAKE_CROSSCOMPILING 由 toolchain 文件置位），
# 正确性由 x64 双后端全量回归覆盖，板上另做冒烟。
set(DOLL_BUILD_TESTS_DEFAULT ON)
if(CMAKE_CROSSCOMPILING)
    set(DOLL_BUILD_TESTS_DEFAULT OFF)
endif()
option(DOLL_BUILD_TESTS "Build Catch2 tests (OFF for cross builds)" ${DOLL_BUILD_TESTS_DEFAULT})
if(DOLL_BUILD_TESTS)
    find_package(Catch2 3 REQUIRED)
endif()

# ===== 底座力学件（vendor/：无外网机器的引入形，见 vendor/README.md） =====
set(DOLL_SYSROOT ${CMAKE_CURRENT_SOURCE_DIR}/vendor/sysroot/usr)

# 目标板 RK3568 内核 4.19 无 io_uring（5.1 才引入），交叉构建一律不链 liburing，
# 01 自动走 epoll。x64 开发机仍按 vendor/sysroot 探测 liburing。
if(CMAKE_CROSSCOMPILING)
    set(URING_LIB "")
else()
    if(CMAKE_LIBRARY_ARCHITECTURE)
        set(DOLL_URING_LIB_DIR ${DOLL_SYSROOT}/lib/${CMAKE_LIBRARY_ARCHITECTURE})
    else()
        set(DOLL_URING_LIB_DIR ${DOLL_SYSROOT}/lib/x86_64-linux-gnu)
    endif()
    find_library(URING_LIB uring HINTS ${DOLL_URING_LIB_DIR} NO_DEFAULT_PATH)
endif()

add_library(doll_vendor INTERFACE)
target_include_directories(doll_vendor INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/vendor                    # BS_thread_pool.hpp
    ${DOLL_SYSROOT}/include                               # liburing.h
    ${DOLL_SYSROOT}/include/concurrentqueue               # moodycamel/concurrentqueue.h
)
if(URING_LIB)
    target_link_libraries(doll_vendor INTERFACE ${URING_LIB})
endif()

# 契约头（纯头文件库）：policy.h / media.h / with.h / disp.h / tmr.h
add_library(doll_contracts INTERFACE)
target_include_directories(doll_contracts INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(doll_contracts INTERFACE cxx_std_23)

# ===== 模块（M0 基础层） =====
add_library(disp STATIC src/01-dispatcher/disp.cc
                       src/01-dispatcher/disp_uring.cc
                       src/01-dispatcher/disp_epoll.cc)
target_link_libraries(disp PUBLIC doll_contracts PRIVATE doll_vendor)
target_include_directories(disp PRIVATE src/01-dispatcher)
# 有 liburing 的构建才编 uring 后端；没有时 make_uring 返回空，由选择器给出明确错误
if(URING_LIB)
    target_compile_definitions(disp PRIVATE DOLL_HAS_URING=1)
endif()

add_library(tmr STATIC src/04-timer/tmr.cc)
target_link_libraries(tmr PUBLIC doll_contracts PRIVATE doll_vendor disp)
target_include_directories(tmr PRIVATE src/04-timer)

add_library(ipc STATIC src/02-ipc/ipc.cc)
# disp/tmr 公开传导：ipc.cc 调 01/01 门面（post/submit_op/open_pipe、tmr::after/cancel），
# 静态库消费方（测试/上层）需一并链上
target_link_libraries(ipc PUBLIC doll_contracts disp tmr PRIVATE doll_vendor)
target_include_directories(ipc PRIVATE src/02-ipc)

# 流式设备（PCM 壳走 ALSA；采集/播放线程不占 01 申请单账本）
find_library(ASOUND_LIB asound REQUIRED)
add_library(stio STATIC src/05-device-io/stio.cc)
target_link_libraries(stio PUBLIC doll_contracts disp ipc PRIVATE doll_vendor ${ASOUND_LIB})
target_include_directories(stio PRIVATE src/05-device-io)

# 事务/事件设备（DeviceShell 注入缝；阻塞 ioctl 经 01 线程池代跑，看门狗挂 04）
add_library(txio STATIC src/05-device-io/txio.cc src/05-device-io/drv2605l.cc
                   src/05-device-io/linux_i2c.cc)
target_link_libraries(txio PUBLIC doll_contracts disp tmr ipc PRIVATE doll_vendor)
target_include_directories(txio PRIVATE src/05-device-io)

# 05 可选真壳：c-periphery（无库时 default_device_factory 返回空，测试用 fake 注入）
option(DOLL_WITH_PERIPHERY "Build txio libperiphery shell when c-periphery is found" ON)
find_path(PERIPHERY_INCLUDE_DIR NAMES periphery/i2c.h i2c.h)
find_library(PERIPHERY_LIB NAMES periphery)
foreach(periphery_var PERIPHERY_INCLUDE_DIR PERIPHERY_LIB)
    if(NOT ${periphery_var})
        unset(${periphery_var} CACHE)
    endif()
endforeach()
if(DOLL_WITH_PERIPHERY AND PERIPHERY_INCLUDE_DIR AND PERIPHERY_LIB)
    target_sources(txio PRIVATE src/05-device-io/periphery_shell.cc)
    target_compile_definitions(txio PRIVATE DOLL_WITH_PERIPHERY=1)
    target_include_directories(txio PRIVATE ${PERIPHERY_INCLUDE_DIR})
    target_link_libraries(txio PRIVATE ${PERIPHERY_LIB})
    message(STATUS "05 devio: c-periphery shell enabled (${PERIPHERY_LIB})")
else()
    message(STATUS "05 devio: c-periphery shell disabled (fake/injected shells only)")
endif()

# 网络域（03：HTTP/1.1 明文客户端纯函数 + P2 连接状态机 / 02 RPC 对端半边）
add_library(net03 STATIC src/03-net/http.cc src/03-net/net.cc src/03-net/rpc.cc
                        src/03-net/terminal.cc)
# disp/tmr/ipc 公开传导：net.cc 调 01/04/02 门面，静态库消费方（测试/上层）需一并链上
target_link_libraries(net03 PUBLIC doll_contracts disp tmr ipc PRIVATE doll_vendor)
target_include_directories(net03 PRIVATE src/03-net)

# AI 域（ASR/TTS/LLM 引擎经注入缝；sherpa-onnx 真机壳可选用）
set(DOLL_SHERPA_ROOT "" CACHE PATH "sherpa-onnx root containing include/ and lib/")
option(DOLL_WITH_SHERPA "Build sherpa-onnx ASR/TTS engines when the library is found" ON)

# 库落点按目标架构选：x64 → vendor/sherpa/lib，
# aarch64（RK3568 交叉）→ vendor/sherpa/lib-aarch64（fetch_sherpa.sh --arch aarch64）。
set(SHERPA_LIB_HINTS ${CMAKE_CURRENT_SOURCE_DIR}/vendor/sherpa/lib)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)")
    set(SHERPA_LIB_HINTS ${CMAKE_CURRENT_SOURCE_DIR}/vendor/sherpa/lib-aarch64)
endif()
# 交叉构建（FIND_ROOT_PATH_MODE=ONLY）会把绝对 HINT 重根到 sysroot 内而探不到——
# 故禁用重根并禁默认路径回落：只认显式落点，防误链宿主 x86 库；非交叉时选项为空，行为不变。
set(SHERPA_FIND_OPTS "")
if(CMAKE_CROSSCOMPILING)
    set(SHERPA_FIND_OPTS NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
endif()

find_path(SHERPA_INCLUDE_DIR sherpa-onnx-c-api.h
    HINTS ${DOLL_SHERPA_ROOT}/include
          ${CMAKE_CURRENT_SOURCE_DIR}/vendor/sherpa/include
    ${SHERPA_FIND_OPTS})
find_library(SHERPA_C_API_LIB NAMES sherpa-onnx-c-api
    HINTS ${DOLL_SHERPA_ROOT}/lib
          ${SHERPA_LIB_HINTS}
    ${SHERPA_FIND_OPTS})
find_library(SHERPA_ORT_LIB NAMES onnxruntime
    HINTS ${DOLL_SHERPA_ROOT}/lib
          ${SHERPA_LIB_HINTS}
    ${SHERPA_FIND_OPTS})

# 未找到时不缓存 NOTFOUND：用户先 configure、后放库再 configure 也能重新探测。
foreach(sherpa_var SHERPA_INCLUDE_DIR SHERPA_C_API_LIB SHERPA_ORT_LIB)
    if(NOT ${sherpa_var})
        unset(${sherpa_var} CACHE)
    endif()
endforeach()

if(DOLL_WITH_SHERPA AND SHERPA_INCLUDE_DIR AND SHERPA_C_API_LIB AND SHERPA_ORT_LIB)
    set(DOLL_SHERPA_FOUND ON)
    message(STATUS "06 AI: sherpa-onnx engines enabled (${SHERPA_C_API_LIB})")
elseif(DOLL_WITH_SHERPA)
    set(DOLL_SHERPA_FOUND OFF)
    if(DOLL_SHERPA_ROOT)
        set(_sherpa_probe_root "DOLL_SHERPA_ROOT=${DOLL_SHERPA_ROOT}；")
    else()
        set(_sherpa_probe_root "")
    endif()
    message(WARNING "06 AI: DOLL_WITH_SHERPA=ON 但未找到 sherpa-onnx（include=${SHERPA_INCLUDE_DIR} "
        "c_api=${SHERPA_C_API_LIB} ort=${SHERPA_ORT_LIB}）——将编译桩工厂，ASR/TTS 一律返回 kEngine。\n"
        "  探测落点：${_sherpa_probe_root}vendor/sherpa/include 与 ${SHERPA_LIB_HINTS}\n"
        "  获取：tools/fetch_sherpa.sh（x64）或 tools/fetch_sherpa.sh --arch aarch64（交叉）")
else()
    set(DOLL_SHERPA_FOUND OFF)
    message(STATUS "06 AI: sherpa-onnx engines disabled by DOLL_WITH_SHERPA=OFF (stub factories return kEngine)")
endif()

# aarch64 官方 sherpa 库只要求 GLIBC_2.17 / GLIBCXX_3.4.19，板上 glibc 2.35 直接可跑，无需额外改写。

add_library(ai06 STATIC src/06-ai/ai.cc src/06-ai/ai_rpc.cc src/06-ai/ai_client.cc
                        src/06-ai/mock_engines.cc)
target_link_libraries(ai06 PUBLIC doll_contracts disp tmr ipc net03 PRIVATE doll_vendor)
target_include_directories(ai06 PRIVATE src/06-ai)

if(DOLL_SHERPA_FOUND)
    target_sources(ai06 PRIVATE src/06-ai/sherpa.cc)
    target_compile_definitions(ai06 PRIVATE DOLL_WITH_SHERPA=1)
    target_include_directories(ai06 PRIVATE ${SHERPA_INCLUDE_DIR})
    target_link_libraries(ai06 PRIVATE ${SHERPA_C_API_LIB} ${SHERPA_ORT_LIB})
else()
    target_sources(ai06 PRIVATE src/06-ai/sherpa_stub.cc)
endif()

# 对话业务层（M2）：四步编排 / 拼句 / 多轮 / 打断
add_library(dlg STATIC src/biz-dialog/dlg.cc)
target_link_libraries(dlg PUBLIC doll_contracts disp tmr ipc ai06)
target_include_directories(dlg PRIVATE src/biz-dialog)

# 仿生设备服务层（M2）：五服务（触摸/呼吸/体温/动作/心跳）动词表 + 05 事务宿主
# 一期具体设备先 mock：宿主 txio::TxnIo 与假壳由装配处注入，服务代码不绑硬件。
add_library(bio STATIC src/07-bionic/bio.cc)
target_link_libraries(bio PUBLIC doll_contracts disp tmr ipc txio)
target_include_directories(bio PRIVATE src/07-bionic)

# 仿生行为层（M2，进程内与 07 同进程）：决策表/模式表 + 02 事件联动
add_library(bionic STATIC src/biz-bionic/bionic.cc)
target_link_libraries(bionic PUBLIC doll_contracts disp tmr ipc bio PRIVATE doll_vendor)
target_include_directories(bionic PRIVATE src/biz-bionic)

# ===== T3 文件出入口与四进程可执行 =====
add_library(doll_wav STATIC tools/audio/wav_io.cc tools/audio/wav_pcm_shell.cc)
target_link_libraries(doll_wav PUBLIC doll_contracts stio)
target_include_directories(doll_wav PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/tools)

add_library(doll_apps STATIC tools/apps/child_link.cc tools/apps/hub_relay.cc
                             tools/apps/stio_events.cc tools/apps/sherpa_pick.cc
                             tools/apps/async_engines.cc tools/apps/ai_options.cc
                             tools/apps/alsa_config.cc tools/apps/mock_devices.cc)
target_link_libraries(doll_apps PUBLIC doll_contracts disp tmr ipc)
target_include_directories(doll_apps PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/tools/apps)

add_executable(doll-ai tools/apps/ai_main.cc)
target_link_libraries(doll-ai PRIVATE doll_apps ai06 ipc tmr disp)
target_include_directories(doll-ai PRIVATE src/06-ai)

add_executable(doll-net tools/apps/net_main.cc)
target_link_libraries(doll-net PRIVATE doll_apps net03 ipc tmr disp doll_vendor)
target_include_directories(doll-net PRIVATE src/03-net)

add_executable(doll-stio tools/apps/stio_main.cc)
target_link_libraries(doll-stio PRIVATE doll_wav doll_apps stio ipc tmr disp ${ASOUND_LIB})

add_executable(doll-dialog tools/apps/dialog_main.cc)
target_link_libraries(doll-dialog PRIVATE doll_apps dlg ai06 ipc tmr disp)
target_include_directories(doll-dialog PRIVATE src/biz-dialog)

add_executable(doll-txio tools/apps/txio_main.cc)
target_link_libraries(doll-txio PRIVATE doll_apps txio ipc tmr disp)

add_executable(doll-bionic tools/apps/bionic_main.cc)
target_link_libraries(doll-bionic PRIVATE doll_apps bionic bio txio ipc tmr disp)
target_include_directories(doll-bionic PRIVATE src/07-bionic)

add_executable(doll-hub tools/apps/hub_main.cc)
target_link_libraries(doll-hub PRIVATE doll_apps ipc tmr disp)
target_include_directories(doll-hub PRIVATE src/02-ipc)

# ASR 单点基准：模型加载 / 每条 WAV RTF / 峰值 RSS
add_executable(doll-asr-bench tools/apps/asr_bench.cc)
target_link_libraries(doll-asr-bench PRIVATE doll_apps ai06 doll_wav)

# KWS 单点基准：唤醒词模型加载 / 逐拍 RTF / 命中序列 / 峰值 RSS
add_executable(doll-kws-bench tools/apps/kws_bench.cc)
target_link_libraries(doll-kws-bench PRIVATE doll_apps ai06 doll_wav)

set_target_properties(doll-ai doll-net doll-stio doll-dialog doll-hub doll-txio doll-bionic
    doll-asr-bench doll-kws-bench PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tools)

# 交叉构建（aarch64）不登记测试：Catch2 在 sysroot 内不可用，
# 且 e2e 脚本按宿主可执行文件编写；正确性由 x64 双后端全量覆盖，板上做冒烟。
if(DOLL_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
