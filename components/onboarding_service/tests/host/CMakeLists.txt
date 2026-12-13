cmake_minimum_required(VERSION 3.16)
project(onboarding_service_host_tests LANGUAGES C)

enable_testing()

set(ONBOARDING_SERVICE_SANITIZER "none" CACHE STRING
    "Host-test sanitizer: none, address, or thread")
set_property(CACHE ONBOARDING_SERVICE_SANITIZER PROPERTY STRINGS
    none address thread)
find_program(ONBOARDING_SERVICE_SETARCH setarch)

get_filename_component(ONBOARDING_SERVICE_DIR
    "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

add_executable(onboarding_service_host_test
    test_onboarding_service.c
    "${ONBOARDING_SERVICE_DIR}/src/onboarding_service.c"
)
target_include_directories(onboarding_service_host_test PRIVATE
    fakes
    "${ONBOARDING_SERVICE_DIR}/include"
    "${ONBOARDING_SERVICE_DIR}/../nv_storage/include"
)
target_compile_features(onboarding_service_host_test PRIVATE c_std_11)
target_compile_options(onboarding_service_host_test PRIVATE
    -Wall
    -Wextra
    -Werror
    -Wpedantic
    -UNDEBUG
)

if(ONBOARDING_SERVICE_SANITIZER STREQUAL "address")
    target_compile_options(onboarding_service_host_test PRIVATE
        -fno-omit-frame-pointer
        -fno-sanitize-recover=all
        -fsanitize=address,undefined
    )
    target_link_options(onboarding_service_host_test PRIVATE
        -fno-omit-frame-pointer
        -fno-sanitize-recover=all
        -fsanitize=address,undefined
    )
elseif(ONBOARDING_SERVICE_SANITIZER STREQUAL "thread")
    target_compile_options(onboarding_service_host_test PRIVATE
        -fno-omit-frame-pointer
        -fsanitize=thread
    )
    target_link_options(onboarding_service_host_test PRIVATE
        -fno-omit-frame-pointer
        -fsanitize=thread
    )
endif()

if(ONBOARDING_SERVICE_SANITIZER STREQUAL "thread" AND
        ONBOARDING_SERVICE_SETARCH AND
        CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64")
    add_test(NAME onboarding_service_host_test COMMAND
        ${ONBOARDING_SERVICE_SETARCH} x86_64 -R
        $<TARGET_FILE:onboarding_service_host_test>)
else()
    add_test(NAME onboarding_service_host_test COMMAND
        onboarding_service_host_test)
endif()
set_tests_properties(onboarding_service_host_test PROPERTIES TIMEOUT 10)
