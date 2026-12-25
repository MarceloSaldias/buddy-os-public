set(SRCS
    "main.c"
    "board/buddy_power.c"
    "board/buddy_imu.c"
    "board/buddy_audio.c"
    "board/buddy_tone.c"
    "board/buddy_board.c"
    "services/buddy_wifi.c"
    "services/buddy_ota.c"
    "services/buddy_batlog.c"
    "services/buddy_perf.c"
    "services/buddy_crash.c"
    "services/buddy_observe.c"
    "ui/buddy_ui_diag.c"
    "ui/buddy_face.c"
    "ui/buddy_confetti.c"
    "ui/buddy_mood.c"
    "ui/buddy_motion.c"
    "ui/buddy_voice.c"
    "ui/buddy_ui_pebble.c"
    "ui/buddy_ui.c"
)

set(REQUIRES
    nvs_flash
    driver
    esp_timer
    esp_psram
    esp_pm
    esp_lcd
    espressif__esp_lcd_co5300
    esp_wifi
    esp_netif
    esp_event
    esp_http_client
    esp_http_server
    app_update
    esp_app_format
    mbedtls
    json
    spiffs
    espressif__esp_new_jpeg
)

if(CONFIG_BUDDY_PLUGIN_TAILSCALE)
    list(APPEND SRCS "services/buddy_tailscale.c")
    list(APPEND REQUIRES microlink)
endif()

if(CONFIG_BUDDY_PLUGIN_T3)
    list(APPEND SRCS
        "services/buddy_osvaldo.c"
        "ui/buddy_ui_inbox.c"
    )
endif()

if(CONFIG_BUDDY_PLUGIN_TUTORIAL)
    list(APPEND SRCS "plugins/tutorial/buddy_plugin_tutorial.c")
endif()

if(CONFIG_BUDDY_PLUGIN_MESSAGES)
    list(APPEND SRCS
        "ui/fonts/buddy_font_es_18.c"
        "ui/fonts/buddy_font_es_22.c"
        "ui/fonts/buddy_font_es_24.c"
        "ui/fonts/buddy_font_es_28.c"
        "plugins/messages/buddy_mjpeg.c"
        "plugins/messages/buddy_msg_service.c"
        "plugins/messages/buddy_msg_sound.c"
        "plugins/messages/buddy_plugin_messages.c"
    )
endif()

idf_component_register(
    SRCS ${SRCS}
    INCLUDE_DIRS
        "."
        "board"
        "services"
        "ui"
        "ui/fonts"
        "plugins/messages"
        "plugins/tutorial"
    REQUIRES ${REQUIRES}
)

# Keep IDF's panic printer intact and mirror its bounded Xtensa PC list.
target_link_options(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=panic_print_backtrace" "-Wl,--wrap=panic_print_hex")
