idf_component_register(
    SRCS "src/battery_history.c" "src/battery_policy.c" "src/battery_service.c"
    INCLUDE_DIRS "include"
    REQUIRES power_service
    PRIV_REQUIRES app_storage chore_service esp_timer freertos heap mt_log nv_storage nvs_flash time_service
)
