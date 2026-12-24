idf_build_get_property(_camera_target IDF_TARGET)
if(NOT _camera_target STREQUAL "esp32p4")
    idf_component_register()
    return()
endif()

idf_component_register(
    SRCS "src/camera_service.c"
         "src/camera_photo.c"
         "src/photo_store.c"
         "src/photo_codec.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES bsp freertos heap sd_storage_service vfs
                  espressif__libpng espressif__esp_new_jpeg
)
