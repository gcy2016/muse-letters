#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>
#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "audio_hal.h"
#include "box_prefs.h"
#include "box_sync.h"
#include "http_extra.h"
#include "music_player.h"
#include "ota_update.h"
#include "voice_app.h"
#include "voice_config.h"
#include "wifi_ap.h"
#include "esp_http_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "http_extra";

static void escape_json_str(const char *src, char *dst, size_t dst_size) {
  if (dst_size == 0) return;
  size_t o = 0;
  for (const char *p = src ? src : ""; *p && o + 2 < dst_size; p++) {
    unsigned char c = (unsigned char)*p;
    if (c == '"' || c == '\\') {
      dst[o++] = '\\';
      dst[o++] = (char)c;
    } else if (c >= 0x20) {
      dst[o++] = (char)c;
    }
  }
  dst[o] = '\0';
}

static esp_err_t status_get(httpd_req_t *req) {
  wifi_ap_record_t ap;
  char ssid_raw[33] = "";
  char ssid[68] = "";
  int rssi = 0;
  if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
    memcpy(ssid_raw, ap.ssid, 32);
    ssid_raw[32] = '\0';
    rssi = ap.rssi;
  }
  escape_json_str(ssid_raw, ssid, sizeof(ssid));

  esp_netif_ip_info_t ip;
  char ips[16] = "0.0.0.0";
  esp_netif_t *n = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  if (n && esp_netif_get_ip_info(n, &ip) == ESP_OK) {
    snprintf(ips, sizeof(ips), IPSTR, IP2STR(&ip.ip));
  }

  int gw = 0;
  const char *base_url = voice_config_get_url();
  if (wifi_sta_up() && base_url != NULL && base_url[0] != '\0') {
    char gwurl[208];
    snprintf(gwurl, sizeof(gwurl), "%s/health", base_url);
    esp_http_client_config_t c = {.url = gwurl, .timeout_ms = 2000};
    esp_http_client_handle_t h = esp_http_client_init(&c);
    if (h) {
      if (esp_http_client_perform(h) == ESP_OK &&
          esp_http_client_get_status_code(h) == 200) {
        gw = 1;
      }
      esp_http_client_cleanup(h);
    }
  }

  char body[384];
  int len = snprintf(
      body, sizeof(body),
      "{\"fw\":\"%s\",\"ip\":\"%s\",\"ssid\":\"%s\",\"rssi\":%d,"
      "\"gateway_ok\":%s,\"uptime_s\":%lld,\"heap\":%lu}",
      ota_running_version(), ips, ssid, rssi, gw ? "true" : "false",
      (long long)(esp_timer_get_time() / 1000000),
      (unsigned long)esp_get_free_heap_size());
  if (len < 0) len = 0;
  if ((size_t)len >= sizeof(body)) len = (int)sizeof(body) - 1;
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, body, len);
}

static esp_err_t reboot_post(httpd_req_t *req) {
  httpd_resp_set_type(req, "application/json");
  httpd_resp_sendstr(req, "{\"ok\":true,\"rebooting\":true}");
  vTaskDelay(pdMS_TO_TICKS(500));
  esp_restart();
  return ESP_OK;
}

static esp_err_t wifi_post(httpd_req_t *req) {
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_sendstr(
      req,
      "{\"ok\":false,\"use\":\"POST https:///api/wifi on the box HTTPS port "
      "with X-Canlink-Provision: 1\"}");
}

static bool read_req_body(httpd_req_t *req, char *buf, size_t cap) {
  if (req->content_len <= 0 || (size_t)req->content_len >= cap) return false;
  int total = 0;
  while (total < req->content_len) {
    int r = httpd_req_recv(req, buf + total, (size_t)(req->content_len - total));
    if (r <= 0) {
      if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
      return false;
    }
    total += r;
  }
  buf[total] = '\0';
  return true;
}

static box_weather_icon_t parse_icon_json(const cJSON *item) {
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

static esp_err_t mock_message_post(httpd_req_t *req) {
  char *buf = malloc(1536);
  if (buf == NULL) {
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
  }
  if (!read_req_body(req, buf, 1536)) {
    free(buf);
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body");
  }
  cJSON *root = cJSON_Parse(buf);
  free(buf);
  if (!cJSON_IsObject(root)) {
    if (root) cJSON_Delete(root);
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json");
  }

  box_message_t *m = calloc(1, sizeof(*m));
  if (m == NULL) {
    cJSON_Delete(root);
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
  }
  const cJSON *jid = cJSON_GetObjectItemCaseSensitive(root, "id");
  const cJSON *jsender = cJSON_GetObjectItemCaseSensitive(root, "sender");
  const cJSON *jtext = cJSON_GetObjectItemCaseSensitive(root, "text");
  const cJSON *jtype = cJSON_GetObjectItemCaseSensitive(root, "type");
  const cJSON *jvurl = cJSON_GetObjectItemCaseSensitive(root, "voice_url");
  const cJSON *jvdur = cJSON_GetObjectItemCaseSensitive(root, "voice_dur_sec");
  const cJSON *jts = cJSON_GetObjectItemCaseSensitive(root, "ts_epoch");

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
             strcasecmp(jtype->valuestring, "voice") == 0) {
    m->type = BOX_MSG_VOICE;
  } else {
    m->type = BOX_MSG_TEXT;
  }
  if (cJSON_IsNumber(jts)) m->ts_epoch = (int64_t)jts->valuedouble;
  cJSON_Delete(root);

  bool is_dup = false;
  bool added = box_inbox_add(m, &is_dup);
  free(m);
  char resp[96];
  snprintf(resp, sizeof(resp),
           "{\"ok\":true,\"added\":%s,\"dup\":%s,\"unread\":%u}",
           added ? "true" : "false", is_dup ? "true" : "false",
           (unsigned)box_inbox_unread_count());
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_sendstr(req, resp);
}

static esp_err_t mock_daily_post(httpd_req_t *req) {
  char *buf = malloc(2048);
  if (buf == NULL) {
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
  }
  if (!read_req_body(req, buf, 2048)) {
    free(buf);
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body");
  }
  cJSON *root = cJSON_Parse(buf);
  free(buf);
  if (!cJSON_IsObject(root)) {
    if (root) cJSON_Delete(root);
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json");
  }

  box_daily_t *d = calloc(1, sizeof(*d));
  if (d == NULL) {
    cJSON_Delete(root);
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
  }
  const cJSON *jdate = cJSON_GetObjectItemCaseSensitive(root, "date_ymd");
  const cJSON *jshort = cJSON_GetObjectItemCaseSensitive(root, "short_text");
  const cJSON *jlong = cJSON_GetObjectItemCaseSensitive(root, "long_text");
  const cJSON *jtag = cJSON_GetObjectItemCaseSensitive(root, "special_tag");
  const cJSON *jtitle = cJSON_GetObjectItemCaseSensitive(root, "special_title");
  const cJSON *jvurl = cJSON_GetObjectItemCaseSensitive(root, "voice_url");
  const cJSON *jlove =
      cJSON_GetObjectItemCaseSensitive(root, "love_start_date");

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
  if (cJSON_IsString(jlove) && jlove->valuestring) {
    strlcpy(d->love_start_date, jlove->valuestring, sizeof(d->love_start_date));
    box_prefs_set_love_start_date(jlove->valuestring);
  }
  d->valid = true;
  cJSON_Delete(root);

  box_sync_set_daily_local(d);
  free(d);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t mock_weather_post(httpd_req_t *req) {
  char buf[512];
  if (!read_req_body(req, buf, sizeof(buf))) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body");
  }
  cJSON *root = cJSON_Parse(buf);
  if (!cJSON_IsObject(root)) {
    if (root) cJSON_Delete(root);
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json");
  }

  box_weather_t w = {0};
  const cJSON *jcity = cJSON_GetObjectItemCaseSensitive(root, "city");
  const cJSON *jtemp = cJSON_GetObjectItemCaseSensitive(root, "temp_c");
  const cJSON *jdesc = cJSON_GetObjectItemCaseSensitive(root, "desc");
  const cJSON *jicon = cJSON_GetObjectItemCaseSensitive(root, "icon");
  const cJSON *jstale = cJSON_GetObjectItemCaseSensitive(root, "stale");

  if (cJSON_IsString(jcity) && jcity->valuestring)
    strlcpy(w.city, jcity->valuestring, sizeof(w.city));
  if (cJSON_IsNumber(jtemp)) w.temp_c = (int16_t)jtemp->valueint;
  if (cJSON_IsString(jdesc) && jdesc->valuestring)
    strlcpy(w.desc, jdesc->valuestring, sizeof(w.desc));
  w.icon = parse_icon_json(jicon);
  w.stale = cJSON_IsTrue(jstale);
  w.valid = true;
  cJSON_Delete(root);

  box_sync_set_weather_local(&w);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t mock_miss_you_mode_post(httpd_req_t *req) {
  char buf[256];
  if (!read_req_body(req, buf, sizeof(buf))) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body");
  }
  cJSON *root = cJSON_Parse(buf);
  if (!cJSON_IsObject(root)) {
    if (root) cJSON_Delete(root);
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json");
  }

  const cJSON *jmode = cJSON_GetObjectItemCaseSensitive(root, "mode");
  if (!cJSON_IsString(jmode) || jmode->valuestring == NULL) {
    cJSON_Delete(root);
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing mode");
  }
  const char *ms = jmode->valuestring;
  miss_you_mode_t mode;
  if (strcmp(ms, "not_connected") == 0) {
    mode = MISS_YOU_MODE_NOT_CONNECTED;
  } else if (strcmp(ms, "mock_ok") == 0) {
    mode = MISS_YOU_MODE_MOCK_OK;
  } else if (strcmp(ms, "mock_fail") == 0) {
    mode = MISS_YOU_MODE_MOCK_FAIL;
  } else {
    cJSON_Delete(root);
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid mode");
  }
  cJSON_Delete(root);

  box_set_miss_you_mode(mode);
  const char *name = (mode == MISS_YOU_MODE_MOCK_OK)
                         ? "mock_ok"
                         : (mode == MISS_YOU_MODE_MOCK_FAIL ? "mock_fail"
                                                            : "not_connected");
  char resp[64];
  snprintf(resp, sizeof(resp), "{\"ok\":true,\"mode\":\"%s\"}", name);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_sendstr(req, resp);
}

static esp_err_t ui_state_get(httpd_req_t *req) {
  box_prefs_t p;
  box_prefs_get(&p);
  bool night = box_prefs_is_night_now(NULL);
  int brightness = night ? (int)p.night_brightness_pct : (int)p.brightness_pct;
  int volume = audio_hal_get_volume();
  bool mic_muted = audio_hal_is_mic_muted();
  size_t unread = box_inbox_unread_count();
  int love_days = box_love_days(NULL);
  bool time_synced = box_time_synced();

  char body[320];
  int len = snprintf(
      body, sizeof(body),
      "{\"fw\":\"%s\",\"night\":%s,\"brightness\":%d,\"volume\":%d,"
      "\"mic_muted\":%s,\"unread\":%u,\"love_days\":%d,"
      "\"time_synced\":%s,\"heap\":%lu,\"uptime_s\":%lld}",
      ota_running_version(), night ? "true" : "false", brightness, volume,
      mic_muted ? "true" : "false", (unsigned)unread, love_days,
      time_synced ? "true" : "false", (unsigned long)esp_get_free_heap_size(),
      (long long)(esp_timer_get_time() / 1000000));
  if (len < 0) len = 0;
  if ((size_t)len >= sizeof(body)) len = (int)sizeof(body) - 1;
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, body, len);
}

static void url_decode_inplace(char *s) {
  char *dst = s;
  for (const char *src = s; *src; src++) {
    if (*src == '%' && src[1] && src[2]) {
      char hx[3] = {src[1], src[2], '\0'};
      char *end = NULL;
      long v = strtol(hx, &end, 16);
      if (end == hx + 2) {
        *dst++ = (char)v;
        src += 2;
        continue;
      }
    } else if (*src == '+') {
      *dst++ = ' ';
      continue;
    }
    *dst++ = *src;
  }
  *dst = '\0';
}

static esp_err_t play_get(httpd_req_t *req) {
  char prov[8] = "";
  if (httpd_req_get_hdr_value_str(req, "X-Canlink-Provision", prov, sizeof(prov)) != ESP_OK ||
      strcmp(prov, "1") != 0) {
    return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "forbidden");
  }
  char query[1024];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing url");
  }
  char url[MUSIC_URL_CAP] = "";
  if (httpd_query_key_value(query, "url", url, sizeof(url)) != ESP_OK || url[0] == '\0') {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing url");
  }
  url_decode_inplace(url);
  if (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad url");
  }
  char title[MUSIC_TITLE_CAP] = "";
  char artist[MUSIC_ARTIST_CAP] = "";
  char dur_s[16] = "";
  uint32_t dur = 0;
  if (httpd_query_key_value(query, "title", title, sizeof(title)) == ESP_OK) {
    url_decode_inplace(title);
  }
  if (httpd_query_key_value(query, "artist", artist, sizeof(artist)) == ESP_OK) {
    url_decode_inplace(artist);
  }
  if (httpd_query_key_value(query, "dur", dur_s, sizeof(dur_s)) == ESP_OK) {
    long v = strtol(dur_s, NULL, 10);
    if (v > 0) dur = (uint32_t)v;
  }
  voice_status_t v;
  voice_app_get_status(&v);
  if (v.state == VOICE_STATE_LISTENING || v.state == VOICE_STATE_THINKING ||
      v.state == VOICE_STATE_SPEAKING) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "voice busy");
  }
  if (music_play_track(url, title[0] ? title : NULL,
                       artist[0] ? artist : NULL, dur) != ESP_OK) {
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "play failed");
  }
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_sendstr(req, "{\"ok\":true}\n");
}

static esp_err_t stop_get(httpd_req_t *req) {
  char prov[8] = "";
  if (httpd_req_get_hdr_value_str(req, "X-Canlink-Provision", prov, sizeof(prov)) != ESP_OK ||
      strcmp(prov, "1") != 0) {
    return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "forbidden");
  }
  music_stop();
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_sendstr(req, "{\"ok\":true}\n");
}

static void start_task(void *arg) {
  (void)arg;
  vTaskDelay(pdMS_TO_TICKS(15000));
  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.server_port = 80;
  // Must differ from ws_server's default ctrl_port (32768) or httpd_start fails!
  cfg.ctrl_port = 32769;
  cfg.max_open_sockets = 4;
  cfg.max_uri_handlers = 14;
  cfg.stack_size = 8192;
  cfg.lru_purge_enable = true;
  httpd_handle_t srv = NULL;
  if (httpd_start(&srv, &cfg) != ESP_OK) {
    ESP_LOGE(TAG, "httpd 80 start failed");
    vTaskDelete(NULL);
    return;
  }
  httpd_uri_t u1 = {.uri = "/api/status", .method = HTTP_GET, .handler = status_get};
  httpd_uri_t u2 = {.uri = "/api/reboot", .method = HTTP_POST, .handler = reboot_post};
  httpd_uri_t u3 = {.uri = "/api/wifi", .method = HTTP_POST, .handler = wifi_post};
  httpd_uri_t u4 = {.uri = "/api/mock/message", .method = HTTP_POST, .handler = mock_message_post};
  httpd_uri_t u5 = {.uri = "/api/mock/daily", .method = HTTP_POST, .handler = mock_daily_post};
  httpd_uri_t u6 = {.uri = "/api/mock/weather", .method = HTTP_POST, .handler = mock_weather_post};
  httpd_uri_t u7 = {.uri = "/api/mock/miss_you_mode", .method = HTTP_POST, .handler = mock_miss_you_mode_post};
  httpd_uri_t u8 = {.uri = "/api/ui/state", .method = HTTP_GET, .handler = ui_state_get};
  httpd_uri_t u9 = {.uri = "/play", .method = HTTP_GET, .handler = play_get};
  httpd_uri_t u10 = {.uri = "/stop", .method = HTTP_GET, .handler = stop_get};
  httpd_register_uri_handler(srv, &u1);
  httpd_register_uri_handler(srv, &u2);
  httpd_register_uri_handler(srv, &u3);
  httpd_register_uri_handler(srv, &u4);
  httpd_register_uri_handler(srv, &u5);
  httpd_register_uri_handler(srv, &u6);
  httpd_register_uri_handler(srv, &u7);
  httpd_register_uri_handler(srv, &u8);
  httpd_register_uri_handler(srv, &u9);
  httpd_register_uri_handler(srv, &u10);
  ESP_LOGI(TAG, "plain HTTP listening on 80 (ctrl_port=%u)", (unsigned)cfg.ctrl_port);
  vTaskDelete(NULL);
}

void http_extra_start(void) {
  xTaskCreate(start_task, "http_extra", 6144, NULL, 5, NULL);
}
