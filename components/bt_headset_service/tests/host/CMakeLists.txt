cmake_minimum_required(VERSION 3.16)
project(bt_headset_service_host_tests LANGUAGES C)
enable_testing()

set(BT_HEADSET_SANITIZER "none" CACHE STRING "Host-test sanitizer")
set(component "${CMAKE_CURRENT_LIST_DIR}/../..")
foreach(unit IN ITEMS list pcm link media audio)
    set(target test_bt_headset_${unit})
    add_executable(${target} ${target}.c "${component}/src/bt_headset_${unit}.c")
    target_include_directories(${target} PRIVATE
        "${component}/include" "${component}/src"
        "${component}/../event_bus/include"
        "${component}/../event_bus/tests/host/fakes")
    target_compile_features(${target} PRIVATE c_std_11)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
    if(BT_HEADSET_SANITIZER STREQUAL "address")
        target_compile_options(${target} PRIVATE -fsanitize=address,undefined -fno-sanitize-recover=all)
        target_link_options(${target} PRIVATE -fsanitize=address,undefined)
    elseif(BT_HEADSET_SANITIZER STREQUAL "thread")
        target_compile_options(${target} PRIVATE -fsanitize=thread)
        target_link_options(${target} PRIVATE -fsanitize=thread)
    endif()
    add_test(NAME ${target} COMMAND ${target})
endforeach()
target_sources(test_bt_headset_link PRIVATE "${component}/src/bt_headset_list.c")
target_include_directories(test_bt_headset_media PRIVATE fakes)

find_package(Threads REQUIRED)
set(tests "${component}/../../../../tests")
target_sources(test_bt_headset_audio PRIVATE "${component}/src/bt_headset_pcm.c"
    "${tests}/connectivity/host/freertos_host.c")
target_compile_options(test_bt_headset_audio PRIVATE -include "${tests}/host/sdkconfig.h")
target_include_directories(test_bt_headset_audio BEFORE PRIVATE
    fakes "${component}/../audio_service/include" "${tests}/connectivity/host/include"
    "${component}/../ble_runtime/tests/host/fakes/stream")
target_link_libraries(test_bt_headset_audio PRIVATE Threads::Threads)
