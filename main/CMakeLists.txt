set(prov "$ENV{IDF_PATH}/components/wifi_provisioning")
idf_component_register(
    SRCS "main.c" "receiver.c" "${CMAKE_CURRENT_LIST_DIR}/../third_party/esp-halow/halow/mmhalow.c"
         "${prov}/proto-c/wifi_config.pb-c.c" "${prov}/proto-c/wifi_scan.pb-c.c"
         "${prov}/proto-c/wifi_constants.pb-c.c"
    INCLUDE_DIRS "." "${prov}/proto-c" "../third_party/esp-halow/halow"
    PRIV_REQUIRES halow nvs_flash esp_netif esp_event esp_wifi esp_timer esp_driver_gpio
                  esp_driver_rmt lwip bt protocomm protobuf-c esp_hosted esp_wifi_remote)
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=mmhal_init")
