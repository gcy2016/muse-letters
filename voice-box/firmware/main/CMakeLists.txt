idf_component_register(
    SRCS "main.c" "wifi_ap.c" "ws_server.c" "cloud_client.c" "ota_update.c"
         "voice_config.c" "audio_hal.c" "mp3_player.c" "voice_gateway.c"
         "voice_app.c" "wol.c" "music_player.c" "screen.c" "gw_watch.c" "http_extra.c"
    INCLUDE_DIRS "."
    REQUIRES esp_wifi esp_netif nvs_flash esp_http_server esp_https_server
             esp_http_client esp_websocket_client app_update mbedtls
             driver esp_timer json esp-sr esp_audio_codec
    EMBED_TXTFILES "certs/servercert.pem" "certs/privkey.pem"
                   "certs/relay-ca.pem" "certs/ota-sign.pub.pem"
)
