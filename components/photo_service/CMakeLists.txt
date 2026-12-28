idf_component_register(
    SRCS "src/photo_service.c" "src/photo_store.c" "src/photo_codec.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES freertos heap sd_storage_service vfs
                  espressif__libpng espressif__esp_new_jpeg
)

if(CONFIG_IDF_TARGET_ESP32S31)
    target_compile_definitions(${COMPONENT_LIB} PUBLIC MT_CAMERA_SQUARE=1)
endif()
