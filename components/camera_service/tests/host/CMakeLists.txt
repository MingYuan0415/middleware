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

get_filename_component(PROJECT_ROOT "${COMPONENT_DIR}/../../../.." ABSOLUTE)
set(PHOTO_DIR "${PROJECT_ROOT}/layers/middleware/components/photo_service")
set(SD_SERVICE_DIR "${PROJECT_ROOT}/layers/middleware/components/sd_storage_service")

set(PNG_SHARED OFF)
set(PNG_STATIC ON)
set(PNG_TESTS OFF)
set(PNG_TOOLS OFF)
set(PNG_EXECUTABLES OFF)
set(PNG_HARDWARE_OPTIMIZATIONS OFF)
add_subdirectory("${PROJECT_ROOT}/managed_components/espressif__libpng/libpng"
    "${CMAKE_CURRENT_BINARY_DIR}/libpng_build")

add_library(camera_photo_test_jpeg STATIC
    "${PROJECT_ROOT}/sim/ports/sim_jpeg_dec.c"
)
target_include_directories(camera_photo_test_jpeg PRIVATE
    "${PROJECT_ROOT}/sim/stubs/include"
    "${PROJECT_ROOT}/sim/third_party"
)
target_compile_options(camera_photo_test_jpeg PRIVATE -Wno-unused-parameter)

add_executable(camera_photo_host_test
    test_camera_photo.c
    ${PHOTO_DIR}/src/photo_service.c
    ${PHOTO_DIR}/src/photo_store.c
    ${PHOTO_DIR}/src/photo_codec.c
    ${SD_SERVICE_DIR}/src/sd_storage_service.c
)
target_include_directories(camera_photo_host_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/fakes
    ${PROJECT_ROOT}/sim/stubs/include
    ${PROJECT_ROOT}/sim/third_party
    ${SD_SERVICE_DIR}/include
    ${COMPONENT_DIR}/include
    ${PHOTO_DIR}/include
    ${PHOTO_DIR}/src
)
target_link_libraries(camera_photo_host_test PRIVATE
    png_static camera_photo_test_jpeg pthread m
)
target_compile_definitions(camera_photo_host_test PRIVATE
    PHOTO_TEST_JPEG="${PROJECT_ROOT}/managed_components/espressif__libpng/libpng/pngbar.jpg")
target_link_options(camera_photo_host_test PRIVATE -Wl,--wrap=fsync)

foreach(target IN ITEMS camera_service_host_test camera_photo_host_test)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Werror -Wpedantic -UNDEBUG)
    if(CAMERA_SERVICE_SANITIZER STREQUAL "address")
        target_compile_options(${target} PRIVATE -fsanitize=address -fno-omit-frame-pointer -g)
        target_link_options(${target} PRIVATE -fsanitize=address)
    elseif(CAMERA_SERVICE_SANITIZER STREQUAL "thread")
        target_compile_options(${target} PRIVATE -fsanitize=thread -g)
        target_link_options(${target} PRIVATE -fsanitize=thread)
    endif()
endforeach()

enable_testing()
add_test(NAME camera_service_host_test COMMAND camera_service_host_test)
set_tests_properties(camera_service_host_test PROPERTIES TIMEOUT 15)
add_test(NAME camera_photo_host_test COMMAND camera_photo_host_test)
set_tests_properties(camera_photo_host_test PROPERTIES TIMEOUT 30)
