idf_component_register(
    SRCS "main.c"
    PRIV_REQUIRES esp_wifi esp_event esp_netif nvs_flash esp_driver_tsens esp_driver_gpio protocol_examples_common
    INCLUDE_DIRS "."
)
