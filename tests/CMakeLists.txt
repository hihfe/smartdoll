list(APPEND CMAKE_MODULE_PATH ${Catch2_DIR})
include(Catch)

# 双后端回归（计划 T4.1）：base 用例按 uring 登记；每目标补一条 epoll 整跑。
# 注：catch_discover_tests 的发现脚本按 TEST_SPEC/EXTRA_ARGS 哈希（TEST_SUFFIX/PROPERTIES
# 不参与），同目标二次调用会互相覆盖，故 epoll 侧用整跑 add_test 保持双后端全量。
function(doll_discover target)
    catch_discover_tests(${target} PROPERTIES ENVIRONMENT "DOLL_DISP_BACKEND=uring")
    add_test(NAME ${target}_epoll COMMAND $<TARGET_FILE:${target}>)
    set_tests_properties(${target}_epoll PROPERTIES
        ENVIRONMENT "DOLL_DISP_BACKEND=epoll"
        WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endfunction()

set(DOLL_TEST_LIBS doll_contracts Catch2::Catch2WithMain)
set(DOLL_WHITEBOX_INCLUDES
    ${CMAKE_SOURCE_DIR}/src/01-dispatcher
    ${CMAKE_SOURCE_DIR}/src/04-timer
    ${CMAKE_SOURCE_DIR}/src/02-ipc
    ${CMAKE_SOURCE_DIR}/src/05-device-io
    ${CMAKE_SOURCE_DIR}/src/06-ai
    ${CMAKE_SOURCE_DIR}/src/07-bionic
    ${CMAKE_SOURCE_DIR}/src/biz-bionic
    ${CMAKE_SOURCE_DIR}/src/03-net)

add_executable(test_with unit/test_with.cc)
target_link_libraries(test_with PRIVATE ${DOLL_TEST_LIBS} disp)
target_include_directories(test_with PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
doll_discover(test_with)

add_executable(test_log unit/test_log.cc)
target_link_libraries(test_log PRIVATE ${DOLL_TEST_LIBS})
doll_discover(test_log)

add_executable(test_contracts unit/test_contracts.cc)
target_link_libraries(test_contracts PRIVATE ${DOLL_TEST_LIBS})
doll_discover(test_contracts)

add_executable(test_net_contracts unit/test_net_contracts.cc)
target_link_libraries(test_net_contracts PRIVATE ${DOLL_TEST_LIBS})
doll_discover(test_net_contracts)

add_executable(test_net_http_pure unit/test_net_http_pure.cc)
target_link_libraries(test_net_http_pure PRIVATE ${DOLL_TEST_LIBS} net03)
target_include_directories(test_net_http_pure PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_net_http_pure)

add_executable(test_net_frame_pure unit/test_net_frame_pure.cc)
target_link_libraries(test_net_frame_pure PRIVATE ${DOLL_TEST_LIBS} net03)
target_include_directories(test_net_frame_pure PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_net_frame_pure)

add_executable(test_net_rpc_pure unit/test_net_rpc_pure.cc)
target_link_libraries(test_net_rpc_pure PRIVATE ${DOLL_TEST_LIBS} net03)
target_include_directories(test_net_rpc_pure PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_net_rpc_pure)

add_executable(test_net_http_mech mech/test_net_http_mech.cc)
target_link_libraries(test_net_http_mech PRIVATE ${DOLL_TEST_LIBS} net03 ipc tmr disp doll_vendor)
target_include_directories(test_net_http_mech PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}                # common/fixture.h
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_net_http_mech)

add_executable(test_net_terminal_mech mech/test_net_terminal_mech.cc)
target_link_libraries(test_net_terminal_mech PRIVATE ${DOLL_TEST_LIBS} net03 ipc tmr disp)
target_include_directories(test_net_terminal_mech PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_net_terminal_mech)

add_executable(test_disp_pure unit/test_disp_pure.cc)
target_link_libraries(test_disp_pure PRIVATE ${DOLL_TEST_LIBS} disp)
target_include_directories(test_disp_pure PRIVATE ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_disp_pure)

add_executable(test_disp_mech mech/test_disp_mech.cc)
target_link_libraries(test_disp_mech PRIVATE ${DOLL_TEST_LIBS} disp)
target_include_directories(test_disp_mech PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}                # common/fixture.h
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_disp_mech)

add_executable(test_disp_backend_mech mech/test_disp_backend_mech.cc)
target_link_libraries(test_disp_backend_mech PRIVATE ${DOLL_TEST_LIBS} disp)
target_include_directories(test_disp_backend_mech PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}                # common/fixture.h
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_disp_backend_mech)

add_executable(test_tmr_pure unit/test_tmr_pure.cc)
target_link_libraries(test_tmr_pure PRIVATE ${DOLL_TEST_LIBS} tmr)
target_include_directories(test_tmr_pure PRIVATE ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_tmr_pure)

add_executable(test_tmr_mech mech/test_tmr_mech.cc)
target_link_libraries(test_tmr_mech PRIVATE ${DOLL_TEST_LIBS} tmr)
target_include_directories(test_tmr_mech PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_tmr_mech)

add_executable(test_ipc_pure unit/test_ipc_pure.cc)
target_link_libraries(test_ipc_pure PRIVATE ${DOLL_TEST_LIBS} ipc)
target_include_directories(test_ipc_pure PRIVATE ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_ipc_pure)

add_executable(test_ipc_mech mech/test_ipc_mech.cc)
target_link_libraries(test_ipc_mech PRIVATE ${DOLL_TEST_LIBS} ipc tmr disp)
target_include_directories(test_ipc_mech PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}                # common/fixture.h
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_ipc_mech)

add_executable(test_ipc_xproc mech/test_ipc_xproc.cc)
target_link_libraries(test_ipc_xproc PRIVATE ${DOLL_TEST_LIBS} ipc tmr disp)
target_include_directories(test_ipc_xproc PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}                # common/fixture.h
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_ipc_xproc)

add_executable(test_stio_pure unit/test_stio_pure.cc)
target_link_libraries(test_stio_pure PRIVATE ${DOLL_TEST_LIBS} stio)
target_include_directories(test_stio_pure PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}                # common/fake_pcm.h
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_stio_pure)

add_executable(test_stio_mech mech/test_stio_mech.cc)
target_link_libraries(test_stio_mech PRIVATE ${DOLL_TEST_LIBS} stio ipc tmr disp)
target_include_directories(test_stio_mech PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}                # common/fixture.h / common/fake_pcm.h
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_stio_mech)

add_executable(test_motor_pure unit/test_motor_pure.cc)
target_link_libraries(test_motor_pure PRIVATE ${DOLL_TEST_LIBS} txio)
target_include_directories(test_motor_pure PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_motor_pure)

add_executable(test_motor_mech mech/test_motor_mech.cc)
target_link_libraries(test_motor_mech PRIVATE ${DOLL_TEST_LIBS} bio txio ipc tmr disp)
target_include_directories(test_motor_mech PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_motor_mech)

add_executable(test_txio_pure unit/test_txio_pure.cc)
target_link_libraries(test_txio_pure PRIVATE ${DOLL_TEST_LIBS} txio)
target_include_directories(test_txio_pure PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}                # common/fake_device.h
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_txio_pure)

add_executable(test_txio_mech mech/test_txio_mech.cc)
target_link_libraries(test_txio_mech PRIVATE ${DOLL_TEST_LIBS} txio ipc tmr disp)
target_include_directories(test_txio_mech PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}                # common/fixture.h / common/fake_device.h
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_txio_mech)

add_executable(test_ai_contracts unit/test_ai_contracts.cc)
target_link_libraries(test_ai_contracts PRIVATE ${DOLL_TEST_LIBS} ai06)
target_include_directories(test_ai_contracts PRIVATE ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_ai_contracts)

add_executable(test_ai_rpc_pure unit/test_ai_rpc_pure.cc)
target_link_libraries(test_ai_rpc_pure PRIVATE ${DOLL_TEST_LIBS} ai06)
target_include_directories(test_ai_rpc_pure PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_ai_rpc_pure)

add_executable(test_ai_pure unit/test_ai_pure.cc)
target_link_libraries(test_ai_pure PRIVATE ${DOLL_TEST_LIBS} ai06)
target_include_directories(test_ai_pure PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_ai_pure)

add_executable(test_ai_ipc_mech mech/test_ai_ipc_mech.cc)
target_link_libraries(test_ai_ipc_mech PRIVATE ${DOLL_TEST_LIBS} ai06 ipc tmr disp)
target_include_directories(test_ai_ipc_mech PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_ai_ipc_mech)

add_executable(test_ai_mech mech/test_ai_mech.cc)
target_link_libraries(test_ai_mech PRIVATE ${DOLL_TEST_LIBS} ai06 ipc tmr disp)
target_include_directories(test_ai_mech PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_ai_mech)

add_executable(test_ai_sherpa mech/test_ai_sherpa.cc)
target_link_libraries(test_ai_sherpa PRIVATE ${DOLL_TEST_LIBS} ai06 doll_apps)
target_include_directories(test_ai_sherpa PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${DOLL_WHITEBOX_INCLUDES})
target_compile_definitions(test_ai_sherpa PRIVATE
    DOLL_TEST_DATA_DIR="${CMAKE_SOURCE_DIR}/data")
# 真机用例按环境变量选择是否执行：全 skipped 时 Catch2 返回 4，CTest 视为跳过而非失败。
add_test(NAME test_ai_sherpa COMMAND test_ai_sherpa)
# 真机模型常以仓库根相对路径传入（vendor/sherpa/models/...）；工作目录固定到源码根。
set_tests_properties(test_ai_sherpa PROPERTIES
    SKIP_RETURN_CODE 4
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    LABELS "integration;sherpa"
    RESOURCE_LOCK sherpa)

add_executable(test_sherpa_pick unit/test_sherpa_pick.cc)
target_link_libraries(test_sherpa_pick PRIVATE ${DOLL_TEST_LIBS} doll_apps)
doll_discover(test_sherpa_pick)

add_executable(test_ai_options unit/test_ai_options.cc)
target_link_libraries(test_ai_options PRIVATE ${DOLL_TEST_LIBS} doll_apps)
doll_discover(test_ai_options)

add_executable(test_async_engines unit/test_async_engines.cc)
target_link_libraries(test_async_engines PRIVATE ${DOLL_TEST_LIBS} doll_apps)
doll_discover(test_async_engines)

add_executable(test_alsa_config unit/test_alsa_config.cc)
target_link_libraries(test_alsa_config PRIVATE ${DOLL_TEST_LIBS} doll_apps)
doll_discover(test_alsa_config)

add_executable(test_ai_client_pure unit/test_ai_client_pure.cc)
target_link_libraries(test_ai_client_pure PRIVATE ${DOLL_TEST_LIBS} ai06)
target_include_directories(test_ai_client_pure PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_ai_client_pure)

add_executable(test_ai_client_mech mech/test_ai_client_mech.cc)
target_link_libraries(test_ai_client_mech PRIVATE ${DOLL_TEST_LIBS} ai06 ipc tmr disp)
target_include_directories(test_ai_client_mech PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_ai_client_mech)

add_executable(test_dlg_pure unit/test_dlg_pure.cc)
target_link_libraries(test_dlg_pure PRIVATE ${DOLL_TEST_LIBS} dlg)
target_include_directories(test_dlg_pure PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${DOLL_WHITEBOX_INCLUDES}
    ${CMAKE_SOURCE_DIR}/src/biz-dialog)
doll_discover(test_dlg_pure)

add_executable(test_dlg_mech mech/test_dlg_mech.cc)
target_link_libraries(test_dlg_mech PRIVATE ${DOLL_TEST_LIBS} dlg ai06 ipc tmr disp)
target_include_directories(test_dlg_mech PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${DOLL_WHITEBOX_INCLUDES}
    ${CMAKE_SOURCE_DIR}/src/biz-dialog)
doll_discover(test_dlg_mech)

add_executable(test_bio_pure unit/test_bio_pure.cc)
target_link_libraries(test_bio_pure PRIVATE ${DOLL_TEST_LIBS} bio)
target_include_directories(test_bio_pure PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_bio_pure)

add_executable(test_bio_mech mech/test_bio_mech.cc)
target_link_libraries(test_bio_mech PRIVATE ${DOLL_TEST_LIBS} bio txio ipc tmr disp)
target_include_directories(test_bio_mech PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_bio_mech)

add_executable(test_bionic_pure unit/test_bionic_pure.cc)
target_link_libraries(test_bionic_pure PRIVATE ${DOLL_TEST_LIBS} bionic)
target_include_directories(test_bionic_pure PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_bionic_pure)

add_executable(test_bionic_mech mech/test_bionic_mech.cc)
target_link_libraries(test_bionic_mech PRIVATE ${DOLL_TEST_LIBS} bionic bio txio ipc tmr disp)
target_include_directories(test_bionic_mech PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_bionic_mech)

add_executable(test_pollany unit/test_pollany.cc)
target_link_libraries(test_pollany PRIVATE ${DOLL_TEST_LIBS})
doll_discover(test_pollany)

add_executable(test_wav_io unit/test_wav_io.cc)
target_link_libraries(test_wav_io PRIVATE ${DOLL_TEST_LIBS} doll_wav)
target_include_directories(test_wav_io PRIVATE ${CMAKE_SOURCE_DIR}/tools)
doll_discover(test_wav_io)

add_executable(test_wav_shell mech/test_wav_shell.cc)
target_link_libraries(test_wav_shell PRIVATE ${DOLL_TEST_LIBS} doll_wav)
target_include_directories(test_wav_shell PRIVATE ${CMAKE_SOURCE_DIR}/tools)
doll_discover(test_wav_shell)

add_executable(test_hub_mech mech/test_hub_mech.cc)
target_link_libraries(test_hub_mech PRIVATE ${DOLL_TEST_LIBS} doll_apps ipc tmr disp)
target_include_directories(test_hub_mech PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${DOLL_WHITEBOX_INCLUDES})
doll_discover(test_hub_mech)

add_test(NAME e2e_dialog_mock
         COMMAND ${CMAKE_SOURCE_DIR}/tests/e2e/dialog_mock.sh
                 $<TARGET_FILE:doll-hub> ${CMAKE_BINARY_DIR}/e2e-out)
set_tests_properties(e2e_dialog_mock PROPERTIES
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    TIMEOUT 60)

# 双后端 e2e（计划 T4.3）
add_test(NAME e2e_dialog_mock_epoll
         COMMAND ${CMAKE_SOURCE_DIR}/tests/e2e/dialog_mock.sh
                 $<TARGET_FILE:doll-hub> ${CMAKE_BINARY_DIR}/e2e-out-epoll)
set_tests_properties(e2e_dialog_mock_epoll PROPERTIES
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    TIMEOUT 60
    ENVIRONMENT "DOLL_DISP_BACKEND=epoll")

add_test(NAME e2e_dialog_wake_mock
         COMMAND ${CMAKE_SOURCE_DIR}/tests/e2e/dialog_wake_mock.sh
                 $<TARGET_FILE:doll-hub> ${CMAKE_BINARY_DIR}/e2e-wake-out)
set_tests_properties(e2e_dialog_wake_mock PROPERTIES
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    TIMEOUT 60)

add_test(NAME e2e_dialog_wake_mock_epoll
         COMMAND ${CMAKE_SOURCE_DIR}/tests/e2e/dialog_wake_mock.sh
                 $<TARGET_FILE:doll-hub> ${CMAKE_BINARY_DIR}/e2e-wake-out-epoll)
set_tests_properties(e2e_dialog_wake_mock_epoll PROPERTIES
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    TIMEOUT 60
    ENVIRONMENT "DOLL_DISP_BACKEND=epoll")

add_test(NAME e2e_dialog_real
         COMMAND ${CMAKE_SOURCE_DIR}/tests/e2e/dialog_real.sh
                 $<TARGET_FILE:doll-hub> ${CMAKE_BINARY_DIR}/e2e-real-out)
set_tests_properties(e2e_dialog_real PROPERTIES
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    TIMEOUT 180
    SKIP_RETURN_CODE 77
    LABELS "integration;sherpa"
    RESOURCE_LOCK sherpa)

add_test(NAME e2e_dialog_llm_wire
         COMMAND ${CMAKE_SOURCE_DIR}/tests/e2e/dialog_llm_wire.sh
                 $<TARGET_FILE:doll-hub> ${CMAKE_BINARY_DIR}/e2e-llm-wire-out)
set_tests_properties(e2e_dialog_llm_wire PROPERTIES
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    TIMEOUT 90)

add_test(NAME e2e_dialog_speaker
         COMMAND ${CMAKE_SOURCE_DIR}/tests/e2e/dialog_speaker.sh
                 $<TARGET_FILE:doll-hub> ${CMAKE_BINARY_DIR}/e2e-speaker-out)
set_tests_properties(e2e_dialog_speaker PROPERTIES
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    TIMEOUT 90)

add_test(NAME e2e_dialog_speaker_hw
         COMMAND ${CMAKE_SOURCE_DIR}/tests/e2e/dialog_speaker_hw.sh
                 $<TARGET_FILE:doll-hub> ${CMAKE_BINARY_DIR}/e2e-speaker-hw-out)
set_tests_properties(e2e_dialog_speaker_hw PROPERTIES
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    TIMEOUT 90
    SKIP_RETURN_CODE 77
    LABELS "integration;alsa")

add_test(NAME e2e_dialog_mic_hw
         COMMAND ${CMAKE_SOURCE_DIR}/tests/e2e/dialog_mic_hw.sh
                 $<TARGET_FILE:doll-hub> ${CMAKE_BINARY_DIR}/e2e-mic-hw-out)
set_tests_properties(e2e_dialog_mic_hw PROPERTIES
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    TIMEOUT 30
    SKIP_RETURN_CODE 77
    LABELS "integration;alsa")

add_test(NAME e2e_dialog_llm_real
         COMMAND ${CMAKE_SOURCE_DIR}/tests/e2e/dialog_llm_real.sh
                 $<TARGET_FILE:doll-hub> ${CMAKE_BINARY_DIR}/e2e-llm-real-out)
set_tests_properties(e2e_dialog_llm_real PROPERTIES
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    TIMEOUT 300
    SKIP_RETURN_CODE 77
    LABELS "integration;llm"
    RESOURCE_LOCK llm)

# 板端反代形态：本地自签 TLS 上游 + Caddy，验证 key 注入与 SSE 不缓冲。
# 没取 Caddy 时返回 77（SKIP），不阻塞默认 ctest -LE integration。
add_test(NAME e2e_llm_proxy_caddy
         COMMAND ${CMAKE_SOURCE_DIR}/tests/e2e/llm_proxy_caddy.sh
                 ${CMAKE_SOURCE_DIR} ${CMAKE_BINARY_DIR}/e2e-llm-proxy-caddy)
set_tests_properties(e2e_llm_proxy_caddy PROPERTIES
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    TIMEOUT 60
    SKIP_RETURN_CODE 77
    LABELS "integration;llm"
    RESOURCE_LOCK llm)

add_executable(test_stio_events unit/test_stio_events.cc)
target_link_libraries(test_stio_events PRIVATE ${DOLL_TEST_LIBS} doll_apps)
target_include_directories(test_stio_events PRIVATE ${CMAKE_SOURCE_DIR}/tools/apps)
doll_discover(test_stio_events)
