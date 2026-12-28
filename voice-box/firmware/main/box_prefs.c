#include "box_prefs.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

static const char *TAG = "box_prefs";
#define PREFS_NS "box_prefs"
#define PREFS_KEY "cfg_v1"

static SemaphoreHandle_t s_lock;
static box_prefs_t s_prefs;

static void prefs_defaults(box_prefs_t *p) {
  memset(p, 0, sizeof(*p));
  p->volume_pct = 100;
  p->prompt_tone_en = true;
  p->msg_tone_en = true;
  p->mic_muted = false;
  p->use_24h = true;
  p->brightness_pct = 80;
  p->night_brightness_pct = 15;
  p->night_mode = BOX_NIGHT_SCHEDULE;
  p->night_start_min = 23 * 60;
  p->night_end_min = 7 * 60;
  p->backlight_pwm_ok = true;
  strlcpy(p->weather_city, "重庆", sizeof(p->weather_city));
  p->love_start_date[0] = '\0';
  p->bt_tx_en = true;
}

static void prefs_clamp(box_prefs_t *p) {
  if (p->volume_pct > 100) p->volume_pct = 100;
  if (p->brightness_pct < 10) p->brightness_pct = 10;
  if (p->brightness_pct > 100) p->brightness_pct = 100;
  if (p->night_brightness_pct < 10) p->night_brightness_pct = 10;
  if (p->night_brightness_pct > 100) p->night_brightness_pct = 100;
  if (p->night_mode > BOX_NIGHT_SCHEDULE) p->night_mode = BOX_NIGHT_SCHEDULE;
  p->night_start_min %= 1440;
  p->night_end_min %= 1440;
  p->weather_city[sizeof(p->weather_city) - 1] = '\0';
  p->love_start_date[sizeof(p->love_start_date) - 1] = '\0';
  if (p->weather_city[0] == '\0') {
    strlcpy(p->weather_city, "重庆", sizeof(p->weather_city));
  }
}

static esp_err_t prefs_save_locked(void) {
  nvs_handle_t h;
  esp_err_t err = nvs_open(PREFS_NS, NVS_READWRITE, &h);
  if (err != ESP_OK) return err;
  err = nvs_set_blob(h, PREFS_KEY, &s_prefs, sizeof(s_prefs));
  if (err == ESP_OK) err = nvs_commit(h);
  nvs_close(h);
  return err;
}

esp_err_t box_prefs_init(void) {
  if (s_lock == NULL) {
    s_lock = xSemaphoreCreateMutex();
  }
  prefs_defaults(&s_prefs);

  nvs_handle_t h;
  if (nvs_open(PREFS_NS, NVS_READONLY, &h) == ESP_OK) {
    box_prefs_t tmp;
    prefs_defaults(&tmp);
    size_t len = sizeof(tmp);
    if (nvs_get_blob(h, PREFS_KEY, &tmp, &len) == ESP_OK &&
        (len == sizeof(tmp) || len == offsetof(box_prefs_t, bt_tx_en))) {
      s_prefs = tmp;
      prefs_clamp(&s_prefs);
    }
    nvs_close(h);
  }
  ESP_LOGI(TAG, "prefs loaded: vol=%u br=%u mic_muted=%d bt_tx=%d night_mode=%u (%02u:%02u-%02u:%02u) city=%s",
           s_prefs.volume_pct, s_prefs.brightness_pct, (int)s_prefs.mic_muted,
           (int)s_prefs.bt_tx_en, s_prefs.night_mode,
           s_prefs.night_start_min / 60, s_prefs.night_start_min % 60,
           s_prefs.night_end_min / 60, s_prefs.night_end_min % 60,
           s_prefs.weather_city);
  return ESP_OK;
}

void box_prefs_get(box_prefs_t *out) {
  if (out == NULL) return;
  if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
  *out = s_prefs;
  if (s_lock) xSemaphoreGive(s_lock);
}

esp_err_t box_prefs_set(const box_prefs_t *prefs) {
  if (prefs == NULL) return ESP_ERR_INVALID_ARG;
  if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
  s_prefs = *prefs;
  prefs_clamp(&s_prefs);
  esp_err_t err = prefs_save_locked();
  if (s_lock) xSemaphoreGive(s_lock);
  return err;
}

#define SET_FIELD_BODY(assign_stmt) \
  if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY); \
  assign_stmt; \
  prefs_clamp(&s_prefs); \
  esp_err_t err = prefs_save_locked(); \
  if (s_lock) xSemaphoreGive(s_lock); \
  return err;

esp_err_t box_prefs_set_volume(uint8_t pct) { SET_FIELD_BODY(s_prefs.volume_pct = pct); }
esp_err_t box_prefs_set_mic_muted(bool muted) { SET_FIELD_BODY(s_prefs.mic_muted = muted); }
esp_err_t box_prefs_set_brightness(uint8_t pct) { SET_FIELD_BODY(s_prefs.brightness_pct = pct); }
esp_err_t box_prefs_set_night_brightness(uint8_t pct) { SET_FIELD_BODY(s_prefs.night_brightness_pct = pct); }
esp_err_t box_prefs_set_night_mode(box_night_mode_t mode) { SET_FIELD_BODY(s_prefs.night_mode = (uint8_t)mode); }
esp_err_t box_prefs_set_night_window(uint16_t start_min, uint16_t end_min) {
  SET_FIELD_BODY(s_prefs.night_start_min = start_min; s_prefs.night_end_min = end_min);
}
esp_err_t box_prefs_set_24h(bool use_24h) { SET_FIELD_BODY(s_prefs.use_24h = use_24h); }
esp_err_t box_prefs_set_prompt_tone(bool en) { SET_FIELD_BODY(s_prefs.prompt_tone_en = en); }
esp_err_t box_prefs_set_msg_tone(bool en) { SET_FIELD_BODY(s_prefs.msg_tone_en = en); }
esp_err_t box_prefs_set_backlight_pwm_ok(bool ok) { SET_FIELD_BODY(s_prefs.backlight_pwm_ok = ok); }
esp_err_t box_prefs_set_weather_city(const char *city) {
  if (!city || !city[0]) return ESP_ERR_INVALID_ARG;
  SET_FIELD_BODY(strlcpy(s_prefs.weather_city, city, sizeof(s_prefs.weather_city)));
}
esp_err_t box_prefs_set_love_start_date(const char *ymd) {
  SET_FIELD_BODY(strlcpy(s_prefs.love_start_date, ymd ? ymd : "", sizeof(s_prefs.love_start_date)));
}
esp_err_t box_prefs_set_bt_tx_en(bool en) { SET_FIELD_BODY(s_prefs.bt_tx_en = en); }

bool box_prefs_is_night_now(const struct tm *now) {
  box_prefs_t p;
  box_prefs_get(&p);
  if (p.night_mode == BOX_NIGHT_ON) return true;
  if (p.night_mode == BOX_NIGHT_OFF) return false;

  struct tm tmbuf;
  const struct tm *t = now;
  if (t == NULL) {
    time_t epoch = 0;
    time(&epoch);
    localtime_r(&epoch, &tmbuf);
    t = &tmbuf;
  }
  if (t->tm_year + 1900 < 2025) {
    // Clock not synced yet: stay in bright day mode so screen is clearly readable.
    return false;
  }
  int cur = t->tm_hour * 60 + t->tm_min;
  int st = p.night_start_min;
  int en = p.night_end_min;
  if (st == en) return false;
  if (st < en) {
    return cur >= st && cur < en;
  }
  // Crosses midnight (e.g. 23:00 -> 07:00)
  return cur >= st || cur < en;
}

extern esp_err_t wifi_clear_networks(void);
extern void box_sync_clear_cache(void);

esp_err_t box_prefs_factory_reset(void) {
  ESP_LOGW(TAG, "factory reset: clearing personal prefs, Wi-Fi, musiccfg, and cache (keeping cloud/gateway tokens)");
  nvs_handle_t h;
  if (nvs_open(PREFS_NS, NVS_READWRITE, &h) == ESP_OK) {
    nvs_erase_all(h);
    nvs_commit(h);
    nvs_close(h);
  }
  if (nvs_open("musiccfg", NVS_READWRITE, &h) == ESP_OK) {
    nvs_erase_all(h);
    nvs_commit(h);
    nvs_close(h);
  }
  (void)wifi_clear_networks();
  box_sync_clear_cache();
  vTaskDelay(pdMS_TO_TICKS(300));
  esp_restart();
  return ESP_OK;
}
