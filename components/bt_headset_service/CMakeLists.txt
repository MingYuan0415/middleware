idf_build_get_property(_target IDF_TARGET)
if(NOT _target STREQUAL "esp32s31")
    idf_component_register()
    return()
endif()

idf_component_register(
    SRCS "src/bt_headset_service.c" "src/bt_headset_list.c" "src/bt_headset_link.c"
         "src/bt_headset_audio.c" "src/bt_headset_pcm.c" "src/bt_headset_media.c"
    INCLUDE_DIRS "include"
    REQUIRES event_bus
    PRIV_REQUIRES bt freertos mt_log nv_storage nvs_flash esp_timer
                  audio_service music_service espressif__esp_audio_effects
)
