list(APPEND CMAKE_MODULE_PATH ${Catch2_DIR})
include(Catch)

set(DOLL_TEST_LIBS doll_contracts Catch2::Catch2WithMain)
set(DOLL_WHITEBOX_INCLUDES
    ${CMAKE_SOURCE_DIR}/src/01-dispatcher
    ${CMAKE_SOURCE_DIR}/src/04-timer
    ${CMAKE_SOURCE_DIR}/src/02-ipc
    ${CMAKE_SOURCE_DIR}/src/05-device-io
    ${CMAKE_SOURCE_DIR}/src/06-ai)

add_executable(test_with unit/test_with.cc)
target_link_libraries(test_with PRIVATE ${DOLL_TEST_LIBS})
catch_discover_tests(test_with)

add_executable(test_contracts unit/test_contracts.cc)
target_link_libraries(test_contracts PRIVATE ${DOLL_TEST_LIBS})
catch_discover_tests(test_contracts)

add_executable(test_disp_pure unit/test_disp_pure.cc)
target_link_libraries(test_disp_pure PRIVATE ${DOLL_TEST_LIBS} disp)
target_include_directories(test_disp_pure PRIVATE ${DOLL_WHITEBOX_INCLUDES})
catch_discover_tests(test_disp_pure)

add_executable(test_disp_mech mech/test_disp_mech.cc)
target_link_libraries(test_disp_mech PRIVATE ${DOLL_TEST_LIBS} disp)
target_include_directories(test_disp_mech PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}                # common/fixture.h
    ${DOLL_WHITEBOX_INCLUDES})
catch_discover_tests(test_disp_mech)

add_executable(test_tmr_pure unit/test_tmr_pure.cc)
target_link_libraries(test_tmr_pure PRIVATE ${DOLL_TEST_LIBS} tmr)
target_include_directories(test_tmr_pure PRIVATE ${DOLL_WHITEBOX_INCLUDES})
catch_discover_tests(test_tmr_pure)

add_executable(test_tmr_mech mech/test_tmr_mech.cc)
target_link_libraries(test_tmr_mech PRIVATE ${DOLL_TEST_LIBS} tmr)
target_include_directories(test_tmr_mech PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${DOLL_WHITEBOX_INCLUDES})
catch_discover_tests(test_tmr_mech)

add_executable(test_ipc_pure unit/test_ipc_pure.cc)
target_link_libraries(test_ipc_pure PRIVATE ${DOLL_TEST_LIBS} ipc)
target_include_directories(test_ipc_pure PRIVATE ${DOLL_WHITEBOX_INCLUDES})
catch_discover_tests(test_ipc_pure)

add_executable(test_ipc_mech mech/test_ipc_mech.cc)
target_link_libraries(test_ipc_mech PRIVATE ${DOLL_TEST_LIBS} ipc tmr disp)
target_include_directories(test_ipc_mech PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}                # common/fixture.h
    ${DOLL_WHITEBOX_INCLUDES})
catch_discover_tests(test_ipc_mech)

add_executable(test_stio_pure unit/test_stio_pure.cc)
target_link_libraries(test_stio_pure PRIVATE ${DOLL_TEST_LIBS} stio)
target_include_directories(test_stio_pure PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}                # common/fake_pcm.h
    ${DOLL_WHITEBOX_INCLUDES})
catch_discover_tests(test_stio_pure)

add_executable(test_stio_mech mech/test_stio_mech.cc)
target_link_libraries(test_stio_mech PRIVATE ${DOLL_TEST_LIBS} stio ipc tmr disp)
target_include_directories(test_stio_mech PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}                # common/fixture.h / common/fake_pcm.h
    ${DOLL_WHITEBOX_INCLUDES})
catch_discover_tests(test_stio_mech)

add_executable(test_ai_contracts unit/test_ai_contracts.cc)
target_link_libraries(test_ai_contracts PRIVATE ${DOLL_TEST_LIBS} ai06)
target_include_directories(test_ai_contracts PRIVATE ${DOLL_WHITEBOX_INCLUDES})
catch_discover_tests(test_ai_contracts)

add_executable(test_ai_pure unit/test_ai_pure.cc)
target_link_libraries(test_ai_pure PRIVATE ${DOLL_TEST_LIBS} ai06)
target_include_directories(test_ai_pure PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${DOLL_WHITEBOX_INCLUDES})
catch_discover_tests(test_ai_pure)

add_executable(test_ai_mech mech/test_ai_mech.cc)
target_link_libraries(test_ai_mech PRIVATE ${DOLL_TEST_LIBS} ai06 ipc tmr disp)
target_include_directories(test_ai_mech PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${DOLL_WHITEBOX_INCLUDES})
catch_discover_tests(test_ai_mech)
