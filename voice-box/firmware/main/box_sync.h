// Cloud sync, SNTP clock, SPIFFS cache, inbox (20 msgs), daily quote,
// weather, and miss-you rate limiting for voice-box UI V1.2.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BOX_INBOX_MAX 20
#define BOX_MSG_ID_LEN 40
#define BOX_MSG_TEXT_LEN 384
#define BOX_MSG_URL_LEN 256
#define BOX_QUOTE_SHORT_LEN 96
#define BOX_QUOTE_LONG_LEN 512

typedef enum {
  BOX_WEATHER_UNKNOWN = 0,
  BOX_WEATHER_SUNNY,
  BOX_WEATHER_CLOUDY,
  BOX_WEATHER_OVERCAST,
  BOX_WEATHER_RAIN,
  BOX_WEATHER_SNOW,
  BOX_WEATHER_FOG,
  BOX_WEATHER_THUNDER,
} box_weather_icon_t;

typedef struct {
  bool valid;
  bool stale;               // true when offline / last fetch failed
  char city[32];
  int16_t temp_c;
  bool details;
  int16_t feels_c, low_c, high_c, humidity, wind_kmh, rain_pct;
  char desc[24];
  box_weather_icon_t icon;
  int64_t updated_epoch;    // unix epoch seconds of last successful update
} box_weather_t;

typedef struct {
  bool valid;
  char date_ymd[16];        // "YYYY-MM-DD"
  char short_text[BOX_QUOTE_SHORT_LEN];
  char long_text[BOX_QUOTE_LONG_LEN];
  char special_tag[32];     // e.g. "birthday", "anniversary", "valentine", "newyear", ""
  char special_title[48];   // e.g. "恋爱纪念日快乐"
  char voice_url[BOX_MSG_URL_LEN];
  char love_start_date[16]; // optional override from server/mock
} box_daily_t;

typedef enum {
  BOX_MSG_TEXT = 0,
  BOX_MSG_VOICE = 1,
} box_msg_type_t;

typedef struct {
  char id[BOX_MSG_ID_LEN];
  char sender[32];
  char text[BOX_MSG_TEXT_LEN];
  char voice_url[BOX_MSG_URL_LEN];
  uint16_t voice_dur_sec;
  uint8_t type;             // box_msg_type_t
  bool read;
  int64_t ts_epoch;
} box_message_t;

typedef enum {
  MISS_YOU_OK = 0,
  MISS_YOU_THROTTLED,       // clicked again within 10 s
  MISS_YOU_NOT_CONNECTED,   // remote channel not configured / mock off
  MISS_YOU_OFFLINE,         // Wi-Fi offline
  MISS_YOU_FAILED,          // send failed / mock fail
  MISS_YOU_SENDING,         // async send in flight, awaiting server ACK
} miss_you_result_t;

typedef void (*miss_you_done_cb_t)(miss_you_result_t result, void *user_data);

typedef enum {
  MISS_YOU_MODE_NOT_CONNECTED = 0,
  MISS_YOU_MODE_MOCK_OK = 1,
  MISS_YOU_MODE_MOCK_FAIL = 2,
} miss_you_mode_t;

typedef void (*box_sync_event_cb_t)(void);
typedef void (*box_new_msg_cb_t)(const box_message_t *msg, bool silent);

esp_err_t box_sync_init(void);
esp_err_t box_sync_start(void);

// Callbacks fired when cached data or inbox changes (UI subscribes).
void box_sync_set_data_cb(box_sync_event_cb_t cb);
void box_sync_set_new_msg_cb(box_new_msg_cb_t cb);

// Time helpers (default CST-8 Beijing time).
bool box_time_synced(void);
int box_love_days(const struct tm *now); // -1 if love_start_date unset/invalid

// Weather & daily quote.
#define BOX_CITY_COUNT 4
const char *box_weather_city_name(unsigned index);
const char *box_weather_district(const char *city);
void box_sync_get_weather(box_weather_t *out);
void box_sync_get_daily(box_daily_t *out);
void box_sync_set_weather_local(const box_weather_t *w);
void box_sync_set_daily_local(const box_daily_t *d);
void box_sync_request_refresh(void);

// Inbox (persisted to /storage/inbox.json, max 20, deduplicated by id).
size_t box_inbox_count(void);
size_t box_inbox_unread_count(void);
bool box_inbox_get(size_t index, box_message_t *out); // 0 = newest
bool box_inbox_add(const box_message_t *msg, bool *out_is_dup);
bool box_inbox_mark_read(const char *id);
void box_inbox_clear(void);

// Miss-you button with 10s rate limit.
miss_you_result_t box_send_miss_you(void);
miss_you_result_t box_send_miss_you_async(miss_you_done_cb_t cb, void *user_data);
int box_miss_you_cooldown_sec(void);
void box_set_miss_you_mode(miss_you_mode_t mode);
miss_you_mode_t box_get_miss_you_mode(void);

// Clear cached JSON files on SPIFFS (used by factory reset).
void box_sync_clear_cache(void);

#ifdef __cplusplus
}
#endif
