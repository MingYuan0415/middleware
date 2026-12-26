cmake_minimum_required(VERSION 3.16)
project(device_link_file_host C)

enable_testing()
find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(DEVICE_LINK_FILE_SANITIZER "none" CACHE STRING "Host sanitizer (none or address)")
set(components "${CMAKE_CURRENT_SOURCE_DIR}/../../..")
set(host "${components}/../../../tests/integration/host")

add_executable(file_peer
    file_peer.c
    ../../src/device_link_file.c
    ../../src/file_transfer_store.c
    "${components}/file_service/src/file_service.c"
    "${components}/sd_storage_service/src/sd_storage_service.c"
    "${host}/host_freertos.c"
    "${host}/esp_timer_fake.c")
target_include_directories(file_peer PRIVATE
    fakes ../../include "${components}"
    "${components}/ble_runtime/include"
    "${components}/file_service/include"
    "${components}/sd_storage_service/include"
    "${host}/include")
target_compile_features(file_peer PRIVATE c_std_11)
target_compile_definitions(file_peer PRIVATE _DEFAULT_SOURCE _POSIX_C_SOURCE=200809L
    CONFIG_MAIN_PROJECT_TASK_CORE_ID=1)
target_compile_options(file_peer PRIVATE -Wall -Wextra -Werror -Wpedantic -UNDEBUG)
target_link_libraries(file_peer PRIVATE OpenSSL::Crypto Threads::Threads)
target_link_options(file_peer PRIVATE -Wl,--wrap=renameat2 -Wl,--wrap=fsync)
if(DEVICE_LINK_FILE_SANITIZER STREQUAL "address")
    target_compile_options(file_peer PRIVATE -fsanitize=address,undefined
        -fno-omit-frame-pointer -fno-sanitize-recover=all -fno-pie)
    target_link_options(file_peer PRIVATE -fsanitize=address,undefined -no-pie)
endif()

add_test(NAME file_v1 COMMAND ${Python3_EXECUTABLE}
    "${CMAKE_CURRENT_SOURCE_DIR}/file_vectors.py" $<TARGET_FILE:file_peer>)
set_tests_properties(file_v1 PROPERTIES TIMEOUT 60)
