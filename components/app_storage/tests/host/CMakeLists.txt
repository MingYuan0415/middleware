cmake_minimum_required(VERSION 3.16)
project(app_storage_host_tests LANGUAGES C)

enable_testing()
find_package(Threads REQUIRED)

set(APP_STORAGE_SANITIZER "none" CACHE STRING
    "Host-test sanitizer: none, address, or thread")
set_property(CACHE APP_STORAGE_SANITIZER PROPERTY STRINGS
    none address thread)
find_program(APP_STORAGE_SETARCH setarch)

get_filename_component(APP_STORAGE_DIR
    "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

add_executable(app_storage_host_test
    test_app_storage.c
    fakes/freertos_host.c
    "${APP_STORAGE_DIR}/src/app_storage.c"
)
target_include_directories(app_storage_host_test PRIVATE
    fakes/include
    "${APP_STORAGE_DIR}/include"
)
target_compile_features(app_storage_host_test PRIVATE c_std_11)
target_compile_definitions(app_storage_host_test PRIVATE
    _DEFAULT_SOURCE
    _POSIX_C_SOURCE=200809L
)
target_compile_options(app_storage_host_test PRIVATE
    -include "${APP_STORAGE_DIR}/../../tests/host/sdkconfig.h"
    -Wall
    -Wextra
    -Werror
    -Wpedantic
    -UNDEBUG
)
target_link_libraries(app_storage_host_test PRIVATE Threads::Threads)
target_link_options(app_storage_host_test PRIVATE
    -Wl,--wrap=open
    -Wl,--wrap=write
    -Wl,--wrap=fsync
    -Wl,--wrap=close
    -Wl,--wrap=rename
)

if(APP_STORAGE_SANITIZER STREQUAL "address")
    target_compile_options(app_storage_host_test PRIVATE
        -fno-omit-frame-pointer
        -fno-sanitize-recover=all
        -fsanitize=address,undefined
    )
    target_link_options(app_storage_host_test PRIVATE
        -fno-omit-frame-pointer
        -fno-sanitize-recover=all
        -fsanitize=address,undefined
    )
elseif(APP_STORAGE_SANITIZER STREQUAL "thread")
    target_compile_options(app_storage_host_test PRIVATE
        -fno-omit-frame-pointer
        -fsanitize=thread
    )
    target_link_options(app_storage_host_test PRIVATE
        -fno-omit-frame-pointer
        -fsanitize=thread
    )
elseif(NOT APP_STORAGE_SANITIZER STREQUAL "none")
    message(FATAL_ERROR
        "Unsupported APP_STORAGE_SANITIZER=${APP_STORAGE_SANITIZER}")
endif()

if(APP_STORAGE_SANITIZER STREQUAL "thread" AND APP_STORAGE_SETARCH AND
        CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64")
    add_test(NAME app_storage_host_test COMMAND
        ${APP_STORAGE_SETARCH} x86_64 -R
        $<TARGET_FILE:app_storage_host_test>)
else()
    add_test(NAME app_storage_host_test COMMAND app_storage_host_test)
endif()
set_tests_properties(app_storage_host_test PROPERTIES TIMEOUT 60)
