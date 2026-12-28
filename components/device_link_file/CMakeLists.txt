idf_component_register(
    SRCS "src/device_link_file.c" "src/file_transfer_store.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES ble_runtime file_service sd_storage_service freertos heap mbedtls vfs mt_log
)
