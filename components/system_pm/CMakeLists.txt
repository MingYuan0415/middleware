idf_component_register(
    SRCS "src/system_pm.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES
        mt_log
        esp_pm
        esp_timer
        esp_driver_gpio
        esp_hw_support
)

if(IDF_TARGET STREQUAL "esp32s31")
    target_sources(${COMPONENT_LIB} PRIVATE "src/system_pm_idle.c")
endif()
