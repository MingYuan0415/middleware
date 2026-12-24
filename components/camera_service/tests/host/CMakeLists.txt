cmake_minimum_required(VERSION 3.16)
project(camera_service_host_tests C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(CAMERA_SERVICE_SANITIZER "none" CACHE STRING "Sanitizer: none, address, or thread")
set_property(CACHE CAMERA_SERVICE_SANITIZER PROPERTY STRINGS none address thread)
get_filename_component(COMPONENT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
get_filename_component(BSP_DIR "${COMPONENT_DIR}/../../../bsp" ABSOLUTE)

add_executable(camera_service_host_test
    test_camera_service.c
    ${COMPONENT_DIR}/src/camera_service.c
)
target_include_directories(camera_service_host_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/fakes
    ${BSP_DIR}/tests/host/fakes
    ${BSP_DIR}/include
    ${COMPONENT_DIR}/include
)
target_link_libraries(camera_service_host_test PRIVATE pthread)
target_compile_options(camera_service_host_test PRIVATE -Wall -Wextra -Werror -Wpedantic -UNDEBUG)

if(CAMERA_SERVICE_SANITIZER STREQUAL "address")
    target_compile_options(camera_service_host_test PRIVATE -fsanitize=address -fno-omit-frame-pointer -g)
    target_link_options(camera_service_host_test PRIVATE -fsanitize=address)
elseif(CAMERA_SERVICE_SANITIZER STREQUAL "thread")
    target_compile_options(camera_service_host_test PRIVATE -fsanitize=thread -g)
    target_link_options(camera_service_host_test PRIVATE -fsanitize=thread)
endif()

enable_testing()
add_test(NAME camera_service_host_test COMMAND camera_service_host_test)
set_tests_properties(camera_service_host_test PROPERTIES TIMEOUT 15)
