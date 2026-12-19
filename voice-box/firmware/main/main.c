// ESP32 base firmware - ESP32-S3 entry point.
//
// The base layer every board gets first: softAP provisioning, STA uplink,
// the outbound cloud link and signed OTA. It carries no application payload;
// feature firmware is built on top of this tree.

#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_chip_info.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "cloud_client.h"
#include "ota_update.h"
#include "voice_app.h"
#include "voice_config.h"
#include "wifi_ap.h"
#include "wol.h"
#include "screen.h"
#include "gw_watch.h"
#include "http_extra.h"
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
    // LED toggles every tick (1 Hz blink); the status line below is printed
    // every 10th tick (5 s) as before.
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
    ESP_LOGI(TAG,
             "fw=%s ap=%s sta=%s cloud=%s voice=%s(w=%lu,t=%lu) ip=%s heap=%lu uptime=%lus",
             ota_running_version(), wifi_ap_up() ? "up" : "down",
             wifi_sta_up() ? "up" : "down",
             cloud_connected() ? "up"
                               : (cloud_configured() ? "down" : "off"),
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
  // Confirm the new image only once it has proven the functions an update
  // could plausibly break: the AP is up, STA joined when networks are
  // saved, and the cloud link came up when it is configured and STA is
  // up.  Survival alone (the old fixed 25 s) would keep an image whose
  // Wi-Fi or cloud path is broken.  If the checks never pass within
  // 150 s, the image stays unconfirmed and the bootloader rolls back --
  // except when only the cloud check is outstanding at the deadline and
  // everything local is healthy, where a server-side outage must not roll
  // back a good image.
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

void app_main(void) {
  esp_chip_info_t chip;
  esp_chip_info(&chip);
  ESP_LOGI(TAG, "ESP32 base firmware %s, ESP-IDF %s, %d core(s)",
           ota_running_version(), esp_get_idf_version(), chip.cores);
  ESP_LOGI(TAG, "reset reason: %d", (int)esp_reset_reason());

  ESP_ERROR_CHECK(nvs_init());
  voice_config_init();
  wol_init();
  if (screen_init()) screen_status("XIAO LU", "ready", "say ni hao xiao lu");
#if CONFIG_RELAY_STATUS_LED_GPIO >= 0
  status_led_init();
#endif

  // Netif/lwIP must exist before the HTTP server opens its listening socket.
  ESP_ERROR_CHECK(wifi_start());

  if (ws_server_start() != ESP_OK) {
    ESP_LOGE(TAG, "web server failed to start; continuing without it");
  }

  if (cloud_start() != ESP_OK) {
    ESP_LOGE(TAG, "cloud link task failed to start; local AP only");
  }

  http_extra_start();
  gw_watch_start();

  if (voice_app_start() != ESP_OK) {
    ESP_LOGE(TAG, "voice terminal failed to start; base services still running");
  }

  char ip[16] = "192.168.4.1";
  wifi_get_ap_ip(ip, sizeof(ip));
  ESP_LOGI(TAG, "join Wi-Fi \"%s\", then open https://%s/",
           CONFIG_RELAY_AP_SSID, ip);

  if (xTaskCreate(status_task, "status", 4096, NULL, 3, NULL) != pdPASS) {
    ESP_LOGE(TAG, "status task not created");
  }
#if CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
  // A freshly flashed OTA image stays in PENDING_VERIFY until the confirm
  // task's health checks pass (see ota_confirm_task); a crash, a boot loop
  // or broken Wi-Fi/cloud keeps it unconfirmed and the old slot returns.
  xTaskCreate(ota_confirm_task, "ota_confirm", 3072, NULL, 2, NULL);
#endif
}
