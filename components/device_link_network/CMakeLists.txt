idf_component_register(
    SRCS "src/dln_host.c" "src/device_link_network.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES ble_runtime freertos heap
)
