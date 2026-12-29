cmake_minimum_required(VERSION 3.16)
project(compass_service_host_tests C)

enable_testing()
set(COMPASS_SERVICE_SANITIZER "none" CACHE STRING "none, address, or thread")
set_property(CACHE COMPASS_SERVICE_SANITIZER PROPERTY STRINGS none address thread)

add_executable(compass_math_test compass_math_test.c ../../src/compass_math.c)
add_executable(compass_sweep_test
    compass_sweep_test.c ../../src/compass_math.c ../../src/compass_sweep.c)
add_executable(compass_service_test
    compass_service_test.c
    ../../src/compass_service.c
    ../../src/compass_math.c
    ../../src/compass_sweep.c)
target_include_directories(compass_service_test PRIVATE
    ../../../../../../tests/integration/host/include
    ../../../event_bus/include
    ../../../imu_service/include
    ../../../power_service/include)

foreach(target compass_math_test compass_sweep_test compass_service_test)
    target_include_directories(${target} PRIVATE ../../include)
    target_compile_features(${target} PRIVATE c_std_11)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Werror -Wpedantic -UNDEBUG)
    target_link_libraries(${target} PRIVATE m)
    if(COMPASS_SERVICE_SANITIZER STREQUAL "address")
        target_compile_options(${target} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(${target} PRIVATE -fsanitize=address,undefined)
    elseif(COMPASS_SERVICE_SANITIZER STREQUAL "thread")
        target_compile_options(${target} PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
        target_link_options(${target} PRIVATE -fsanitize=thread)
    endif()
    add_test(NAME ${target} COMMAND ${target})
endforeach()
