# ESP32-S3 platform layer: HAL, transports (BLE/WebSocket/serial), Wi-Fi, storage, OTA.
idf_component_register(SRCS "src/platform.c" "src/hal_spi.c" "src/ble.c" "src/wifi.c" "src/serial.c" "src/ota.c" "src/storage.c"
                       INCLUDE_DIRS "include"
                       REQUIRES ca_core esp_driver_spi esp_driver_gpio esp_driver_usb_serial_jtag bt esp_wifi
                                esp_netif esp_event esp_http_server esp_https_ota app_update nvs_flash esp_timer
                                mbedtls esp_partition joltwallet__littlefs espressif__mdns esp_system esp_hw_support)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-format-truncation)
