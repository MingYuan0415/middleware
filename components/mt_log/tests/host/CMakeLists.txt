cmake_minimum_required(VERSION 3.16)
project(mt_log_host_tests LANGUAGES C)

enable_testing()

set(MT_LOG_SANITIZER "none" CACHE STRING
    "Host-test sanitizer: none, address, or thread")
set_property(CACHE MT_LOG_SANITIZER PROPERTY STRINGS none address thread)
find_program(MT_LOG_SETARCH setarch)

get_filename_component(MT_LOG_DIR
    "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

add_executable(mt_log_host_test
    test_mt_log.c
    mt_log_verbose.c
    mt_log_warn.c
    mt_log_default.c
    "${MT_LOG_DIR}/src/mt_log.c"
)
target_include_directories(mt_log_host_test PRIVATE
    fakes
    "${CMAKE_CURRENT_LIST_DIR}"
    "${MT_LOG_DIR}/include"
)
target_compile_features(mt_log_host_test PRIVATE c_std_11)
target_compile_definitions(mt_log_host_test PRIVATE
    CONFIG_MT_LOG_DEFAULT_LEVEL=3
)
target_compile_options(mt_log_host_test PRIVATE
    -Wall
    -Wextra
    -Werror
    -Wpedantic
    -UNDEBUG
)

if(MT_LOG_SANITIZER STREQUAL "address")
    target_compile_options(mt_log_host_test PRIVATE
        -fno-omit-frame-pointer
        -fno-sanitize-recover=all
        -fsanitize=address,undefined
    )
    target_link_options(mt_log_host_test PRIVATE
        -fno-omit-frame-pointer
        -fno-sanitize-recover=all
        -fsanitize=address,undefined
    )
elseif(MT_LOG_SANITIZER STREQUAL "thread")
    target_compile_options(mt_log_host_test PRIVATE
        -fno-omit-frame-pointer
        -fsanitize=thread
    )
    target_link_options(mt_log_host_test PRIVATE
        -fno-omit-frame-pointer
        -fsanitize=thread
    )
endif()

if(MT_LOG_SANITIZER STREQUAL "thread" AND MT_LOG_SETARCH AND
        CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64")
    add_test(NAME mt_log_host_test COMMAND
        ${MT_LOG_SETARCH} x86_64 -R $<TARGET_FILE:mt_log_host_test>)
else()
    add_test(NAME mt_log_host_test COMMAND mt_log_host_test)
endif()
set_tests_properties(mt_log_host_test PROPERTIES TIMEOUT 10)
