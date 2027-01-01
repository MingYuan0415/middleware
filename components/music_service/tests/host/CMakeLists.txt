cmake_minimum_required(VERSION 3.16)
project(music_service_host_tests LANGUAGES C)

enable_testing()

set(MUSIC_SERVICE_SANITIZER "none" CACHE STRING
    "Host-test sanitizer: none, address, or thread")
set_property(CACHE MUSIC_SERVICE_SANITIZER PROPERTY STRINGS none address thread)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)
set(MUSIC_SIM_DIR ${CMAKE_CURRENT_LIST_DIR}/../../../../../../sim)
find_package(Threads REQUIRED)

function(configure_music_host_target target)
    target_compile_options(${target} PRIVATE
        -Wall
        -Wextra
        -Werror
        -Wpedantic
        -UNDEBUG
    )
    if(MUSIC_SERVICE_SANITIZER STREQUAL "address")
        target_compile_options(${target} PRIVATE
            -fsanitize=address,undefined -fno-omit-frame-pointer
            -fno-sanitize-recover=all)
        target_link_options(${target} PRIVATE
            -fsanitize=address,undefined -fno-omit-frame-pointer
            -fno-sanitize-recover=all)
    elseif(MUSIC_SERVICE_SANITIZER STREQUAL "thread")
        target_compile_options(${target} PRIVATE
            -fsanitize=thread -fno-omit-frame-pointer)
        target_link_options(${target} PRIVATE
            -fsanitize=thread -fno-omit-frame-pointer)
    elseif(NOT MUSIC_SERVICE_SANITIZER STREQUAL "none")
        message(FATAL_ERROR
            "Unsupported MUSIC_SERVICE_SANITIZER=${MUSIC_SERVICE_SANITIZER}")
    endif()
endfunction()

add_executable(music_stream_range_test music_stream_range_test.c ../../src/music_stream_range.c)
add_executable(music_stream_buffer_test music_stream_buffer_test.c)
target_link_libraries(music_stream_buffer_test PRIVATE Threads::Threads)
foreach(target music_stream_range_test music_stream_buffer_test)
    target_include_directories(${target} PRIVATE ../../src)
    configure_music_host_target(${target})
    add_test(NAME ${target} COMMAND ${target})
    set_tests_properties(${target} PROPERTIES TIMEOUT 10)
endforeach()

add_executable(music_login_protocol_test
    music_login_protocol_test.c
    ../../src/music_login_protocol.c
)

target_include_directories(music_login_protocol_test PRIVATE
    ../../src
)

configure_music_host_target(music_login_protocol_test)

add_test(NAME music_login_protocol_test COMMAND music_login_protocol_test)

add_executable(music_persistence_test
    music_persistence_test.c
    ../../src/music_persistence.c
    ${MUSIC_SIM_DIR}/ports/sim_freertos.c
)
target_include_directories(music_persistence_test PRIVATE
    ../../include
    ../../src
    ../../../event_bus/include
    ../../../nv_storage/include
    ${MUSIC_SIM_DIR}/stubs/include
)
target_link_libraries(music_persistence_test PRIVATE Threads::Threads)
target_link_options(music_persistence_test PRIVATE
    -Wl,--wrap=xTaskCreatePinnedToCoreWithCaps
    -Wl,--wrap=xSemaphoreCreateBinary)
configure_music_host_target(music_persistence_test)
add_test(NAME music_persistence_test COMMAND music_persistence_test)
set_tests_properties(music_persistence_test PROPERTIES TIMEOUT 10)

add_executable(music_service_cache_test
    music_service_cache_test.c
    ../../src/music_service_cache.c
)
target_include_directories(music_service_cache_test PRIVATE
    ../../include
    ../../src
    ../../../event_bus/include
    ${CMAKE_CURRENT_LIST_DIR}/../../../../../../sim/stubs/include
)
configure_music_host_target(music_service_cache_test)
add_test(NAME music_service_cache_test COMMAND music_service_cache_test)

add_executable(music_play_request_test
    music_play_request_test.c
    ../../../network_service/src/network_service.c
    ../../src/music_snapshot.c
)
target_include_directories(music_play_request_test PRIVATE
    ../../include
    ../../src
    ../../../audio_service/include
    ../../../event_bus/include
    ../../../mt_log/include
    ../../../network_service/include
    ../../../nv_storage/include
    ../../../time_service/include
    ${CMAKE_CURRENT_LIST_DIR}/../../../../../../sim/stubs/include
)
target_compile_definitions(music_play_request_test PRIVATE
    CONFIG_MT_LOG_DEFAULT_LEVEL=3
    CONFIG_MUSIC_SERVICE_API_TASK_STACK_SIZE=12288
    CONFIG_MUSIC_SERVICE_LOGIN_TASK_STACK_SIZE=16384
    CONFIG_MUSIC_SERVICE_API_QUEUE_DEPTH=8
)
target_compile_options(music_play_request_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(music_play_request_test PRIVATE -Wl,--gc-sections)
target_link_libraries(music_play_request_test PRIVATE Threads::Threads)
configure_music_host_target(music_play_request_test)
add_test(NAME music_play_request_test COMMAND music_play_request_test)

add_executable(music_snapshot_test
    music_snapshot_test.c
    ../../src/music_snapshot.c
)
target_include_directories(music_snapshot_test PRIVATE
    ../../src
    ${CMAKE_CURRENT_LIST_DIR}/../../../../../../sim/stubs/include
)
configure_music_host_target(music_snapshot_test)
add_test(NAME music_snapshot_test COMMAND music_snapshot_test)

add_executable(music_queue_model_test
    music_queue_model_test.c
    ../../src/music_queue_model.c
)
target_include_directories(music_queue_model_test PRIVATE
    ../../include
    ../../src
    ../../../event_bus/include
    ${CMAKE_CURRENT_LIST_DIR}/../../../../../../sim/stubs/include
)
configure_music_host_target(music_queue_model_test)
add_test(NAME music_queue_model_test COMMAND music_queue_model_test)

add_executable(music_queue_view_test
    music_queue_view_test.c
    ../../src/music_queue_view.c
    ../../src/music_queue_model.c
    ../../src/music_snapshot.c
)
target_include_directories(music_queue_view_test PRIVATE
    ../../include
    ../../src
    ../../../event_bus/include
    ${CMAKE_CURRENT_LIST_DIR}/../../../../../../sim/stubs/include
)
configure_music_host_target(music_queue_view_test)
add_test(NAME music_queue_view_test COMMAND music_queue_view_test)

set(MUSIC_CJSON_DIR
    ${CMAKE_CURRENT_LIST_DIR}/../../../../../../managed_components/espressif__cjson/cJSON
)
add_executable(music_profile_test
    music_profile_test.c
    ../../src/music_profile.c
    ${MUSIC_CJSON_DIR}/cJSON.c
)
target_include_directories(music_profile_test PRIVATE
    ../../src
    ${MUSIC_CJSON_DIR}
)
configure_music_host_target(music_profile_test)
add_test(NAME music_profile_test COMMAND music_profile_test)

add_executable(music_song_url_test
    music_song_url_test.c
    ../../src/music_catalog.c
    ../../src/music_api.c
    ../../src/music_login_protocol.c
    ../../../network_service/src/network_service.c
    ../../../network_service/src/network_request.c
    ../../../network_service/tests/host/network_http_fake.c
    ${MUSIC_CJSON_DIR}/cJSON.c
)
target_include_directories(music_song_url_test PRIVATE
    ../../include ../../src ../../../event_bus/include ../../../mt_log/include
    ../../../network_service/include ../../../network_service/tests/host
    ../../../network_http/include ../../../time_service/include
    ${MUSIC_SIM_DIR}/stubs/include ${MUSIC_CJSON_DIR}
)
target_compile_definitions(music_song_url_test PRIVATE
    CONFIG_MT_LOG_DEFAULT_LEVEL=0 CONFIG_MUSIC_SERVICE_MAX_RESPONSE_BYTES=524288
)
target_compile_options(music_song_url_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(music_song_url_test PRIVATE -Wl,--gc-sections)
target_link_libraries(music_song_url_test PRIVATE Threads::Threads)
configure_music_host_target(music_song_url_test)
add_test(NAME music_song_url_test COMMAND music_song_url_test)

set(MUSIC_PNG_DIR ${CMAKE_CURRENT_LIST_DIR}/../../../../../../managed_components/espressif__libpng/libpng)
configure_file(${MUSIC_PNG_DIR}/scripts/pnglibconf.h.prebuilt pnglibconf.h COPYONLY)
add_executable(music_lyric_test
    music_lyric_test.c
    ../../src/music_media.c
    ../../src/music_snapshot.c
    ${MUSIC_SIM_DIR}/ports/sim_base64.c
    ${MUSIC_CJSON_DIR}/cJSON.c
)
target_include_directories(music_lyric_test PRIVATE
    ../../include ../../src ../../../event_bus/include ../../../mt_log/include
    ${MUSIC_SIM_DIR}/stubs/include ${MUSIC_CJSON_DIR} ${MUSIC_PNG_DIR} ${CMAKE_CURRENT_BINARY_DIR}
)
target_compile_definitions(music_lyric_test PRIVATE CONFIG_MT_LOG_DEFAULT_LEVEL=3)
target_compile_options(music_lyric_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(music_lyric_test PRIVATE -Wl,--gc-sections)
configure_music_host_target(music_lyric_test)
add_test(NAME music_lyric_test COMMAND music_lyric_test)
