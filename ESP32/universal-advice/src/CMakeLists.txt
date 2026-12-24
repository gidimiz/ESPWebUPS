idf_component_register(
    SRCS
        "main.cpp"
        "led_controller.cpp"
        "advice_protocol.cpp"
        "advice_usb_transport.cpp"
        "ups_controller.cpp"
        "ups_mqtt.cpp"
    INCLUDE_DIRS "."
    REQUIRES usb esp_wifi esp_event esp_netif nvs_flash esp_http_server mqtt espressif__led_strip
)
