idf_component_register(
    SRCS "main.c" "wifi_ap.c" "ws_server.c" "cloud_client.c" "ota_update.c"
         "voice_config.c" "audio_hal.c" "mp3_player.c" "voice_gateway.c"
         "voice_app.c" "wol.c" "music_player.c" "screen.c" "gw_watch.c"
         "wg_tunnel.c" "http_extra.c" "box_prefs.c" "box_sync.c"
         "ui/ui_theme.c" "ui/ui_lulu.c" "ui/ui_manager.c" "ui/ui_home.c"
         "ui/ui_voice.c" "ui/ui_music.c" "ui/ui_interact.c" "ui/ui_settings.c"
         "ui/assets/lulu_sprites.c" "ui/assets/font_cn_16.c"
         "ui/assets/font_cn_20.c" "ui/assets/font_clock_48.c"
    INCLUDE_DIRS "." "ui" "ui/assets"
    REQUIRES esp_wifi esp_netif nvs_flash esp_http_server esp_https_server
             esp_http_client esp_websocket_client app_update mbedtls
             driver esp_timer json esp-sr esp_audio_codec spiffs lvgl
             esp_wireguard
    EMBED_TXTFILES "certs/servercert.pem" "certs/privkey.pem"
                   "certs/relay-ca.pem" "certs/ota-sign.pub.pem"
)
