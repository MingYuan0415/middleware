idf_component_register(
    SRCS "src/network_service.c" "src/network_request.c"
    INCLUDE_DIRS "include"
    REQUIRES network_http esp_http_client
    PRIV_REQUIRES esp_timer freertos time_service
)
