set(srcs "stream_tx.c"
         "audio_source.c"
         "track_store.c"
         "mp3_player.c"
         "player_state.c"
         "main.c")

if(CONFIG_PLAYER_UI_ENABLE)
    list(APPEND srcs "ui.c" "screenshot.c"
                     "font_jp_20.c" "font_jp_32.c")
endif()

if(CONFIG_BT_BLUEDROID_ENABLED)
    list(APPEND srcs "bluedroid/central.c"
                     "bluedroid/ble_transfer.c")
else()
    # NimBLE: transfer service is a stub (Bluedroid-only feature);
    # stored-track playback still builds.
    list(APPEND srcs "nimble/central.c"
                     "nimble/ble_transfer.c")
endif()

idf_component_register(SRCS ${srcs}
                       INCLUDE_DIRS "."
                       REQUIRES bt nvs_flash esp_audio_codec spiffs
                                esp_timer esp_hw_support console
                                esp_driver_i2c esp_driver_gpio
                                esp_driver_spi esp_lcd esp_lcd_co5300
                                esp_lcd_touch esp_lcd_touch_cst9220
                                esp_lvgl_port lvgl)
