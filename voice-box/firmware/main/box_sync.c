// Cloud sync, SNTP clock, SPIFFS cache, inbox (20 msgs), daily quote,
// weather, and miss-you rate limiting for voice-box UI V1.2.
#include "box_sync.h"

#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include "audio_hal.h"
#include "box_prefs.h"
#include "cJSON.h"
#include "cloud_client.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_sntp.h"
#include "esp_spiffs.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "wifi_ap.h"

static const char *TAG = "box_sync";

#define STORAGE_BASE "/storage"
#define WEATHER_PATH "/storage/weather.json"
#define DAILY_PATH "/storage/daily.json"
#define INBOX_PATH "/storage/inbox.json"

#define WEATHER_REFRESH_MS (30 * 60 * 1000LL)
#define SYNC_POLL_MS 30000
#define MISS_YOU_COOLDOWN_US (10 * 1000000LL)
#define HTTP_RESP_MAX 4096

static SemaphoreHandle_t s_lock;
static TaskHandle_t s_sync_task;
static bool s_spiffs_mounted;
static bool s_sntp_started;

static box_weather_t s_weather;
static box_daily_t s_daily;
static EXT_RAM_BSS_ATTR box_message_t s_inbox[BOX_INBOX_MAX];
static size_t s_inbox_count;

static box_sync_event_cb_t s_data_cb;
static box_new_msg_cb_t s_new_msg_cb;

static miss_you_mode_t s_miss_you_mode = MISS_YOU_MODE_NOT_CONNECTED;
static bool s_miss_you_sent_once;
static int64_t s_last_miss_you_us;
static volatile bool s_miss_sending;

static int64_t s_last_weather_fetch_ms = -WEATHER_REFRESH_MS;
static char s_daily_fetched_ymd[16];
static bool s_daily_fetched_boot;
static volatile bool s_force_refresh;

static void lock(void) {
  if (s_lock != NULL) xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void) {
  if (s_lock != NULL) xSemaphoreGive(s_lock);
}

// Howard Hinnant's exact civil-date to days-since-1970-01-01 conversion.
static int64_t days_from_civil(int y, unsigned m, unsigned d) {
  y -= (m <= 2);
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

static bool parse_ymd(const char *s, int *y, int *m, int *d) {
  if (s == NULL || s[0] == '\0') return false;
  int yy = 0, mm = 0, dd = 0;
  if (sscanf(s, "%d-%d-%d", &yy, &mm, &dd) != 3) return false;
  if (yy < 1900 || yy > 2100 || mm < 1 || mm > 12 || dd < 1 || dd > 31) {
    return false;
  }
  *y = yy;
  *m = mm;
  *d = dd;
  return true;
}

static bool parse_http_date_to_epoch(const char *hdr, time_t *out_epoch) {
  if (hdr == NULL || out_epoch == NULL) return false;
  // Format: "Fri, 25 Dec 2026 14:30:00 GMT"
  const char *p = strchr(hdr, ',');
  if (p != NULL) {
    p++;
  } else {
    p = hdr;
  }
  while (*p == ' ') p++;
  int day = 0, year = 0, hh = 0, mm = 0, ss = 0;
  char mon[4] = {0};
  if (sscanf(p, "%d %3s %d %d:%d:%d", &day, mon, &year, &hh, &mm, &ss) != 6) {
    return false;
  }
  static const char *k_months[12] = {
      "Jan", "Feb", "Mar", "Apr", "May", "Jun",
      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec",
  };
  int month = 0;
  for (int i = 0; i < 12; i++) {
    if (strcasecmp(mon, k_months[i]) == 0) {
      month = i + 1;
      break;
    }
  }
  if (month == 0 || year < 2025 || year > 2100 || day < 1 || day > 31 ||
      hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 60) {
    return false;
  }
  int64_t days = days_from_civil(year, (unsigned)month, (unsigned)day);
  int64_t epoch = days * 86400LL + (int64_t)hh * 3600 + mm * 60 + ss;
  *out_epoch = (time_t)epoch;
  return true;
}

static void maybe_sync_clock_from_date_hdr(const char *date_val) {
  if (box_time_synced()) return;
  time_t epoch = 0;
  if (!parse_http_date_to_epoch(date_val, &epoch)) return;
  struct timeval tv = {.tv_sec = epoch, .tv_usec = 0};
  if (settimeofday(&tv, NULL) == 0) {
    ESP_LOGI(TAG, "clock synced from HTTP Date header: %s", date_val);
  }
}

typedef struct {
  const char *city, *district, *coords;
} weather_site_t;

// Representative WGS84 points within the requested districts.
static const weather_site_t sites[BOX_CITY_COUNT] = {
    {"重庆", "两江新区", "latitude=29.610&longitude=106.510"},
    {"武汉", "洪山区", "latitude=30.500&longitude=114.340"},
    {"遂宁", "船山区", "latitude=30.525&longitude=105.568"},
    {"成都", "双流区", "latitude=30.574&longitude=103.923"},
};

static const weather_site_t *weather_site(const char *city) {
  for (unsigned i = 0; i < BOX_CITY_COUNT; ++i)
    if (strcmp(city, sites[i].city) == 0) return &sites[i];
  return &sites[0];
}

const char *box_weather_city_name(unsigned index) {
  return index < BOX_CITY_COUNT ? sites[index].city : NULL;
}

const char *box_weather_district(const char *city) {
  return weather_site(city)->district;
}

static box_weather_icon_t parse_weather_icon(const cJSON *item) {
  if (cJSON_IsNumber(item)) {
    int v = item->valueint;
    if (v >= BOX_WEATHER_UNKNOWN && v <= BOX_WEATHER_THUNDER) {
      return (box_weather_icon_t)v;
    }
    return BOX_WEATHER_UNKNOWN;
  }
  if (cJSON_IsString(item) && item->valuestring != NULL) {
    const char *s = item->valuestring;
    if (strcasecmp(s, "sunny") == 0 || strcasecmp(s, "clear") == 0)
      return BOX_WEATHER_SUNNY;
    if (strcasecmp(s, "cloudy") == 0) return BOX_WEATHER_CLOUDY;
    if (strcasecmp(s, "overcast") == 0) return BOX_WEATHER_OVERCAST;
    if (strcasecmp(s, "rain") == 0 || strcasecmp(s, "drizzle") == 0)
      return BOX_WEATHER_RAIN;
    if (strcasecmp(s, "snow") == 0) return BOX_WEATHER_SNOW;
    if (strcasecmp(s, "fog") == 0 || strcasecmp(s, "mist") == 0 ||
        strcasecmp(s, "haze") == 0)
      return BOX_WEATHER_FOG;
    if (strcasecmp(s, "thunder") == 0 || strcasecmp(s, "storm") == 0)
      return BOX_WEATHER_THUNDER;
  }
  return BOX_WEATHER_UNKNOWN;
}

static char *read_file_alloc(const char *path) {
  if (!s_spiffs_mounted) return NULL;
  struct stat st;
  if (stat(path, &st) != 0 || st.st_size <= 0 || st.st_size > 16384) {
    return NULL;
  }
  FILE *f = fopen(path, "r");
  if (f == NULL) return NULL;
  char *buf = malloc((size_t)st.st_size + 1);
  if (buf == NULL) {
    fclose(f);
    return NULL;
  }
  size_t n = fread(buf, 1, (size_t)st.st_size, f);
  fclose(f);
  buf[n] = '\0';
  return buf;
}

static bool write_str_file(const char *path, const char *str) {
  if (!s_spiffs_mounted || str == NULL) return false;
  char tmp_path[64];
  snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
  FILE *f = fopen(tmp_path, "w");
  if (f == NULL) {
    ESP_LOGW(TAG, "open %s failed", tmp_path);
    return false;
  }
  size_t len = strlen(str);
  size_t w = fwrite(str, 1, len, f);
  fflush(f);
  fclose(f);
  if (w != len) {
    unlink(tmp_path);
    return false;
  }
  unlink(path);
  if (rename(tmp_path, path) != 0) {
    unlink(tmp_path);
    return false;
  }
  return true;
}

static void save_weather_locked(void) {
  cJSON *root = cJSON_CreateObject();
  if (root == NULL) return;
  cJSON_AddBoolToObject(root, "valid", s_weather.valid);
  cJSON_AddBoolToObject(root, "stale", s_weather.stale);
  cJSON_AddStringToObject(root, "city", s_weather.city);
  cJSON_AddNumberToObject(root, "temp_c", s_weather.temp_c);
  if (s_weather.details) {
    cJSON_AddNumberToObject(root, "feels_c", s_weather.feels_c);
    cJSON_AddNumberToObject(root, "low_c", s_weather.low_c);
    cJSON_AddNumberToObject(root, "high_c", s_weather.high_c);
    cJSON_AddNumberToObject(root, "humidity", s_weather.humidity);
    cJSON_AddNumberToObject(root, "wind_kmh", s_weather.wind_kmh);
    cJSON_AddNumberToObject(root, "rain_pct", s_weather.rain_pct);
  }
  cJSON_AddStringToObject(root, "desc", s_weather.desc);
  cJSON_AddNumberToObject(root, "icon", (int)s_weather.icon);
  cJSON_AddNumberToObject(root, "updated_epoch",
                          (double)s_weather.updated_epoch);
  char *str = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (str != NULL) {
    write_str_file(WEATHER_PATH, str);
    free(str);
  }
}

static bool weather_number(const cJSON *obj, const char *key, bool daily, int16_t *out) {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
  if (daily && cJSON_IsArray(v)) v = cJSON_GetArrayItem(v, 0);
  if (!cJSON_IsNumber(v) || !isfinite(v->valuedouble) ||
      v->valuedouble < -150 || v->valuedouble > 500) return false;
  *out = (int16_t)lround(v->valuedouble);
  return true;
}

static void load_weather(void) {
  char *str = read_file_alloc(WEATHER_PATH);
  if (str == NULL) return;
  cJSON *root = cJSON_Parse(str);
  free(str);
  if (root == NULL) return;
  box_weather_t w = {0};
  const cJSON *jvalid = cJSON_GetObjectItemCaseSensitive(root, "valid");
  const cJSON *jcity = cJSON_GetObjectItemCaseSensitive(root, "city");
  const cJSON *jtemp = cJSON_GetObjectItemCaseSensitive(root, "temp_c");
  const cJSON *jdesc = cJSON_GetObjectItemCaseSensitive(root, "desc");
  const cJSON *jicon = cJSON_GetObjectItemCaseSensitive(root, "icon");
  const cJSON *jupd = cJSON_GetObjectItemCaseSensitive(root, "updated_epoch");
  w.valid = cJSON_IsTrue(jvalid);
  w.stale = true;  // A boot-time cache is not a fresh observation.
  w.details = weather_number(root, "feels_c", false, &w.feels_c) &&
              weather_number(root, "low_c", false, &w.low_c) &&
              weather_number(root, "high_c", false, &w.high_c) &&
              weather_number(root, "humidity", false, &w.humidity) &&
              weather_number(root, "wind_kmh", false, &w.wind_kmh) &&
              weather_number(root, "rain_pct", false, &w.rain_pct);
  if (cJSON_IsString(jcity) && jcity->valuestring)
    strlcpy(w.city, jcity->valuestring, sizeof(w.city));
  if (cJSON_IsNumber(jtemp)) w.temp_c = (int16_t)jtemp->valueint;
  if (cJSON_IsString(jdesc) && jdesc->valuestring)
    strlcpy(w.desc, jdesc->valuestring, sizeof(w.desc));
  w.icon = parse_weather_icon(jicon);
  if (cJSON_IsNumber(jupd)) w.updated_epoch = (int64_t)jupd->valuedouble;
  cJSON_Delete(root);

  lock();
  s_weather = w;
  unlock();
}

static void save_daily_locked(void) {
  cJSON *root = cJSON_CreateObject();
  if (root == NULL) return;
  cJSON_AddBoolToObject(root, "valid", s_daily.valid);
  cJSON_AddStringToObject(root, "date_ymd", s_daily.date_ymd);
  cJSON_AddStringToObject(root, "short_text", s_daily.short_text);
  cJSON_AddStringToObject(root, "long_text", s_daily.long_text);
  cJSON_AddStringToObject(root, "special_tag", s_daily.special_tag);
  cJSON_AddStringToObject(root, "special_title", s_daily.special_title);
  cJSON_AddStringToObject(root, "voice_url", s_daily.voice_url);
  cJSON_AddStringToObject(root, "love_start_date", s_daily.love_start_date);
  char *str = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (str != NULL) {
    write_str_file(DAILY_PATH, str);
    free(str);
  }
}

static void load_daily(void) {
  char *str = read_file_alloc(DAILY_PATH);
  if (str == NULL) return;
  cJSON *root = cJSON_Parse(str);
  free(str);
  if (root == NULL) return;
  box_daily_t *d = calloc(1, sizeof(*d));
  if (d == NULL) {
    cJSON_Delete(root);
    return;
  }
  const cJSON *jvalid = cJSON_GetObjectItemCaseSensitive(root, "valid");
  const cJSON *jdate = cJSON_GetObjectItemCaseSensitive(root, "date_ymd");
  const cJSON *jshort = cJSON_GetObjectItemCaseSensitive(root, "short_text");
  const cJSON *jlong = cJSON_GetObjectItemCaseSensitive(root, "long_text");
  const cJSON *jtag = cJSON_GetObjectItemCaseSensitive(root, "special_tag");
  const cJSON *jtitle = cJSON_GetObjectItemCaseSensitive(root, "special_title");
  const cJSON *jvurl = cJSON_GetObjectItemCaseSensitive(root, "voice_url");
  const cJSON *jlove =
      cJSON_GetObjectItemCaseSensitive(root, "love_start_date");
  d->valid = cJSON_IsTrue(jvalid);
  if (cJSON_IsString(jdate) && jdate->valuestring)
    strlcpy(d->date_ymd, jdate->valuestring, sizeof(d->date_ymd));
  if (cJSON_IsString(jshort) && jshort->valuestring)
    strlcpy(d->short_text, jshort->valuestring, sizeof(d->short_text));
  if (cJSON_IsString(jlong) && jlong->valuestring)
    strlcpy(d->long_text, jlong->valuestring, sizeof(d->long_text));
  if (cJSON_IsString(jtag) && jtag->valuestring)
    strlcpy(d->special_tag, jtag->valuestring, sizeof(d->special_tag));
  if (cJSON_IsString(jtitle) && jtitle->valuestring)
    strlcpy(d->special_title, jtitle->valuestring, sizeof(d->special_title));
  if (cJSON_IsString(jvurl) && jvurl->valuestring)
    strlcpy(d->voice_url, jvurl->valuestring, sizeof(d->voice_url));
  if (cJSON_IsString(jlove) && jlove->valuestring)
    strlcpy(d->love_start_date, jlove->valuestring, sizeof(d->love_start_date));
  cJSON_Delete(root);

  lock();
  s_daily = *d;
  unlock();
  free(d);
}

static void save_inbox_locked(void) {
  cJSON *arr = cJSON_CreateArray();
  if (arr == NULL) return;
  for (size_t i = 0; i < s_inbox_count; i++) {
    const box_message_t *m = &s_inbox[i];
    cJSON *o = cJSON_CreateObject();
    if (o == NULL) continue;
    cJSON_AddStringToObject(o, "id", m->id);
    cJSON_AddStringToObject(o, "sender", m->sender);
    cJSON_AddStringToObject(o, "text", m->text);
    cJSON_AddStringToObject(o, "voice_url", m->voice_url);
    cJSON_AddNumberToObject(o, "voice_dur_sec", m->voice_dur_sec);
    cJSON_AddNumberToObject(o, "type", m->type);
    cJSON_AddBoolToObject(o, "read", m->read);
    cJSON_AddNumberToObject(o, "ts_epoch", (double)m->ts_epoch);
    cJSON_AddItemToArray(arr, o);
  }
  char *str = cJSON_PrintUnformatted(arr);
  cJSON_Delete(arr);
  if (str != NULL) {
    write_str_file(INBOX_PATH, str);
    free(str);
  }
}

static void load_inbox(void) {
  char *str = read_file_alloc(INBOX_PATH);
  if (str == NULL) return;
  cJSON *arr = cJSON_Parse(str);
  free(str);
  if (!cJSON_IsArray(arr)) {
    if (arr) cJSON_Delete(arr);
    return;
  }
  box_message_t *tmp = calloc(BOX_INBOX_MAX, sizeof(*tmp));
  if (tmp == NULL) {
    cJSON_Delete(arr);
    return;
  }
  size_t count = 0;
  const cJSON *item = NULL;
  cJSON_ArrayForEach(item, arr) {
    if (count >= BOX_INBOX_MAX) break;
    if (!cJSON_IsObject(item)) continue;
    box_message_t *m = &tmp[count];
    const cJSON *jid = cJSON_GetObjectItemCaseSensitive(item, "id");
    const cJSON *jsender = cJSON_GetObjectItemCaseSensitive(item, "sender");
    const cJSON *jtext = cJSON_GetObjectItemCaseSensitive(item, "text");
    const cJSON *jvurl = cJSON_GetObjectItemCaseSensitive(item, "voice_url");
    const cJSON *jvdur =
        cJSON_GetObjectItemCaseSensitive(item, "voice_dur_sec");
    const cJSON *jtype = cJSON_GetObjectItemCaseSensitive(item, "type");
    const cJSON *jread = cJSON_GetObjectItemCaseSensitive(item, "read");
    const cJSON *jts = cJSON_GetObjectItemCaseSensitive(item, "ts_epoch");
    if (cJSON_IsString(jid) && jid->valuestring)
      strlcpy(m->id, jid->valuestring, sizeof(m->id));
    if (cJSON_IsString(jsender) && jsender->valuestring)
      strlcpy(m->sender, jsender->valuestring, sizeof(m->sender));
    if (cJSON_IsString(jtext) && jtext->valuestring)
      strlcpy(m->text, jtext->valuestring, sizeof(m->text));
    if (cJSON_IsString(jvurl) && jvurl->valuestring)
      strlcpy(m->voice_url, jvurl->valuestring, sizeof(m->voice_url));
    if (cJSON_IsNumber(jvdur) && jvdur->valueint > 0)
      m->voice_dur_sec = (uint16_t)jvdur->valueint;
    if (cJSON_IsNumber(jtype)) {
      m->type = (uint8_t)jtype->valueint;
    } else if (cJSON_IsString(jtype) && jtype->valuestring &&
               strcmp(jtype->valuestring, "voice") == 0) {
      m->type = BOX_MSG_VOICE;
    }
    m->read = cJSON_IsTrue(jread);
    if (cJSON_IsNumber(jts)) m->ts_epoch = (int64_t)jts->valuedouble;
    count++;
  }
  cJSON_Delete(arr);

  lock();
  memcpy(s_inbox, tmp, BOX_INBOX_MAX * sizeof(*tmp));
  s_inbox_count = count;
  unlock();
  free(tmp);
}

static void notify_data_cb(void) {
  box_sync_event_cb_t cb;
  lock();
  cb = s_data_cb;
  unlock();
  if (cb != NULL) cb();
}

typedef struct {
  char *buf;
  size_t len;
  size_t cap;
  char date_hdr[64];
} http_buf_t;

static esp_err_t http_evt_cb(esp_http_client_event_t *evt) {
  http_buf_t *ctx = (http_buf_t *)evt->user_data;
  if (ctx == NULL) return ESP_OK;
  if (evt->event_id == HTTP_EVENT_ON_HEADER) {
    if (evt->header_key && evt->header_value &&
        strcasecmp(evt->header_key, "Date") == 0) {
      strlcpy(ctx->date_hdr, evt->header_value, sizeof(ctx->date_hdr));
    }
  } else if (evt->event_id == HTTP_EVENT_ON_DATA) {
    if (ctx->buf != NULL && evt->data != NULL && evt->data_len > 0) {
      size_t avail = (ctx->cap > ctx->len + 1) ? (ctx->cap - ctx->len - 1) : 0;
      size_t copy = (size_t)evt->data_len < avail ? (size_t)evt->data_len : avail;
      if (copy > 0) {
        memcpy(ctx->buf + ctx->len, evt->data, copy);
        ctx->len += copy;
        ctx->buf[ctx->len] = '\0';
      }
    }
  }
  return ESP_OK;
}

static bool http_get_json(const char *url, bool relay, char *out_buf, size_t out_cap) {
  http_buf_t ctx = {
      .buf = out_buf,
      .len = 0,
      .cap = out_cap,
  };
  out_buf[0] = '\0';

  esp_http_client_config_t cfg = {
      .url = url,
      .method = HTTP_METHOD_GET,
      .timeout_ms = 8000,
      .buffer_size = 1024,
      .event_handler = http_evt_cb,
      .user_data = &ctx,
      .crt_bundle_attach = esp_crt_bundle_attach,
  };
  esp_http_client_handle_t client = esp_http_client_init(&cfg);
  if (client == NULL) return false;

  if (relay) {
    char auth[160];
    snprintf(auth, sizeof(auth), "Bearer %s", cloud_get_token());
    esp_http_client_set_header(client, "Authorization", auth);
  }

  esp_err_t err = esp_http_client_perform(client);
  int status = esp_http_client_get_status_code(client);
  esp_http_client_cleanup(client);

  if (ctx.date_hdr[0] != '\0') {
    maybe_sync_clock_from_date_hdr(ctx.date_hdr);
  }
  if (err != ESP_OK || status != 200 || ctx.len == 0) {
    ESP_LOGW(TAG, "GET %s failed: err=%s status=%d len=%u", relay ? "daily" : "weather",
             esp_err_to_name(err), status, (unsigned)ctx.len);
    return false;
  }
  return true;
}

static bool cloud_http_get_json(const char *path, char *out_buf, size_t out_cap) {
  char url[256];
  snprintf(url, sizeof(url), "https://%s:%d%s", CONFIG_RELAY_CLOUD_HOST,
           CONFIG_RELAY_CLOUD_PORT, path);
  return http_get_json(url, true, out_buf, out_cap);
}

static box_weather_icon_t wmo_icon(int code) {
  switch (code) {
    case 0: case 1: return BOX_WEATHER_SUNNY;
    case 2: return BOX_WEATHER_CLOUDY;
    case 3: return BOX_WEATHER_OVERCAST;
    case 45: case 48: return BOX_WEATHER_FOG;
    case 51: case 53: case 55: case 56: case 57:
    case 61: case 63: case 65: case 66: case 67:
    case 80: case 81: case 82: return BOX_WEATHER_RAIN;
    case 71: case 73: case 75: case 77: case 85: case 86: return BOX_WEATHER_SNOW;
    case 95: case 96: case 99: return BOX_WEATHER_THUNDER;
    default: return BOX_WEATHER_UNKNOWN;
  }
}

static bool parse_forecast(const cJSON *root, box_weather_t *w) {
  const cJSON *cur = cJSON_GetObjectItemCaseSensitive(root, "current");
  const cJSON *day = cJSON_GetObjectItemCaseSensitive(root, "daily");
  int16_t code;
  if (!weather_number(cur, "temperature_2m", false, &w->temp_c) ||
      !weather_number(cur, "weather_code", false, &code)) return false;
  w->icon = wmo_icon(code);
  w->details = weather_number(cur, "apparent_temperature", false, &w->feels_c) &&
               weather_number(cur, "relative_humidity_2m", false, &w->humidity) &&
               weather_number(cur, "wind_speed_10m", false, &w->wind_kmh) &&
               weather_number(day, "temperature_2m_min", true, &w->low_c) &&
               weather_number(day, "temperature_2m_max", true, &w->high_c) &&
               weather_number(day, "precipitation_probability_max", true, &w->rain_pct);
  return true;
}

static const weather_site_t *selected_site(void) {
  box_prefs_t prefs;
  box_prefs_get(&prefs);
  return weather_site(prefs.weather_city);
}

static bool fetch_weather(const weather_site_t *site) {
  char url[384];
  snprintf(url, sizeof(url), "https://api.open-meteo.com/v1/forecast?%s"
           "&current=temperature_2m,apparent_temperature,relative_humidity_2m,weather_code,wind_speed_10m"
           "&daily=temperature_2m_min,temperature_2m_max,precipitation_probability_max"
           "&forecast_days=1&timezone=Asia%%2FShanghai", site->coords);
  box_weather_t w = {0};
  char *resp = malloc(HTTP_RESP_MAX);
  if (resp && http_get_json(url, false, resp, HTTP_RESP_MAX)) {
    cJSON *root = cJSON_Parse(resp);
    if (root) w.valid = parse_forecast(root, &w);
    cJSON_Delete(root);
  }
  free(resp);
  if (site != selected_site()) return false;
  strlcpy(w.city, site->city, sizeof(w.city));
  w.updated_epoch = time(NULL);
  lock();
  if (w.valid) {
    ESP_LOGI(TAG, "weather updated: %s %dC details=%d", w.city, w.temp_c, w.details);
    s_weather = w;
    save_weather_locked();
  } else {
    if (strcmp(s_weather.city, site->city)) s_weather = w;
    s_weather.stale = true;
  }
  unlock();
  notify_data_cb();
  return w.valid;
}

static bool fetch_daily(const char *today_ymd) {
  char *resp = malloc(HTTP_RESP_MAX);
  if (resp == NULL) return false;
  bool ok = cloud_http_get_json("/api/box/daily", resp, HTTP_RESP_MAX);
  if (!ok) {
    free(resp);
    return false;
  }

  cJSON *root = cJSON_Parse(resp);
  free(resp);
  if (!cJSON_IsObject(root)) {
    if (root) cJSON_Delete(root);
    return false;
  }

  box_daily_t *d = calloc(1, sizeof(*d));
  if (d == NULL) {
    cJSON_Delete(root);
    return false;
  }
  const cJSON *jdate = cJSON_GetObjectItemCaseSensitive(root, "date_ymd");
  if (!cJSON_IsString(jdate))
    jdate = cJSON_GetObjectItemCaseSensitive(root, "date");
  const cJSON *jshort = cJSON_GetObjectItemCaseSensitive(root, "short_text");
  if (!cJSON_IsString(jshort))
    jshort = cJSON_GetObjectItemCaseSensitive(root, "short");
  const cJSON *jlong = cJSON_GetObjectItemCaseSensitive(root, "long_text");
  if (!cJSON_IsString(jlong))
    jlong = cJSON_GetObjectItemCaseSensitive(root, "long");
  const cJSON *jtag = cJSON_GetObjectItemCaseSensitive(root, "special_tag");
  const cJSON *jtitle = cJSON_GetObjectItemCaseSensitive(root, "special_title");
  const cJSON *jvurl = cJSON_GetObjectItemCaseSensitive(root, "voice_url");
  const cJSON *jlove =
      cJSON_GetObjectItemCaseSensitive(root, "love_start_date");

  if (cJSON_IsString(jdate) && jdate->valuestring)
    strlcpy(d->date_ymd, jdate->valuestring, sizeof(d->date_ymd));
  else if (today_ymd && today_ymd[0])
    strlcpy(d->date_ymd, today_ymd, sizeof(d->date_ymd));
  if (cJSON_IsString(jshort) && jshort->valuestring)
    strlcpy(d->short_text, jshort->valuestring, sizeof(d->short_text));
  if (cJSON_IsString(jlong) && jlong->valuestring)
    strlcpy(d->long_text, jlong->valuestring, sizeof(d->long_text));
  if (cJSON_IsString(jtag) && jtag->valuestring)
    strlcpy(d->special_tag, jtag->valuestring, sizeof(d->special_tag));
  if (cJSON_IsString(jtitle) && jtitle->valuestring)
    strlcpy(d->special_title, jtitle->valuestring, sizeof(d->special_title));
  if (cJSON_IsString(jvurl) && jvurl->valuestring)
    strlcpy(d->voice_url, jvurl->valuestring, sizeof(d->voice_url));
  if (cJSON_IsString(jlove) && jlove->valuestring)
    strlcpy(d->love_start_date, jlove->valuestring, sizeof(d->love_start_date));
  d->valid = (d->short_text[0] != '\0' || d->long_text[0] != '\0' ||
              d->special_title[0] != '\0');
  cJSON_Delete(root);

  if (!d->valid) {
    free(d);
    return false;
  }
  lock();
  s_daily = *d;
  save_daily_locked();
  unlock();
  notify_data_cb();
  ESP_LOGI(TAG, "daily updated: %s", d->date_ymd);
  free(d);
  return true;
}

static bool cloud_sync_configured(void) {
  return cloud_has_token() && CONFIG_RELAY_CLOUD_HOST[0] != '\0' &&
         strcmp(CONFIG_RELAY_CLOUD_HOST, "RELAY_HOST_PLACEHOLDER") != 0;
}

static void box_sync_task(void *arg) {
  (void)arg;
  for (;;) {
    bool force = s_force_refresh;
    s_force_refresh = false;

    bool online = wifi_sta_up();
    if (online) {
      static const weather_site_t *last_site;
      static bool success;
      const weather_site_t *site = selected_site();
      int64_t interval = success ? WEATHER_REFRESH_MS : 60000;
      int64_t now_ms = esp_timer_get_time() / 1000;
      if (force || site != last_site || now_ms - s_last_weather_fetch_ms >= interval) {
        success = fetch_weather(site);
        last_site = site;
        s_last_weather_fetch_ms = esp_timer_get_time() / 1000;
      }
    }
    if (online && cloud_sync_configured()) {
      char today_ymd[40] = "";
      bool synced = box_time_synced();
      if (synced) {
        time_t epoch = 0;
        time(&epoch);
        struct tm tm;
        localtime_r(&epoch, &tm);
        snprintf(today_ymd, sizeof(today_ymd), "%04d-%02d-%02d",
                 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
      }

      bool need_daily = force;
      if (!need_daily) {
        if (synced) {
          need_daily = (strcmp(today_ymd, s_daily_fetched_ymd) != 0);
        } else {
          need_daily = !s_daily_fetched_boot;
        }
      }
      if (need_daily) {
        if (fetch_daily(today_ymd)) {
          s_daily_fetched_boot = true;
          if (today_ymd[0] != '\0') {
            strlcpy(s_daily_fetched_ymd, today_ymd,
                    sizeof(s_daily_fetched_ymd));
          }
        }
      }
    }

    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(SYNC_POLL_MS));
  }
}

esp_err_t box_sync_init(void) {
  if (s_lock == NULL) {
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) return ESP_ERR_NO_MEM;
  }

  setenv("TZ", "CST-8", 1);
  tzset();

  esp_vfs_spiffs_conf_t conf = {
      .base_path = STORAGE_BASE,
      .partition_label = "storage",
      .max_files = 6,
      .format_if_mount_failed = true,
  };
  esp_err_t err = esp_vfs_spiffs_register(&conf);
  if (err == ESP_OK) {
    s_spiffs_mounted = true;
    size_t total = 0, used = 0;
    if (esp_spiffs_info("storage", &total, &used) == ESP_OK) {
      ESP_LOGI(TAG, "SPIFFS /storage mounted: %u/%u bytes used",
               (unsigned)used, (unsigned)total);
    }
    load_weather();
    load_daily();
    load_inbox();
  } else {
    s_spiffs_mounted = false;
    ESP_LOGW(TAG, "SPIFFS /storage mount failed: %s (RAM-only cache)",
             esp_err_to_name(err));
  }
  return ESP_OK;
}

esp_err_t box_sync_start(void) {
  // Start SNTP only after wifi_start() has initialized esp_netif / lwIP tcpip.
  if (!s_sntp_started) {
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "ntp.aliyun.com");
    esp_sntp_setservername(1, "cn.pool.ntp.org");
    esp_sntp_setservername(2, "pool.ntp.org");
    esp_sntp_init();
    s_sntp_started = true;
  }
  if (s_sync_task != NULL) return ESP_OK;
  BaseType_t ok = xTaskCreatePinnedToCore(box_sync_task, "box_sync", 8192, NULL,
                                          3, &s_sync_task, 0);
  if (ok != pdPASS) {
    s_sync_task = NULL;
    return ESP_ERR_NO_MEM;
  }
  return ESP_OK;
}

void box_sync_set_data_cb(box_sync_event_cb_t cb) {
  lock();
  s_data_cb = cb;
  unlock();
}

void box_sync_set_new_msg_cb(box_new_msg_cb_t cb) {
  lock();
  s_new_msg_cb = cb;
  unlock();
}

bool box_time_synced(void) {
  time_t epoch = 0;
  time(&epoch);
  struct tm tmbuf;
  localtime_r(&epoch, &tmbuf);
  return (tmbuf.tm_year + 1900) >= 2025;
}

int box_love_days(const struct tm *now) {
  char ymd[16] = "";
  lock();
  if (s_daily.love_start_date[0] != '\0') {
    strlcpy(ymd, s_daily.love_start_date, sizeof(ymd));
  }
  unlock();

  if (ymd[0] == '\0') {
    box_prefs_t p;
    box_prefs_get(&p);
    strlcpy(ymd, p.love_start_date, sizeof(ymd));
  }

  int sy = 0, sm = 0, sd = 0;
  if (!parse_ymd(ymd, &sy, &sm, &sd)) {
    return -1;
  }

  struct tm tmbuf;
  const struct tm *t = now;
  if (t == NULL) {
    time_t epoch = 0;
    time(&epoch);
    localtime_r(&epoch, &tmbuf);
    t = &tmbuf;
  }
  if (t->tm_year + 1900 < 2025) {
    return -1;
  }

  int64_t start_d = days_from_civil(sy, (unsigned)sm, (unsigned)sd);
  int64_t today_d =
      days_from_civil(t->tm_year + 1900, (unsigned)(t->tm_mon + 1),
                      (unsigned)t->tm_mday);
  int64_t diff = (today_d - start_d) + 1;
  if (diff < 1) return -1;
  return (int)diff;
}

void box_sync_get_weather(box_weather_t *out) {
  if (out == NULL) return;
  lock();
  *out = s_weather;
  unlock();
}

void box_sync_get_daily(box_daily_t *out) {
  if (out == NULL) return;
  lock();
  *out = s_daily;
  unlock();
}

void box_sync_set_weather_local(const box_weather_t *w) {
  if (w == NULL) return;
  box_weather_t copy = *w;
  copy.city[sizeof(copy.city) - 1] = '\0';
  copy.desc[sizeof(copy.desc) - 1] = '\0';
  if (copy.updated_epoch <= 0 && box_time_synced()) {
    copy.updated_epoch = (int64_t)time(NULL);
  }
  lock();
  s_weather = copy;
  save_weather_locked();
  unlock();
  notify_data_cb();
}

void box_sync_set_daily_local(const box_daily_t *d) {
  if (d == NULL) return;
  lock();
  s_daily = *d;
  s_daily.date_ymd[sizeof(s_daily.date_ymd) - 1] = '\0';
  s_daily.short_text[sizeof(s_daily.short_text) - 1] = '\0';
  s_daily.long_text[sizeof(s_daily.long_text) - 1] = '\0';
  s_daily.special_tag[sizeof(s_daily.special_tag) - 1] = '\0';
  s_daily.special_title[sizeof(s_daily.special_title) - 1] = '\0';
  s_daily.voice_url[sizeof(s_daily.voice_url) - 1] = '\0';
  s_daily.love_start_date[sizeof(s_daily.love_start_date) - 1] = '\0';
  save_daily_locked();
  unlock();
  notify_data_cb();
}

void box_sync_request_refresh(void) {
  s_force_refresh = true;
  if (s_sync_task != NULL) xTaskNotifyGive(s_sync_task);
}

size_t box_inbox_count(void) {
  lock();
  size_t n = s_inbox_count;
  unlock();
  return n;
}

size_t box_inbox_unread_count(void) {
  size_t u = 0;
  lock();
  for (size_t i = 0; i < s_inbox_count; i++) {
    if (!s_inbox[i].read) u++;
  }
  unlock();
  return u;
}

bool box_inbox_get(size_t index, box_message_t *out) {
  if (out == NULL) return false;
  bool ok = false;
  lock();
  if (index < s_inbox_count) {
    *out = s_inbox[index];
    ok = true;
  }
  unlock();
  return ok;
}

bool box_inbox_add(const box_message_t *msg, bool *out_is_dup) {
  if (out_is_dup != NULL) *out_is_dup = false;
  if (msg == NULL) return false;

  box_message_t *m = calloc(1, sizeof(*m));
  if (m == NULL) return false;
  *m = *msg;
  m->id[sizeof(m->id) - 1] = '\0';
  m->sender[sizeof(m->sender) - 1] = '\0';
  m->text[sizeof(m->text) - 1] = '\0';
  m->voice_url[sizeof(m->voice_url) - 1] = '\0';
  if (m->id[0] == '\0') {
    snprintf(m->id, sizeof(m->id), "m-%lld", (long long)esp_timer_get_time());
  }
  if (m->ts_epoch <= 0 && box_time_synced()) {
    m->ts_epoch = (int64_t)time(NULL);
  }

  box_new_msg_cb_t msg_cb = NULL;
  box_sync_event_cb_t data_cb = NULL;
  lock();
  for (size_t i = 0; i < s_inbox_count; i++) {
    if (strcmp(s_inbox[i].id, m->id) == 0) {
      unlock();
      free(m);
      if (out_is_dup != NULL) *out_is_dup = true;
      return false;
    }
  }
  size_t move_n =
      (s_inbox_count < BOX_INBOX_MAX) ? s_inbox_count : (BOX_INBOX_MAX - 1);
  if (move_n > 0) {
    memmove(&s_inbox[1], &s_inbox[0], move_n * sizeof(box_message_t));
  }
  s_inbox[0] = *m;
  if (s_inbox_count < BOX_INBOX_MAX) s_inbox_count++;
  save_inbox_locked();
  msg_cb = s_new_msg_cb;
  data_cb = s_data_cb;
  unlock();

  bool silent = box_prefs_is_night_now(NULL);
  if (!silent && !m->read) {
    audio_hal_play_msg_tone();
  }
  if (msg_cb != NULL) msg_cb(m, silent);
  if (data_cb != NULL) data_cb();
  free(m);
  return true;
}

bool box_inbox_mark_read(const char *id) {
  if (id == NULL || id[0] == '\0') return false;
  bool changed = false;
  box_sync_event_cb_t data_cb = NULL;
  lock();
  for (size_t i = 0; i < s_inbox_count; i++) {
    if (strcmp(s_inbox[i].id, id) == 0) {
      if (!s_inbox[i].read) {
        s_inbox[i].read = true;
        save_inbox_locked();
        changed = true;
        data_cb = s_data_cb;
      }
      break;
    }
  }
  unlock();

  if (changed) {
    (void)cloud_send_msg_read(id);
    if (data_cb != NULL) data_cb();
  }
  return changed;
}

void box_inbox_clear(void) {
  box_sync_event_cb_t data_cb = NULL;
  lock();
  s_inbox_count = 0;
  memset(s_inbox, 0, sizeof(s_inbox));
  save_inbox_locked();
  data_cb = s_data_cb;
  unlock();
  if (data_cb != NULL) data_cb();
}

int box_miss_you_cooldown_sec(void) {
  int rem = 0;
  lock();
  if (s_miss_you_sent_once) {
    int64_t elapsed = esp_timer_get_time() - s_last_miss_you_us;
    if (elapsed < MISS_YOU_COOLDOWN_US) {
      rem = (int)((MISS_YOU_COOLDOWN_US - elapsed + 999999LL) / 1000000LL);
    }
  }
  unlock();
  return rem;
}

typedef struct {
  miss_you_done_cb_t cb;
  void *user_data;
} miss_you_job_t;

static void miss_you_worker_task(void *arg) {
  miss_you_job_t *job = (miss_you_job_t *)arg;
  bool server_ok = false;
  bool acked = cloud_send_miss_you_wait(8000, &server_ok);
  miss_you_result_t res = (acked && server_ok) ? MISS_YOU_OK : MISS_YOU_FAILED;
  if (res == MISS_YOU_OK) {
    lock();
    s_miss_you_sent_once = true;
    s_last_miss_you_us = esp_timer_get_time();
    unlock();
  }
  s_miss_sending = false;
  if (job && job->cb) {
    job->cb(res, job->user_data);
  }
  notify_data_cb();
  free(job);
  vTaskDelete(NULL);
}

miss_you_result_t box_send_miss_you_async(miss_you_done_cb_t cb, void *user_data) {
  int64_t now_us = esp_timer_get_time();
  miss_you_mode_t mode;
  lock();
  if (s_miss_you_sent_once && (now_us - s_last_miss_you_us) < MISS_YOU_COOLDOWN_US) {
    unlock();
    return MISS_YOU_THROTTLED;
  }
  mode = s_miss_you_mode;
  unlock();

  if (mode == MISS_YOU_MODE_MOCK_OK) {
    lock();
    s_miss_you_sent_once = true;
    s_last_miss_you_us = now_us;
    unlock();
    return MISS_YOU_OK;
  }
  if (mode == MISS_YOU_MODE_MOCK_FAIL) {
    return MISS_YOU_FAILED;
  }
  if (!wifi_sta_up()) {
    return MISS_YOU_OFFLINE;
  }
  if (!cloud_connected()) {
    return MISS_YOU_NOT_CONNECTED;
  }
  if (s_miss_sending) {
    return MISS_YOU_SENDING;
  }
  miss_you_job_t *job = calloc(1, sizeof(*job));
  if (job == NULL) {
    return MISS_YOU_FAILED;
  }
  job->cb = cb;
  job->user_data = user_data;
  s_miss_sending = true;
  if (xTaskCreate(miss_you_worker_task, "miss_you", 4096, job, 4, NULL) != pdPASS) {
    s_miss_sending = false;
    free(job);
    return MISS_YOU_FAILED;
  }
  return MISS_YOU_SENDING;
}

miss_you_result_t box_send_miss_you(void) {
  int64_t now_us = esp_timer_get_time();
  miss_you_mode_t mode;
  lock();
  if (s_miss_you_sent_once && (now_us - s_last_miss_you_us) < MISS_YOU_COOLDOWN_US) {
    unlock();
    return MISS_YOU_THROTTLED;
  }
  mode = s_miss_you_mode;
  unlock();

  miss_you_result_t res;
  if (mode == MISS_YOU_MODE_MOCK_OK) {
    res = MISS_YOU_OK;
  } else if (mode == MISS_YOU_MODE_MOCK_FAIL) {
    res = MISS_YOU_FAILED;
  } else {
    if (cloud_connected()) {
      bool server_ok = false;
      bool acked = cloud_send_miss_you_wait(8000, &server_ok);
      res = (acked && server_ok) ? MISS_YOU_OK : MISS_YOU_FAILED;
    } else if (!wifi_sta_up()) {
      return MISS_YOU_OFFLINE;
    } else {
      return MISS_YOU_NOT_CONNECTED;
    }
  }

  if (res == MISS_YOU_OK) {
    lock();
    s_miss_you_sent_once = true;
    s_last_miss_you_us = now_us;
    unlock();
  }
  return res;
}

void box_set_miss_you_mode(miss_you_mode_t mode) {
  lock();
  s_miss_you_mode = mode;
  unlock();
}

miss_you_mode_t box_get_miss_you_mode(void) {
  lock();
  miss_you_mode_t m = s_miss_you_mode;
  unlock();
  return m;
}

void box_sync_clear_cache(void) {
  if (s_spiffs_mounted) {
    unlink(WEATHER_PATH);
    unlink(DAILY_PATH);
    unlink(INBOX_PATH);
    unlink(WEATHER_PATH ".tmp");
    unlink(DAILY_PATH ".tmp");
    unlink(INBOX_PATH ".tmp");
  }
  box_sync_event_cb_t data_cb = NULL;
  lock();
  memset(&s_weather, 0, sizeof(s_weather));
  memset(&s_daily, 0, sizeof(s_daily));
  memset(s_inbox, 0, sizeof(s_inbox));
  s_inbox_count = 0;
  s_daily_fetched_ymd[0] = '\0';
  s_daily_fetched_boot = false;
  s_last_weather_fetch_ms = -WEATHER_REFRESH_MS;
  data_cb = s_data_cb;
  unlock();
  if (data_cb != NULL) data_cb();
}
