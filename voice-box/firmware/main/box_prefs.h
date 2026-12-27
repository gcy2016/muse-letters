// NVS-backed unified user preferences for voice-box UI V1.2 (480x320 landscape).
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  BOX_NIGHT_OFF = 0,
  BOX_NIGHT_ON = 1,
  BOX_NIGHT_SCHEDULE = 2,
} box_night_mode_t;

typedef struct {
  uint8_t volume_pct;           // 0..100, unified voice + music + tones
  bool prompt_tone_en;          // wake / end / error tones
  bool msg_tone_en;             // incoming message notification tone
  bool mic_muted;               // persistent mic mute flag
  bool use_24h;                 // true = 24h, false = 12h AM/PM
  uint8_t brightness_pct;       // 10..100 daytime backlight
  uint8_t night_brightness_pct; // 10..100 nighttime backlight
  uint8_t night_mode;           // box_night_mode_t
  uint16_t night_start_min;     // minutes since 00:00 (default 23*60=1380)
  uint16_t night_end_min;       // minutes since 00:00 (default 7*60=420)
  bool backlight_pwm_ok;        // false hides brightness controls in UI
  char weather_city[32];        // UTF-8 city name (default "重庆")
  char love_start_date[16];     // "YYYY-MM-DD" or empty to hide row
  bool bt_tx_en;                // true = MINI D1 BT wireless ON, false = wired AUX
} box_prefs_t;

esp_err_t box_prefs_init(void);
void box_prefs_get(box_prefs_t *out);
esp_err_t box_prefs_set(const box_prefs_t *prefs);

// Convenience setters (save to NVS immediately).
esp_err_t box_prefs_set_volume(uint8_t pct);
esp_err_t box_prefs_set_mic_muted(bool muted);
esp_err_t box_prefs_set_brightness(uint8_t pct);
esp_err_t box_prefs_set_night_brightness(uint8_t pct);
esp_err_t box_prefs_set_night_mode(box_night_mode_t mode);
esp_err_t box_prefs_set_night_window(uint16_t start_min, uint16_t end_min);
esp_err_t box_prefs_set_24h(bool use_24h);
esp_err_t box_prefs_set_prompt_tone(bool en);
esp_err_t box_prefs_set_msg_tone(bool en);
esp_err_t box_prefs_set_backlight_pwm_ok(bool ok);
esp_err_t box_prefs_set_weather_city(const char *city);
esp_err_t box_prefs_set_love_start_date(const char *ymd);
esp_err_t box_prefs_set_bt_tx_en(bool en);

// Returns true if night mode is active at `now` (if NULL, uses localtime).
bool box_prefs_is_night_now(const struct tm *now);

// Clears Wi-Fi, personal prefs, musiccfg, and /storage cache while PRESERVING
// cloud relay token (relay_cloud) and voice gateway config (voicecfg), then restarts.
esp_err_t box_prefs_factory_reset(void);

#ifdef __cplusplus
}
#endif
