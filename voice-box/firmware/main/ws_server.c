// HTTPS front end for the base firmware.
//
// Everything is served over TLS on port 443 with the self-signed
// certificate embedded at build time (main/certs/); a browser must trust
// it once per device -- open https://192.168.4.1/ and proceed past the
// certificate warning.
//
// Routes: GET / (setup page), GET /api/status, POST /api/wifi
// (provisioning), POST /api/update (ask the cloud for the latest
// firmware). The base firmware serves no data channel; feature firmware
// built on this tree adds its own routes.

#include "ws_server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_http_server.h"
#include "esp_https_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "cloud_client.h"
#include "ota_update.h"
#include "voice_app.h"
#include "voice_config.h"
#include "wg_tunnel.h"
#include "wifi_ap.h"
#include "wol.h"
#include "music_player.h"

static const char *TAG = "ws";

// Embedded self-signed server certificate + private key (EMBED_TXTFILES in
// main/CMakeLists.txt). CN=192.168.4.1, SAN IP:192.168.4.1 + DNS:canlink-relay,
// generated at build-prep time with openssl (see main/certs/README note in
// ws_server.c header comment); it is a throwaway local credential for the
// box's own AP, not a real identity.
extern const char k_servercert_pem_start[] asm("_binary_servercert_pem_start");
extern const char k_servercert_pem_end[] asm("_binary_servercert_pem_end");
extern const char k_privkey_pem_start[] asm("_binary_privkey_pem_start");
extern const char k_privkey_pem_end[] asm("_binary_privkey_pem_end");

static httpd_handle_t s_server;

// Cross-site guard for the state-changing endpoints.  The box AP is a
// shared medium: while a phone is associated, any web page it visits could
// otherwise POST to 192.168.4.1 (CSRF) -- CORS "*" used to invite exactly
// that.  Browsers always send Origin on POST and WebSocket handshakes, so
// require it to name this very host when present; non-browser clients send
// no Origin and are left to the AP's WPA2 boundary.
static bool origin_matches_host(httpd_req_t *req) {
  char origin[96];
  if (httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) !=
      ESP_OK) {
    return true;  // no Origin header: not a browser request
  }
  char host[64];
  if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) {
    return false;
  }
  const char *p = strstr(origin, "://");
  if (p == NULL) {
    return false;
  }
  return strcmp(p + 3, host) == 0;
}

static void set_cors(httpd_req_t *req) {
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
}

static void json_escape(const char *in, char *out, size_t out_len) {
  size_t o = 0;
  if (out_len == 0) return;
  for (const char *p = in ? in : ""; *p && o + 1 < out_len; p++) {
    unsigned char c = (unsigned char)*p;
    if (c == '"' || c == '\\') {
      if (o + 2 >= out_len) break;
      out[o++] = '\\';
      out[o++] = (char)c;
    } else if (c < 0x20) {
      if (o + 6 >= out_len) break;
      int n = snprintf(out + o, out_len - o, "\\u%04x", c);
      if (n < 0) break;
      o += (size_t)n;
    } else {
      out[o++] = (char)c;
    }
  }
  out[o] = '\0';
}

static esp_err_t status_get(httpd_req_t *req) {
  char ap_ip[16] = "0.0.0.0";
  wifi_get_ap_ip(ap_ip, sizeof(ap_ip));

  wifi_status_t w;
  wifi_get_status(&w);
  voice_status_t v;
  voice_app_get_status(&v);
  wg_tunnel_diag_t wgd;
  wg_tunnel_get_diag(&wgd);
  wol_status_t wl;
  wol_get_status(&wl);
  char ssid[96], sta_ssid[96], last_error[128], voice_url[256];
  char wol_trig[32], wol_err[96];
  json_escape(w.sta_ssid, sta_ssid, sizeof(sta_ssid));
  json_escape(w.last_error, last_error, sizeof(last_error));
  json_escape(CONFIG_RELAY_AP_SSID, ssid, sizeof(ssid));
  json_escape(voice_config_get_url(), voice_url, sizeof(voice_url));
  json_escape(wl.last_trigger, wol_trig, sizeof(wol_trig));
  json_escape(wl.last_error, wol_err, sizeof(wol_err));
  char music_url[700];
  json_escape(music_current_url(), music_url, sizeof(music_url));

  char body[2560];
  int n = snprintf(
      body, sizeof(body),
      "{\"fw_version\":\"%s\",\"mode\":\"%s\","
      "\"ap\":{\"up\":%s,\"ssid\":\"%s\",\"ip\":\"%s\"},"
      "\"sta\":{\"up\":%s,\"connecting\":%s,\"ssid\":\"%s\",\"ip\":\"%s\","
      "\"rssi\":%d,\"saved\":%u,\"last_error\":\"%s\"},"
      "\"cloud\":{\"configured\":%s,\"connected\":%s},"
      "\"voice\":{\"state\":\"%s\",\"sr_ready\":%s,\"token_set\":%s,"
      "\"url\":\"%s\",\"route\":\"%s\",\"route_mode\":\"%s\","
      "\"wg_up\":%s,\"stun\":\"%s\",\"wg_peer\":\"%s\","
      "\"wakes\":%lu,\"turns\":%lu,\"history\":%lu},"
      "\"wol\":{\"mac\":\"%s\",\"sent\":%lu,\"fail\":%lu,\"last_ok\":%s,"
      "\"last_trigger\":\"%s\",\"last_error\":\"%s\"},"
      "\"music\":{\"playing\":%s,\"downloaded\":%lu,\"vol\":%d,\"url\":\"%s\"},"
      "\"heap\":%lu,\"uptime_s\":%lu}\n",
      ota_running_version(),
      (w.sta_up && w.ap_up) ? "AP+STA" : "AP", w.ap_up ? "true" : "false",
      ssid, ap_ip, w.sta_up ? "true" : "false",
      w.sta_connecting ? "true" : "false", sta_ssid, w.sta_ip, w.sta_rssi,
      (unsigned)w.saved_count, last_error, cloud_configured() ? "true" : "false",
      cloud_connected() ? "true" : "false",
      voice_state_name(v.state), v.sr_ready ? "true" : "false",
      v.token_set ? "true" : "false", voice_url,
      wg_tunnel_get_route_name(), wg_tunnel_get_mode_name(),
      wgd.wg_up ? "true" : "false", wgd.stun_ep, wgd.peer_ep,
      (unsigned long)v.wake_count, (unsigned long)v.turn_count,
      (unsigned long)v.history_count,
      wl.mac, (unsigned long)wl.sent_count, (unsigned long)wl.fail_count,
      wl.last_ok ? "true" : "false", wol_trig, wol_err,
      music_is_playing() ? "true" : "false",
      (unsigned long)music_downloaded_bytes(), music_volume(),
      music_url,
      (unsigned long)esp_get_free_heap_size(),
      (unsigned long)(esp_timer_get_time() / 1000000));
  if (n < 0 || (size_t)n >= sizeof(body)) {
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                               "status too large");
  }

  set_cors(req);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, body, strlen(body));
}

static esp_err_t options_handler(httpd_req_t *req) {
  set_cors(req);
  httpd_resp_set_status(req, "204 No Content");
  return httpd_resp_send(req, NULL, 0);
}

// Minimal "key":"value" extractor for the provisioning endpoint.  Standard
// JSON string escapes (\" \\ \/ \b \f \n \r \t \u00XX) are decoded, so
// Wi-Fi passwords containing quotes or backslashes survive intact; this is a
// bring-up hook, not a general JSON parser.  The password/token are copied to
// RAM and never logged.
static bool json_string(const char *body, const char *key, char *out,
                        size_t out_len) {
  char pattern[32];
  snprintf(pattern, sizeof(pattern), "\"%s\"", key);
  const char *p = strstr(body, pattern);
  if (p == NULL) {
    return false;
  }
  p += strlen(pattern);
  while (*p == ' ' || *p == '\t') {
    p++;
  }
  if (*p != ':') {
    return false;
  }
  p++;
  while (*p == ' ' || *p == '\t') {
    p++;
  }
  if (*p != '"') {
    return false;
  }
  p++;
  size_t i = 0;
  while (*p && *p != '"') {
    unsigned char c = (unsigned char)*p;
    if (c < 0x20) {
      return false;
    }
    if (c == '\\') {
      p++;
      char e = *p;
      if (e == '"' || e == '\\' || e == '/') {
        c = (unsigned char)e;
      } else if (e == 'b') {
        c = '\b';
      } else if (e == 'f') {
        c = '\f';
      } else if (e == 'n') {
        c = '\n';
      } else if (e == 'r') {
        c = '\r';
      } else if (e == 't') {
        c = '\t';
      } else if (e == 'u') {
        // Only \u00XX is decoded; anything above ASCII is rejected rather
        // than silently mangled.
        int v = 0;
        for (int k = 1; k <= 4; k++) {
          char h = p[k];
          v <<= 4;
          if (h >= '0' && h <= '9') {
            v |= h - '0';
          } else if (h >= 'a' && h <= 'f') {
            v |= h - 'a' + 10;
          } else if (h >= 'A' && h <= 'F') {
            v |= h - 'A' + 10;
          } else {
            return false;
          }
        }
        if (v == 0 || v > 0x7f) {
          return false;
        }
        c = (unsigned char)v;
        p += 4;
      } else {
        return false;
      }
    }
    if (i + 1 >= out_len) {
      return false;
    }
    out[i++] = (char)c;
    p++;
  }
  out[i] = '\0';
  return *p == '"';
}

#ifdef CONFIG_RELAY_ENABLE_STA_PROVISIONING
static esp_err_t wifi_post(httpd_req_t *req) {
  // CSRF guard: same-origin browsers only, and a custom header that a
  // cross-site form/fetch cannot set without a CORS preflight (which this
  // endpoint no longer grants).  The debug page sends both.
  char prov[8];
  if (!origin_matches_host(req) ||
      httpd_req_get_hdr_value_str(req, "X-Canlink-Provision", prov,
                                  sizeof(prov)) != ESP_OK ||
      strcmp(prov, "1") != 0) {
    httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "forbidden");
    return ESP_OK;
  }
  char body[1024];
  int len = req->content_len;
  if (len <= 0 || len >= (int)sizeof(body)) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body too large");
    return ESP_OK;
  }
  int got = httpd_req_recv(req, body, len);
  if (got != len) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "short body");
    return ESP_OK;
  }
  body[len] = '\0';

  char ssid[33] = {0};
  char pass[65] = {0};
  char token[129] = {0};
  char vtoken[129] = {0};
  char vurl[192] = {0};
  char wol_mac[24] = {0};
  bool have_ssid = json_string(body, "ssid", ssid, sizeof(ssid)) &&
                   ssid[0] != '\0';
  if (!json_string(body, "pass", pass, sizeof(pass))) {
    pass[0] = '\0';
  }
  bool have_token = json_string(body, "token", token, sizeof(token)) &&
                    token[0] != '\0';
  bool have_vtoken = json_string(body, "voice_token", vtoken, sizeof(vtoken)) &&
                     vtoken[0] != '\0';
  bool have_vurl = json_string(body, "voice_url", vurl, sizeof(vurl)) &&
                   vurl[0] != '\0';
  bool have_wol_mac = json_string(body, "wol_mac", wol_mac, sizeof(wol_mac)) &&
                      wol_mac[0] != '\0';
  if (!have_ssid && !have_token && !have_vtoken && !have_vurl &&
      !have_wol_mac) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "nothing to save");
    return ESP_OK;
  }
  if (have_token && strlen(token) < 16) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "token too short");
    return ESP_OK;
  }
  if (have_wol_mac && !wol_parse_mac(wol_mac, NULL, NULL, 0)) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid wol_mac");
    return ESP_OK;
  }

  esp_err_t err = ESP_OK;
  if (have_ssid) {
    err = wifi_add_network(ssid, pass);
  }
  if (err == ESP_OK && have_token) {
    err = cloud_set_token(token);
  }
  if (err == ESP_OK && have_vtoken) {
    err = voice_config_set_token(vtoken);
  }
  if (err == ESP_OK && have_vurl) {
    err = voice_config_set_url(vurl);
  }
  if (err == ESP_OK && have_wol_mac) {
    err = wol_set_mac(wol_mac);
  }
  httpd_resp_set_type(req, "application/json");
  if (err != ESP_OK) {
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                               esp_err_to_name(err));
  }
  char resp[288], ssid_json[96];
  json_escape(ssid, ssid_json, sizeof(ssid_json));
  snprintf(resp, sizeof(resp),
           "{\"ok\":true,\"ssid\":\"%s\",\"token_saved\":%s,"
           "\"voice_token_saved\":%s,\"voice_url_saved\":%s,"
           "\"wol_mac_saved\":%s}\n",
           ssid_json, have_token ? "true" : "false",
           have_vtoken ? "true" : "false", have_vurl ? "true" : "false",
           have_wol_mac ? "true" : "false");
  return httpd_resp_sendstr(req, resp);
}
#endif  // CONFIG_RELAY_ENABLE_STA_PROVISIONING

static esp_err_t update_post(httpd_req_t *req) {
  // Same CSRF guard as the provisioning endpoint: a cross-site page
  // must not be able to trigger an update check on a box whose AP the
  // victim's browser happens to be associated with.
  char prov[8];
  if (!origin_matches_host(req) ||
      httpd_req_get_hdr_value_str(req, "X-Canlink-Provision", prov,
                                  sizeof(prov)) != ESP_OK ||
      strcmp(prov, "1") != 0) {
    httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "forbidden");
    return ESP_OK;
  }
  httpd_resp_set_type(req, "application/json");
  if (!cloud_request_update()) {
    return httpd_resp_sendstr(
        req, "{\"ok\":false,\"message\":\"cloud offline\"}\n");
  }
  return httpd_resp_sendstr(req, "{\"ok\":true}\n");
}

// Setup page: shows /api/status, the Wi-Fi provisioning form and the
// firmware update button. Deliberately dependency-free.
static const char k_index_html[] =
    "<!doctype html><html><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>ESP32 base</title><style>"
    "body{font:14px/1.4 system-ui,sans-serif;margin:16px;max-width:780px}"
    "h1{font-size:18px}h2{font-size:15px;margin-top:22px}"
    "pre{background:#111;color:#0f0;padding:10px;height:38vh;overflow:auto;"
    "white-space:pre-wrap;word-break:break-all}"
    "button{margin:2px;padding:6px 10px}input{width:62%;padding:6px;margin:2px 0}"
    "label{display:block;margin-top:8px}.k{color:#555}.bad{color:#b00}"
    ".ok{color:#070}#prov{background:#f4f4f4;padding:10px;border-radius:6px}"
    "</style></head><body>"
    "<h1>ESP32 Voice Terminal</h1><div id=\"st\">loading...</div>"
    "<h2>Wi-Fi 与语音网关配置</h2><div id=\"prov\">"
    "<label>Wi-Fi 名称 SSID<input id=\"ssid\" maxlength=\"32\" autocomplete=\"off\"></label>"
    "<label>Wi-Fi 密码（开放网络留空）<input id=\"pass\" type=\"password\" maxlength=\"64\" autocomplete=\"new-password\"></label>"
    "<label>盒子令牌（地基云中继，首次配置填写）<input id=\"token\" type=\"password\" maxlength=\"128\" autocomplete=\"off\"></label>"
    "<label>语音网关令牌 X-Voice-Token<input id=\"vtoken\" type=\"password\" maxlength=\"128\" autocomplete=\"off\"></label>"
    "<label>语音网关地址（留空用默认）<input id=\"vurl\" maxlength=\"190\" autocomplete=\"off\"></label>"
    "<label>台式机唤醒 MAC（WoL，留空保持当前）<input id=\"wolmac\" maxlength=\"20\" placeholder=\"CC-28-AA-79-1F-AC\" autocomplete=\"off\"></label>"
    "<button id=\"save\">保存并连接</button><div id=\"pmsg\"></div></div>"
    "<h2>固件升级</h2><div>"
    "<button id=\"upd\">检查更新并升级</button><div id=\"umsg\"></div></div>"
    "<script>"
    "async function refresh(){try{let r=await fetch('/api/status');"
    "let j=await r.json();document.getElementById('st').innerHTML='<pre>'+JSON.stringify(j,null,2)+'</pre>';}"
    "catch(e){document.getElementById('st').textContent='status err: '+e;}}"
    "refresh();setInterval(refresh,4000);"
    "document.getElementById('save').onclick=async()=>{let p={};"
    "let s=ssid.value.trim(),pw=pass.value,tk=token.value.trim(),vt=vtoken.value.trim(),vu=vurl.value.trim(),wm=wolmac.value.trim();"
    "if(s){p.ssid=s;p.pass=pw;}if(tk)p.token=tk;if(vt)p.voice_token=vt;if(vu)p.voice_url=vu;if(wm)p.wol_mac=wm;"
    "let r=await fetch('/api/wifi',{method:'POST',headers:{'Content-Type':'application/json','X-Canlink-Provision':'1'},body:JSON.stringify(p)});"
    "pmsg.textContent=await r.text();refresh();};"
    "document.getElementById('upd').onclick=async()=>{let r=await fetch('/api/update',{method:'POST',headers:{'X-Canlink-Provision':'1'}});"
    "umsg.textContent=await r.text();};"
    "</script></body></html>";

static esp_err_t index_get(httpd_req_t *req) {
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  return httpd_resp_send(req, k_index_html, HTTPD_RESP_USE_STRLEN);
}


static bool provision_ok(httpd_req_t *req) {
  char prov[8];
  return origin_matches_host(req) &&
         httpd_req_get_hdr_value_str(req, "X-Canlink-Provision", prov,
                                     sizeof(prov)) == ESP_OK &&
         strcmp(prov, "1") == 0;
}

static int unhex(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static void url_decode_inplace(char *s) {
  char *wr = s;
  for (char *rd = s; *rd; rd++) {
    int hi = (*rd == '%') ? unhex(rd[1]) : -1;
    int lo = (hi >= 0) ? unhex(rd[2]) : -1;
    if (lo >= 0) {
      *wr++ = (char)(hi * 16 + lo);
      rd += 2;
    } else {
      *wr++ = *rd;
    }
  }
  *wr = 0;
}

static esp_err_t music_vol_get(httpd_req_t *req) {
  if (!provision_ok(req)) {
    return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "forbidden");
  }
  char query[64];
  char val[16];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
      httpd_query_key_value(query, "level", val, sizeof(val)) == ESP_OK) {
    music_set_volume(atoi(val));
  }
  char buf[48];
  int n = snprintf(buf, sizeof(buf), "{\"ok\":true,\"vol\":%d}",
                   music_volume());
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, buf, n);
}

static esp_err_t play_get(httpd_req_t *req) {
  if (!provision_ok(req)) {
    return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "forbidden");
  }
  char query[1024];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing url");
  }
  char url[MUSIC_URL_CAP];
  if (httpd_query_key_value(query, "url", url, sizeof(url)) != ESP_OK ||
      url[0] == '\0') {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing url");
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
  url_decode_inplace(url);
  if (music_play_track(url, title[0] ? title : NULL,
                       artist[0] ? artist : NULL, dur) != ESP_OK) {
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                               "play failed");
  }
  static const char kOk[] = "{\"ok\":true}\n";
  set_cors(req);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, kOk, sizeof(kOk) - 1);
}

static esp_err_t stop_get(httpd_req_t *req) {
  if (!provision_ok(req)) {
    return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "forbidden");
  }
  music_stop();
  static const char kOk[] = "{\"ok\":true}\n";
  set_cors(req);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, kOk, sizeof(kOk) - 1);
}

static esp_err_t route_get(httpd_req_t *req) {
  char qs[64] = {0};
  char mode[16] = {0};
  if (httpd_req_get_url_query_str(req, qs, sizeof(qs)) == ESP_OK &&
      httpd_query_key_value(qs, "mode", mode, sizeof(mode)) == ESP_OK) {
    if (!wg_tunnel_set_mode_str(mode)) {
      return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid mode");
    }
  }
  char resp[160];
  snprintf(resp, sizeof(resp), "{\"ok\":true,\"mode\":\"%s\",\"route\":\"%s\"}\n",
           wg_tunnel_get_mode_name(), wg_tunnel_get_route_name());
  set_cors(req);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, resp, strlen(resp));
}

esp_err_t ws_server_start(void) {
  httpd_ssl_config_t config = HTTPD_SSL_CONFIG_DEFAULT();
  config.httpd.server_port = 443;
  config.httpd.max_open_sockets = 7;
  config.httpd.max_uri_handlers = 12;
  config.httpd.lru_purge_enable = true;
  // TLS handshakes need more stack than plain HTTP.
  config.httpd.stack_size = 10240;
  config.httpd.task_priority = 5;
  config.servercert = (const uint8_t *)k_servercert_pem_start;
  config.servercert_len = k_servercert_pem_end - k_servercert_pem_start;
  config.prvtkey_pem = (const uint8_t *)k_privkey_pem_start;
  config.prvtkey_len = k_privkey_pem_end - k_privkey_pem_start;

  esp_err_t err = httpd_ssl_start(&s_server, &config);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "httpd_ssl_start: %s", esp_err_to_name(err));
    s_server = NULL;
    return err;
  }

  const httpd_uri_t index_uri = {
      .uri = "/", .method = HTTP_GET, .handler = index_get, .user_ctx = NULL};
  const httpd_uri_t status_uri = {
      .uri = "/api/status", .method = HTTP_GET, .handler = status_get,
      .user_ctx = NULL};
  const httpd_uri_t status_opt = {
      .uri = "/api/status", .method = HTTP_OPTIONS, .handler = options_handler,
      .user_ctx = NULL};

  ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_server, &index_uri), TAG,
                      "index");
  ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_server, &status_uri), TAG,
                      "status");
  ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_server, &status_opt), TAG,
                      "status options");

#ifdef CONFIG_RELAY_ENABLE_STA_PROVISIONING
  const httpd_uri_t wifi_uri = {
      .uri = "/api/wifi", .method = HTTP_POST, .handler = wifi_post,
      .user_ctx = NULL};
  ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_server, &wifi_uri), TAG,
                      "wifi");
#else
  ESP_LOGI(TAG, "STA provisioning endpoint disabled by Kconfig");
#endif

  const httpd_uri_t update_uri = {
      .uri = "/api/update", .method = HTTP_POST, .handler = update_post,
      .user_ctx = NULL};
  ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_server, &update_uri), TAG,
                      "update");

  const httpd_uri_t play_uri = {
      .uri = "/play", .method = HTTP_GET, .handler = play_get,
      .user_ctx = NULL};
  const httpd_uri_t stop_uri = {
      .uri = "/stop", .method = HTTP_GET, .handler = stop_get,
      .user_ctx = NULL};
  ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_server, &play_uri), TAG,
                      "play");
  ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_server, &stop_uri), TAG,
                      "stop");
  const httpd_uri_t music_vol_uri = {
      .uri = "/music-vol", .method = HTTP_GET, .handler = music_vol_get,
      .user_ctx = NULL};
  ESP_RETURN_ON_ERROR(
      httpd_register_uri_handler(s_server, &music_vol_uri), TAG, "music-vol");
  const httpd_uri_t route_uri = {
      .uri = "/api/route", .method = HTTP_GET, .handler = route_get,
      .user_ctx = NULL};
  ESP_RETURN_ON_ERROR(
      httpd_register_uri_handler(s_server, &route_uri), TAG, "route");

  ESP_LOGI(TAG, "HTTPS listening on port 443");
  return ESP_OK;
}
