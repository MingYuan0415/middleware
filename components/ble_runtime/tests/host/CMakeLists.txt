cmake_minimum_required(VERSION 3.16)

set(BLE_RUNTIME_SANITIZER "none" CACHE STRING
    "Host-test sanitizer: none, address, or thread")
set_property(CACHE BLE_RUNTIME_SANITIZER PROPERTY STRINGS
             none address thread)

find_program(BLE_RUNTIME_SETARCH setarch)

get_filename_component(PROJECT_ROOT
                       "${CMAKE_CURRENT_LIST_DIR}/../../../../../.." ABSOLUTE)
set(COMPONENT "${PROJECT_ROOT}/layers/middleware/components/ble_runtime")
set(DEVICE_LINK "${PROJECT_ROOT}/layers/middleware/components/device_link")
set(ESP_ERR "${PROJECT_ROOT}/tests/connectivity/host/include")
set(HOST_CONNECTIVITY "${PROJECT_ROOT}/tests/connectivity/host")

project(ble_runtime_host_tests C)

enable_testing()
find_package(Threads REQUIRED)

set(TEST_SOURCES
    "${COMPONENT}/src/ble_runtime.c"
    "${COMPONENT}/src/ble_gatt_registry.c"
    "${COMPONENT}/src/ble_gap_manager.c"
    "${COMPONENT}/src/ble_adv_manager.c"
    "${COMPONENT}/src/ble_nimble_adv_start.c"
    "${COMPONENT}/src/ble_nimble_link_events.c"
    "${COMPONENT}/src/ble_nimble_pairing_gate.c"
    "${COMPONENT}/src/ble_nimble_smp_policy.c"
    "${COMPONENT}/src/ble_nimble_smp_io.c"
    "${COMPONENT}/src/ble_nimble_store_guard.c"
    "${COMPONENT}/src/ble_tx_scheduler.c"
    "${COMPONENT}/src/ble_link_cleanup_obligation.c"
    "${COMPONENT}/src/ble_link_timer_deadline.c"
    "${COMPONENT}/src/ble_link_recovery.c"
    "${COMPONENT}/src/ble_link_metrics.c"
    "${COMPONENT}/src/ble_nimble_tx_tracker.c"
    "${COMPONENT}/src/ble_link_session.c"
    "${COMPONENT}/src/ble_link_sec_state.c"
    "${COMPONENT}/src/ble_link_service.c"
    "${COMPONENT}/src/ble_link_gatt.c"
    "${COMPONENT}/src/ble_event_router.c"
    "${DEVICE_LINK}/src/device_link_v1.c"
    "${DEVICE_LINK}/src/device_link_v1_engine.c"
    "${HOST_CONNECTIVITY}/freertos_host.c")

add_library(ble_runtime_common OBJECT ${TEST_SOURCES})
target_compile_features(ble_runtime_common PRIVATE c_std_11)
target_compile_definitions(ble_runtime_common PRIVATE
    _POSIX_C_SOURCE=200809L
    UNIT_TEST_HOST)
target_compile_options(ble_runtime_common PRIVATE
    -include "${PROJECT_ROOT}/tests/host/sdkconfig.h"
    -Wall -Wextra -Werror -Wpedantic -UNDEBUG)
target_include_directories(ble_runtime_common PRIVATE
    "${COMPONENT}/include"
    "${COMPONENT}/src"
    "${DEVICE_LINK}/include"
    "${CMAKE_CURRENT_LIST_DIR}/fakes"
    "${ESP_ERR}")
if(BLE_RUNTIME_SANITIZER STREQUAL "address")
    target_compile_options(ble_runtime_common PRIVATE
        -fsanitize=address,undefined
        -fno-omit-frame-pointer
        -fno-sanitize-recover=all)
elseif(BLE_RUNTIME_SANITIZER STREQUAL "thread")
    target_compile_options(ble_runtime_common PRIVATE
        -fsanitize=thread
        -fno-omit-frame-pointer)
elseif(NOT BLE_RUNTIME_SANITIZER STREQUAL "none")
    message(FATAL_ERROR
        "Unsupported BLE_RUNTIME_SANITIZER=${BLE_RUNTIME_SANITIZER}")
endif()
foreach(test_target IN ITEMS
             test_device_stream
             test_device_stream_dual
             test_device_stream_window
             test_ble_runtime
             test_ble_gatt_registry
             test_ble_gap_manager
             test_ble_event_router
             test_ble_adv_manager
             test_ble_tx_scheduler
             test_ble_link_cleanup_obligation
             test_ble_link_timer_deadline
             test_ble_nimble_peer_identity
             test_ble_nimble_pairing_gate
             test_ble_nimble_smp_policy
             test_ble_nimble_smp_io
             test_ble_nimble_store_guard
             test_ble_nimble_store_restore_audit
             test_ble_nimble_store_reset
             test_ble_bluedroid_store
             test_ble_bluedroid_adv
             test_ble_bluedroid_port
             test_ble_bluedroid_host
             test_ble_bluedroid_stream
             test_ble_revoke_journal
             test_ble_nimble_tx_tracker
             test_ble_link_session
             test_ble_link_recovery
             test_ble_link_sec_state
             test_ble_link_service
             test_ble_link_delivery
             test_ble_nimble_link_events
             test_ble_wifi_recovery
             test_ble_link_gatt)
    if(test_target STREQUAL test_device_stream OR test_target STREQUAL test_device_stream_dual
            OR test_target STREQUAL test_device_stream_window)
        add_executable(${test_target}
            test_device_stream.c
            "${COMPONENT}/src/ble_link_session.c"
            "${COMPONENT}/src/device_stream.c"
            "${COMPONENT}/../device_link_network/src/device_link_network.c"
            "${COMPONENT}/../device_link_network/src/dln_host.c"
            "${COMPONENT}/src/ble_gatt_registry.c"
            "${COMPONENT}/src/ble_stream_gatt.c"
            "${COMPONENT}/src/ble_nimble_stream.c"
            "${COMPONENT}/src/ble_revoke_journal.c"
            "${COMPONENT}/src/ble_stream_binding.c"
            "${COMPONENT}/src/ble_stream_diagnostics.c"
            "fakes/nv_storage.c"
            "fakes/esp_random.c"
            "${HOST_CONNECTIVITY}/freertos_host.c"
            "${HOST_CONNECTIVITY}/host_dynamic_semaphore.c")
        target_include_directories(${test_target} PRIVATE "fakes/stream" "fakes/nimble_host"
            "${COMPONENT}/../device_link_network/include")
        target_compile_definitions(${test_target} PRIVATE CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS=1
            CONFIG_DEVICE_LINK_NETWORK_MAX_CONNECTIONS=2)
        if(test_target STREQUAL test_device_stream_dual OR test_target STREQUAL test_device_stream_window)
            target_compile_definitions(${test_target} PRIVATE CONFIG_BT_NIMBLE_L2CAP_COC_MAX_NUM=2
                CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM=1 CONFIG_SPIRAM_XIP_FROM_PSRAM=1)
            if(test_target STREQUAL test_device_stream_window)
                target_compile_definitions(${test_target} PRIVATE
                    CONFIG_BT_BLE_L2CAP_COC_ENABLED=1 CONFIG_BT_BLE_L2CAP_COC_INIT_CREDITS=24)
            endif()
        else()
            target_compile_definitions(${test_target} PRIVATE CONFIG_BT_NIMBLE_L2CAP_COC_MAX_NUM=1)
        endif()
        target_link_libraries(${test_target} PRIVATE crypto)
    elseif(test_target STREQUAL test_ble_link_timer_deadline)
        add_executable(${test_target}
            ${test_target}.c
            "${COMPONENT}/src/ble_link_timer_deadline.c")
    elseif(test_target STREQUAL test_ble_link_cleanup_obligation)
        add_executable(${test_target}
            ${test_target}.c
            "${COMPONENT}/src/ble_link_cleanup_obligation.c")
    elseif(test_target STREQUAL test_ble_nimble_pairing_gate)
        add_executable(${test_target}
            ${test_target}.c
            "${COMPONENT}/src/ble_nimble_pairing_gate.c")
    elseif(test_target STREQUAL test_ble_nimble_smp_policy)
        add_executable(${test_target}
            ${test_target}.c
            "${COMPONENT}/src/ble_nimble_smp_policy.c")
    elseif(test_target STREQUAL test_ble_nimble_peer_identity)
        add_executable(${test_target}
            ${test_target}.c
            "${COMPONENT}/src/ble_nimble_peer_identity.c")
    elseif(test_target STREQUAL test_ble_nimble_store_guard)
        add_executable(${test_target}
            ${test_target}.c
            "${COMPONENT}/src/ble_nimble_store_guard.c")
    elseif(test_target STREQUAL test_ble_nimble_store_restore_audit)
        add_executable(${test_target}
            ${test_target}.c
            "${COMPONENT}/src/ble_nimble_store_restore_audit.c")
    elseif(test_target STREQUAL test_ble_nimble_store_reset)
        add_executable(${test_target}
            ${test_target}.c
            "${COMPONENT}/src/ble_nimble_store_reset.c")
    elseif(test_target STREQUAL test_ble_bluedroid_store)
        add_executable(${test_target}
            ${test_target}.c
            "${COMPONENT}/src/ble_bluedroid_store.c"
            "${COMPONENT}/src/ble_revoke_journal.c"
            "fakes/nv_storage.c"
            "${HOST_CONNECTIVITY}/freertos_host.c")
        target_include_directories(${test_target} PRIVATE "fakes/bluedroid" "${ESP_ERR}" "fakes/stream")
        target_compile_definitions(${test_target} PRIVATE CONFIG_BT_SMP_MAX_BONDS=7)
        target_link_libraries(${test_target} PRIVATE crypto)
    elseif(test_target STREQUAL test_ble_bluedroid_port)
        add_executable(${test_target}
            ${test_target}.c
            $<TARGET_OBJECTS:ble_runtime_common>
            "${COMPONENT}/src/ble_bluedroid_port.c"
            "${COMPONENT}/src/ble_bluedroid_gatt.c"
            "${COMPONENT}/src/ble_bluedroid_adv.c"
            "${COMPONENT}/src/device_stream.c"
            "${COMPONENT}/src/ble_stream_gatt.c"
            "${COMPONENT}/src/ble_stream_binding.c"
            "${COMPONENT}/src/ble_revoke_journal.c"
            "${HOST_CONNECTIVITY}/host_dynamic_semaphore.c"
            fakes/esp_random.c fakes/nv_storage.c)
        target_include_directories(${test_target} PRIVATE
            fakes/bluedroid fakes/stream fakes/nimble_host
            "${PROJECT_ROOT}/layers/middleware/components/bt_headset_service/include"
            "${PROJECT_ROOT}/layers/middleware/components/event_bus/include")
        target_compile_definitions(${test_target} PRIVATE
            CONFIG_BT_BLUEDROID_ENABLED=1 CONFIG_BT_BLUEDROID_PINNED_TO_CORE=0
            CONFIG_BT_BLE_L2CAP_COC_ENABLED=1 CONFIG_BT_BLE_L2CAP_COC_INIT_CREDITS=24
            CONFIG_BT_BLE_L2CAP_COC_MAX_CHAN=2 CONFIG_BLE_RUNTIME_TX_QUEUE_DEPTH=8
            CONFIG_BLE_RUNTIME_ADV_FAST_INTERVAL_MS=100
            CONFIG_BLE_RUNTIME_ADV_SLOW_INTERVAL_MS=700
            CONFIG_BLE_RUNTIME_ADV_FAST_WINDOW_MS=30000)
    elseif(test_target STREQUAL test_ble_bluedroid_adv)
        add_executable(${test_target}
            ${test_target}.c
            "${COMPONENT}/src/ble_bluedroid_adv.c"
            "${COMPONENT}/src/ble_adv_manager.c")
        target_include_directories(${test_target} PRIVATE "fakes/bluedroid")
        target_compile_definitions(${test_target} PRIVATE
            CONFIG_BLE_RUNTIME_ADV_FAST_INTERVAL_MS=100
            CONFIG_BLE_RUNTIME_ADV_SLOW_INTERVAL_MS=700
            CONFIG_BLE_RUNTIME_ADV_FAST_WINDOW_MS=30000)
    elseif(test_target STREQUAL test_ble_bluedroid_stream OR test_target STREQUAL test_ble_bluedroid_host)
        string(REGEX REPLACE "^test_" "" adapter "${test_target}")
        add_executable(${test_target}
            ${test_target}.c
            "${COMPONENT}/src/${adapter}.c")
        target_include_directories(${test_target} PRIVATE "fakes/bluedroid")
        target_compile_definitions(${test_target} PRIVATE
            CONFIG_BT_BLE_L2CAP_COC_ENABLED=1 CONFIG_BT_BLE_L2CAP_COC_INIT_CREDITS=24
            CONFIG_BT_BLE_L2CAP_COC_MAX_CHAN=2)
    elseif(test_target STREQUAL test_ble_revoke_journal)
        add_executable(${test_target}
            ${test_target}.c
            "${COMPONENT}/src/ble_revoke_journal.c"
            "${CMAKE_CURRENT_LIST_DIR}/fakes/nv_storage.c")
        target_link_libraries(${test_target} PRIVATE Threads::Threads)
    elseif(test_target STREQUAL test_ble_nimble_tx_tracker)
        add_executable(${test_target}
            ${test_target}.c
            "${COMPONENT}/src/ble_nimble_tx_tracker.c")
    elseif(test_target STREQUAL test_ble_link_sec_state)
        add_executable(${test_target}
            ${test_target}.c
            "${COMPONENT}/src/ble_link_sec_state.c")
    elseif(test_target STREQUAL test_ble_wifi_recovery)
        add_executable(${test_target}
            ${test_target}.c
            $<TARGET_OBJECTS:ble_runtime_common>
            "${PROJECT_ROOT}/layers/middleware/components/device_link_service/src/device_link_service.c"
            "${PROJECT_ROOT}/layers/middleware/components/device_link_service/src/device_link_wifi_adapter.c"
            "${PROJECT_ROOT}/layers/middleware/components/device_link_service/src/device_link_confirmation.c"
            "${PROJECT_ROOT}/layers/middleware/components/device_link_service/src/device_link_revoke_progress.c"
            "${PROJECT_ROOT}/layers/middleware/components/event_bus/src/event_bus.c"
            "${PROJECT_ROOT}/layers/middleware/components/event_bus/src/event_bus_core.c"
            "${CMAKE_CURRENT_LIST_DIR}/fakes/nv_storage.c"
            "${PROJECT_ROOT}/layers/middleware/components/device_link_service/tests/host/fakes/connectivity_manager.c")
        target_link_options(${test_target} PRIVATE
            -Wl,--wrap=ble_link_service_complete_operation)
    else()
        add_executable(${test_target}
            ${test_target}.c
            $<TARGET_OBJECTS:ble_runtime_common>)
    endif()
    target_link_libraries(${test_target} PRIVATE Threads::Threads)
    target_compile_features(${test_target} PRIVATE c_std_11)
    target_compile_definitions(${test_target} PRIVATE
        _POSIX_C_SOURCE=200809L
        UNIT_TEST_HOST)
    target_compile_options(${test_target} PRIVATE
        -include "${PROJECT_ROOT}/tests/host/sdkconfig.h")
    target_include_directories(${test_target} PRIVATE
        "${COMPONENT}/include"
        "${COMPONENT}/src"
        "${DEVICE_LINK}/include"
        "${CMAKE_CURRENT_LIST_DIR}/fakes"
        "${ESP_ERR}")
    if(test_target STREQUAL test_ble_wifi_recovery)
        target_compile_definitions(${test_target} PRIVATE
            HOST_TEST=1
            CONFIG_DEVICE_LINK_SERVICE_QUEUE_DEPTH=8
            CONFIG_DEVICE_LINK_SERVICE_TASK_STACK=6144)
        target_include_directories(${test_target} PRIVATE
            "${PROJECT_ROOT}/layers/middleware/components/device_link_service/include"
            "${PROJECT_ROOT}/layers/middleware/components/device_link_service/src"
            "${PROJECT_ROOT}/layers/middleware/components/connectivity_manager/include"
            "${PROJECT_ROOT}/layers/middleware/components/event_bus/include"
            "${PROJECT_ROOT}/layers/middleware/components/nv_storage/include"
            "${HOST_CONNECTIVITY}/include")
    endif()
    target_compile_options(${test_target} PRIVATE
        -Wall -Wextra -Werror -Wpedantic -UNDEBUG)
    if(BLE_RUNTIME_SANITIZER STREQUAL "address")
        target_compile_options(${test_target} PRIVATE
            -fsanitize=address,undefined
            -fno-omit-frame-pointer
            -fno-sanitize-recover=all)
        target_link_options(${test_target} PRIVATE
            -fsanitize=address,undefined
            -fno-omit-frame-pointer)
    elseif(BLE_RUNTIME_SANITIZER STREQUAL "thread")
        target_compile_options(${test_target} PRIVATE
            -fsanitize=thread
            -fno-omit-frame-pointer)
        target_link_options(${test_target} PRIVATE
            -fsanitize=thread
            -fno-omit-frame-pointer)
    elseif(NOT BLE_RUNTIME_SANITIZER STREQUAL "none")
        message(FATAL_ERROR
            "Unsupported BLE_RUNTIME_SANITIZER=${BLE_RUNTIME_SANITIZER}")
    endif()
endforeach()

set(BLE_RUNTIME_TESTS
    ble_runtime ble_gatt_registry ble_gap_manager ble_adv_manager
    ble_tx_scheduler
    ble_link_cleanup_obligation
    ble_link_timer_deadline
    ble_nimble_peer_identity
    ble_nimble_pairing_gate
    ble_nimble_smp_policy
    ble_nimble_smp_io
    ble_nimble_store_guard
    ble_nimble_store_restore_audit
    ble_nimble_store_reset
    ble_bluedroid_store
    ble_bluedroid_adv
    ble_bluedroid_port
    ble_bluedroid_host
    ble_bluedroid_stream
    ble_revoke_journal
    ble_nimble_tx_tracker
    ble_link_session ble_link_recovery ble_link_sec_state
    ble_link_service ble_link_gatt ble_event_router ble_link_delivery
    ble_wifi_recovery
    ble_nimble_link_events)

if(BLE_RUNTIME_SANITIZER STREQUAL "thread" AND BLE_RUNTIME_SETARCH
        AND CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64")
    set(test_runner ${BLE_RUNTIME_SETARCH} x86_64 -R)
endif()

foreach(stream_test IN ITEMS device_stream device_stream_dual device_stream_window)
    add_test(NAME ${stream_test} COMMAND python3 "${CMAKE_CURRENT_LIST_DIR}/stream_vectors.py"
        "${PROJECT_ROOT}/contracts/device_link/stream/vectors/golden.json"
        ${test_runner} $<TARGET_FILE:test_${stream_test}>)
    set_tests_properties(${stream_test} PROPERTIES TIMEOUT 30)
endforeach()
foreach(test_name IN LISTS BLE_RUNTIME_TESTS)
    add_test(NAME ${test_name} COMMAND ${test_runner} $<TARGET_FILE:test_${test_name}>)
    set_tests_properties(${test_name} PROPERTIES TIMEOUT 10)
endforeach()
add_test(NAME ble_wifi_cold_enable COMMAND ${test_runner} $<TARGET_FILE:test_ble_wifi_recovery> disabled)
set_tests_properties(ble_wifi_recovery ble_wifi_cold_enable PROPERTIES TIMEOUT 20)

add_test(NAME ble_runtime_idf_assumptions COMMAND
    sh "${COMPONENT}/scripts/check_idf_assumptions.sh")
set_tests_properties(ble_runtime_idf_assumptions PROPERTIES TIMEOUT 10)

add_test(NAME ble_runtime_gap_event_routing_static COMMAND
    sh "${COMPONENT}/scripts/check_gap_event_routing.sh")
set_tests_properties(ble_runtime_gap_event_routing_static PROPERTIES TIMEOUT 10)

add_executable(test_ble_nimble_host
    test_ble_nimble_host.c
    "${COMPONENT}/src/ble_nimble_host.c"
    "${HOST_CONNECTIVITY}/freertos_host.c")
target_compile_features(test_ble_nimble_host PRIVATE c_std_11)
target_compile_definitions(test_ble_nimble_host PRIVATE _POSIX_C_SOURCE=200809L)
target_compile_options(test_ble_nimble_host PRIVATE
    -include "${PROJECT_ROOT}/tests/host/sdkconfig.h"
    -Wall -Wextra -Werror -Wpedantic -UNDEBUG)
target_include_directories(test_ble_nimble_host PRIVATE
    fakes/nimble_host "${COMPONENT}/src" "${HOST_CONNECTIVITY}/include")
target_link_libraries(test_ble_nimble_host PRIVATE Threads::Threads)
if(BLE_RUNTIME_SANITIZER STREQUAL "address")
    target_compile_options(test_ble_nimble_host PRIVATE
        -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
    target_link_options(test_ble_nimble_host PRIVATE
        -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
endif()
add_test(NAME ble_nimble_host COMMAND test_ble_nimble_host)
set_tests_properties(ble_nimble_host PROPERTIES TIMEOUT 10)
