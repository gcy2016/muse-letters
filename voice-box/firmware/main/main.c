// Voice-box firmware 1.4.1-voice entry point (ESP32-S3-N16R8, 480x320 LVGL UI V1.2).
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_chip_info.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "audio_hal.h"
#include "box_prefs.h"
#include "box_sync.h"
#include "cloud_client.h"
#include "gw_watch.h"
#include "http_extra.h"
#include "ota_update.h"
#include "screen.h"
#include "ui_manager.h"
#include "voice_app.h"
#include "voice_config.h"
#include "wg_tunnel.h"
#include "wifi_ap.h"
#include "wol.h"
#include "ws_server.h"

static const char *TAG = "main";

#if CONFIG_RELAY_STATUS_LED_GPIO >= 0
static void status_led_init(void) {
  gpio_config_t cfg = {
      .pin_bit_mask = 1ULL << CONFIG_RELAY_STATUS_LED_GPIO,
      .mode = GPIO_MODE_OUTPUT,
      .pull_up_en = GPIO_PULLUP_DISABLE,
      .pull_down_en = GPIO_PULLDOWN_DISABLE,
      .intr_type = GPIO_INTR_DISABLE,
  };
  gpio_config(&cfg);
  gpio_set_level(CONFIG_RELAY_STATUS_LED_GPIO, 0);
}
#endif

static void status_task(void *arg) {
  (void)arg;
#if CONFIG_RELAY_STATUS_LED_GPIO >= 0
  bool led_on = false;
#endif
  unsigned tick = 0;
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(500));
    tick++;
#if CONFIG_RELAY_STATUS_LED_GPIO >= 0
    led_on = cloud_connected() ? true : !led_on;
    gpio_set_level(CONFIG_RELAY_STATUS_LED_GPIO, led_on ? 1 : 0);
#endif
    if (tick % 10 != 0) {
      continue;
    }

    char ip[16] = "0.0.0.0";
    wifi_get_ap_ip(ip, sizeof(ip));

    voice_status_t vs;
    voice_app_get_status(&vs);
    if (tick == 10 || tick % 60 == 0) {
      audio_diag_t audio;
      audio_hal_get_diag(&audio);
      const uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
      ESP_LOGI(TAG, "voice health: step=%s internal=%u largest=%u mic_ok=%lu mic_err=%lu",
               vs.init_step, (unsigned)heap_caps_get_free_size(caps),
               (unsigned)heap_caps_get_largest_free_block(caps),
               (unsigned long)audio.mic_ok_cnt, (unsigned long)audio.mic_err_cnt);
    }
    ESP_LOGI(TAG,
             "fw=%s ap=%s sta=%s cloud=%s route=%s voice=%s(w=%lu,t=%lu) ip=%s heap=%lu uptime=%lus",
             ota_running_version(), wifi_ap_up() ? "up" : "down",
             wifi_sta_up() ? "up" : "down",
             cloud_connected() ? "up"
                               : (cloud_configured() ? "down" : "off"),
             wg_tunnel_get_route_name(),
             voice_state_name(vs.state), (unsigned long)vs.wake_count,
             (unsigned long)vs.turn_count, ip,
             (unsigned long)esp_get_free_heap_size(),
             (unsigned long)(esp_timer_get_time() / 1000000));
  }
}

static esp_err_t nvs_init(void) {
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_LOGW(TAG, "erasing NVS: %s", esp_err_to_name(err));
    ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "nvs erase");
    err = nvs_flash_init();
  }
  return err;
}

#if CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
static void ota_confirm_task(void *arg) {
  (void)arg;
  bool confirmed = false;
  for (int waited = 0; waited < 150 && !confirmed; waited += 2) {
    vTaskDelay(pdMS_TO_TICKS(2000));
    wifi_status_t w;
    wifi_get_status(&w);
    bool core_ok = w.ap_up && (w.saved_count == 0 || w.sta_up);
    bool cloud_ok =
        !cloud_configured() || !w.sta_up || cloud_connected();
    if (core_ok && cloud_ok) {
      ota_confirm_running_image();
      confirmed = true;
    }
  }
  if (!confirmed) {
    wifi_status_t w;
    wifi_get_status(&w);
    bool core_ok = w.ap_up && (w.saved_count == 0 || w.sta_up);
    if (core_ok) {
      ESP_LOGW(TAG, "OTA confirm: cloud check never passed in 150 s; "
                    "confirming anyway (local functions healthy)");
      ota_confirm_running_image();
    } else {
      ESP_LOGE(TAG, "OTA confirm: health checks failed; leaving the image "
                    "unconfirmed so the bootloader rolls back");
    }
  }
  vTaskDelete(NULL);
}
#endif

static void log_mem(const char *stage) {
  size_t dma_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
  size_t dma_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
  size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  ESP_LOGI(TAG, "mem[%s]: int_dma_free=%u int_dma_largest=%u psram_free=%u",
           stage, (unsigned)dma_free, (unsigned)dma_largest, (unsigned)psram_free);
}

void app_main(void) {
  esp_chip_info_t chip;
  esp_chip_info(&chip);
  ESP_LOGI(TAG, "voice-box firmware %s, ESP-IDF %s, %d core(s)",
           ota_running_version(), esp_get_idf_version(), chip.cores);
  ESP_LOGI(TAG, "reset reason: %d", (int)esp_reset_reason());
  log_mem("boot");

  ESP_ERROR_CHECK(nvs_init());
  box_prefs_init();
  box_prefs_t prefs;
  box_prefs_get(&prefs);

  audio_hal_set_volume(prefs.volume_pct);
  audio_hal_set_prompt_tone_en(prefs.prompt_tone_en);
  audio_hal_set_msg_tone_en(prefs.msg_tone_en);
  audio_hal_set_mic_muted(prefs.mic_muted);
  audio_hal_set_bt_tx_en(prefs.bt_tx_en);

  voice_config_init();
  wol_init();

  // Initialize SPIFFS cache + SNTP clock (non-blocking) before UI reads initial state.
  box_sync_init();

  // #257 hardened display init keeps backlight OFF until ui_manager renders first frame.
  bool lcd_ok = screen_init();
  if (lcd_ok) {
    if (ui_manager_start() != ESP_OK) {
      ESP_LOGE(TAG, "ui_manager_start failed; falling back to legacy status screen");
      screen_status("XIAO LU", "UI init err", "");
      screen_backlight_enable(prefs.brightness_pct);
    }
  } else {
    ESP_LOGE(TAG, "screen_init failed");
  }
  log_mem("after_ui");

#if CONFIG_RELAY_STATUS_LED_GPIO >= 0
  status_led_init();
#endif

  ESP_ERROR_CHECK(wifi_start());
  log_mem("after_wifi");

  if (ws_server_start() != ESP_OK) {
    ESP_LOGE(TAG, "web server failed to start; continuing without it");
  }

  if (cloud_start() != ESP_OK) {
    ESP_LOGE(TAG, "cloud link task failed to start; local AP only");
  }

  box_sync_start();
  http_extra_start();
  gw_watch_start();

  // Voice pipeline failure (e.g. ES7210 mic detached on bench) must NOT disturb the UI.
  log_mem("before_voice");
  esp_err_t voice_err = voice_app_start();
  if (voice_err != ESP_OK) {
    voice_status_t vs;
    voice_app_get_status(&vs);
    ESP_LOGE(TAG, "voice start failed at %s: %s; largest internal block=%u",
             vs.init_step, esp_err_to_name(voice_err),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  }
  log_mem("after_voice");

  char ip[16] = "192.168.4.1";
  wifi_get_ap_ip(ip, sizeof(ip));
  ESP_LOGI(TAG, "join Wi-Fi \"%s\", then open https://%s/",
           CONFIG_RELAY_AP_SSID, ip);

  if (xTaskCreate(status_task, "status", 4096, NULL, 3, NULL) != pdPASS) {
    ESP_LOGE(TAG, "status task not created");
  }
#if CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
  xTaskCreate(ota_confirm_task, "ota_confirm", 3072, NULL, 2, NULL);
#endif
}
