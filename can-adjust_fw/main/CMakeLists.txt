idf_component_register(SRCS "app_main.c"
                       INCLUDE_DIRS "."
                       REQUIRES ca_core ca_esp nvs_flash esp_timer app_update)
