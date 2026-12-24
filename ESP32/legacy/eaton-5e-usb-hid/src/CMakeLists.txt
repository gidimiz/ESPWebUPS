idf_component_register(
    SRCS "main.cpp" "led_controller.cpp" "ups_controller.cpp" "ups_mqtt.cpp"
    INCLUDE_DIRS "."
    REQUIRES esp_wifi esp_event esp_netif nvs_flash esp_http_server mqtt
)
