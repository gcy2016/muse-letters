#include "gw_watch.h"
#include <stdio.h>
#include <string.h>
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "voice_config.h"
#include "wifi_ap.h"
#include "wol.h"

static const char *TAG = "gw_watch";
#define GW_WATCH_PERIOD_MS 60000
#define GW_WOL_MIN_INTERVAL_MS 120000
#define GW_LAPTOP_MAC "7C-10-C9-AE-5C-7F"

static volatile bool s_gateway_ok = true;
static int64_t s_last_wol_ms = -GW_WOL_MIN_INTERVAL_MS;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

// Extract host from http://a.b.c.d[:port][/path]; true if RFC1918 private.
static bool gateway_is_private(const char *url) {
  const char *p = strstr(url, "://");
  if (!p) return false;
  p += 3;
  unsigned a = 0, b = 0;
  if (sscanf(p, "%u.%u.", &a, &b) != 2) return false;
  return a == 10 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168);
}

static bool probe_health(void) {
  char url[192];
  snprintf(url, sizeof(url), "%s/health", voice_config_get_url());
  esp_http_client_config_t cfg = {.url = url, .timeout_ms = 3000};
  esp_http_client_handle_t h = esp_http_client_init(&cfg);
  if (!h) return false;
  bool ok = esp_http_client_perform(h) == ESP_OK &&
            esp_http_client_get_status_code(h) == 200;
  esp_http_client_cleanup(h);
  return ok;
}

static void maybe_wake_laptop(const char *why) {
  int64_t t = now_ms();
  if (t - s_last_wol_ms < GW_WOL_MIN_INTERVAL_MS) return;
  s_last_wol_ms = t;
  ESP_LOGW(TAG, "gateway unreachable (%s); WoL -> %s", why, GW_LAPTOP_MAC);
  wol_result_t res;
  wol_send(GW_LAPTOP_MAC, "gw_watch", &res);
}

void gw_watch_notify_unreachable(void) {
  if (gateway_is_private(voice_config_get_url())) maybe_wake_laptop("turn");
}

bool gw_watch_gateway_ok(void) { return s_gateway_ok; }

static void gw_watch_task(void *arg) {
  (void)arg;
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(GW_WATCH_PERIOD_MS));
    if (!wifi_sta_up()) continue;
    if (!gateway_is_private(voice_config_get_url())) continue;
    s_gateway_ok = probe_health();
    if (!s_gateway_ok) maybe_wake_laptop("probe");
  }
}

void gw_watch_start(void) {
  xTaskCreate(gw_watch_task, "gw_watch", 4096, NULL, 3, NULL);
}
