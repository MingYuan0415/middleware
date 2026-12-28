idf_build_get_property(_camera_target IDF_TARGET)
if(NOT _camera_target STREQUAL "esp32p4" AND NOT _camera_target STREQUAL "esp32s31")
    idf_component_register()
    return()
endif()

idf_component_register(
    SRCS "src/camera_service.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES bsp freertos heap esp_driver_ppa
)

if(CONFIG_IDF_TARGET_ESP32S31)
    target_compile_definitions(${COMPONENT_LIB} PUBLIC MT_CAMERA_SQUARE=1)
endif()
