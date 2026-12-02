idf_component_register(SRCS "src/tg_zigbee.c" "src/zigbee_state.c" INCLUDE_DIRS "include"
    REQUIRES esp-zigbee-lib nvs_flash freertos esp_timer esp_coex)
