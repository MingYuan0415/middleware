idf_component_register(
    SRCS "src/network_http.c" "src/network_http_diagnostic.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_http_client
    PRIV_REQUIRES device_link_network tcp_transport esp-tls mbedtls freertos esp_timer
                  mt_log heap lwip
)

if(CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS)
    set(probe_ca "${CMAKE_BINARY_DIR}/p4-ca.pem")
    if(EXISTS "${probe_ca}")
        target_add_binary_data(${COMPONENT_LIB} "${probe_ca}" TEXT)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE NETWORK_HTTP_PROBE_CA=1)
    endif()
endif()
