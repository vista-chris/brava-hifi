idf_component_register(
    SRCS "main.c"
         "aac_dec.c"
         "airplay.c"
         "alac_dec.c"
         "audio_i2s.c"
         "bt_audio.c"
         "cli.c"
         "display.c"
         "dsp.c"
         "font14.c"
         "ir_nec.c"
         "mdns.c"
         "mp3_dec.c"
         "ota.c"
         "radio.c"
         "radio_stations.c"
         "settings.c"
         "text.c"
         "ui.c"
         "webapi.c"
         "wifi.c"
    INCLUDE_DIRS "."
    REQUIRES bt nvs_flash esp_driver_i2s esp_driver_i2c esp_driver_rmt
             esp_driver_gpio helix_aac helix_mp3 esp_wifi esp_netif esp_event lwip
             app_update esp_http_server mbedtls
)
