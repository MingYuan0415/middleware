cmake_minimum_required(VERSION 3.16)
project(battery_service_host C)

enable_testing()
find_package(Threads REQUIRED)
set(BATTERY_SERVICE_SANITIZER "none" CACHE STRING "none, address, or thread")
find_program(BATTERY_SETARCH setarch)
get_filename_component(BATTERY_DIR "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
get_filename_component(COMPONENTS "${BATTERY_DIR}/.." ABSOLUTE)

add_executable(battery_policy_test test_battery_policy.c "${BATTERY_DIR}/src/battery_policy.c")
add_executable(battery_history_test test_battery_history.c "${BATTERY_DIR}/src/battery_history.c")
add_executable(battery_service_test test_battery_service.c
    "${BATTERY_DIR}/src/battery_service.c"
    "${BATTERY_DIR}/src/battery_policy.c"
    "${BATTERY_DIR}/src/battery_history.c"
    "${COMPONENTS}/time_service/tests/host/freertos_fake.c")
target_link_libraries(battery_service_test PRIVATE Threads::Threads)

foreach(target battery_policy_test battery_history_test battery_service_test)
    target_compile_features(${target} PRIVATE c_std_11)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Werror -Wpedantic -UNDEBUG
        -include "${COMPONENTS}/../tests/host/sdkconfig.h")
    target_compile_definitions(${target} PRIVATE _POSIX_C_SOURCE=200809L
        ESP_ERR_NVS_NOT_FOUND=0x1102 ESP_ERR_NOT_FOUND=0x105)
    target_include_directories(${target} PRIVATE fakes
        "${BATTERY_DIR}/include" "${BATTERY_DIR}/src"
        "${COMPONENTS}/app_storage/include" "${COMPONENTS}/chore_service/include"
        "${COMPONENTS}/nv_storage/include" "${COMPONENTS}/power_service/include"
        "${COMPONENTS}/time_service/include" "${COMPONENTS}/time_service/tests/host/include"
        "${COMPONENTS}/power_service/tests/host/fakes")
    if(BATTERY_SERVICE_SANITIZER STREQUAL "address")
        target_compile_options(${target} PRIVATE -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all)
        target_link_options(${target} PRIVATE -fsanitize=address,undefined)
    elseif(BATTERY_SERVICE_SANITIZER STREQUAL "thread")
        target_compile_options(${target} PRIVATE -fno-omit-frame-pointer -fsanitize=thread)
        target_link_options(${target} PRIVATE -fsanitize=thread)
    endif()
    if(BATTERY_SERVICE_SANITIZER STREQUAL "thread" AND BATTERY_SETARCH AND CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64")
        add_test(NAME ${target} COMMAND ${BATTERY_SETARCH} x86_64 -R $<TARGET_FILE:${target}>)
    else()
        add_test(NAME ${target} COMMAND ${target})
    endif()
    set_tests_properties(${target} PROPERTIES TIMEOUT 10)
endforeach()
