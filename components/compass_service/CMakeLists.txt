idf_component_register(
    SRCS "src/compass_service.c" "src/compass_math.c" "src/compass_sweep.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES esp_timer heap imu_service power_service
)
