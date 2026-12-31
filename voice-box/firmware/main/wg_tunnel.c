// WireGuard UDP hole-punching & 3-tier automatic gateway routing.
#include "wg_tunnel.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wireguard.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "voice_config.h"
#include "wifi_ap.h"
#include "wol.h"

static const char *TAG = "wg_tunnel";

#define GW_LAPTOP_MAC "7C-10-C9-AE-5C-7F"
#define GW_WOL_MIN_INTERVAL_MS 120000

#define LAN_PROBE_INTERVAL_MS 45000
#define WG_KEEPALIVE_INTERVAL_MS 30000
#define BACKUP_RETRY_INTERVAL_MS 45000
#define WG_PUNCH_WAIT_MS 18000

static volatile gw_route_t s_route = GW_ROUTE_LAN;
static volatile gw_route_mode_t s_mode = GW_MODE_AUTO;
static volatile bool s_gateway_ok = false;
static volatile bool s_wg_up = false;
static volatile bool s_net_changed = false;
static TaskHandle_t s_task = NULL;
static int64_t s_last_wol_ms = -GW_WOL_MIN_INTERVAL_MS;

static char s_stun_ep[32] = "";
static char s_peer_ep[32] = "";

static wireguard_ctx_t s_wg_ctx = {0};
static wireguard_config_t s_wg_cfg = ESP_WIREGUARD_CONFIG_DEFAULT();
static bool s_wg_active = false;
static char s_wg_endpoint_buf[48] = "";

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

static bool is_private_url(const char *url) {
  if (!url) return false;
  const char *p = strstr(url, "://");
  if (!p) return false;
  p += 3;
  unsigned a = 0, b = 0;
  if (sscanf(p, "%u.%u.", &a, &b) != 2) return false;
  return a == 10 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168);
}

static bool has_backup_url(void) {
  return CONFIG_VOICE_BACKUP_GW_URL[0] != '\0' &&
         strcmp(CONFIG_VOICE_BACKUP_GW_URL, "BACKUP_GW_PLACEHOLDER") != 0;
}

static bool has_wg_keys(void) {
#if CONFIG_VOICE_WG_ENABLE
  return CONFIG_VOICE_WG_PRIVATE_KEY[0] != '\0' &&
         CONFIG_VOICE_WG_PEER_PUBKEY[0] != '\0' &&
         has_backup_url();
#else
  return false;
#endif
}

static void maybe_wake_laptop(const char *why) {
  int64_t t = now_ms();
  if (t - s_last_wol_ms < GW_WOL_MIN_INTERVAL_MS) return;
  s_last_wol_ms = t;
  ESP_LOGW(TAG, "LAN gateway unreachable (%s); WoL -> %s", why, GW_LAPTOP_MAC);
  wol_result_t res;
  wol_send(GW_LAPTOP_MAC, "wg_tunnel", &res);
}

static bool probe_health_url(const char *base_url, int timeout_ms) {
  if (!base_url || base_url[0] == '\0') return false;
  size_t blen = strlen(base_url);
  while (blen > 0 && base_url[blen - 1] == '/') blen--;
  char url[224];
  snprintf(url, sizeof(url), "%.*s/health", (int)blen, base_url);

  esp_http_client_config_t cfg = {
      .url = url,
      .timeout_ms = timeout_ms,
      .crt_bundle_attach = esp_crt_bundle_attach,
  };
  esp_http_client_handle_t h = esp_http_client_init(&cfg);
  if (!h) return false;
  esp_err_t err = esp_http_client_perform(h);
  int code = esp_http_client_get_status_code(h);
  esp_http_client_cleanup(h);
  return err == ESP_OK && code == 200;
}

// ============================================================================
// RFC 5389 STUN Binding Request on fixed local UDP port
// ============================================================================
static bool stun_query_one(const char *host, uint16_t port, uint16_t local_port,
                           char *out_ip, size_t out_ip_sz, uint16_t *out_port) {
  struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_DGRAM};
  struct addrinfo *res = NULL;
  char port_s[8];
  snprintf(port_s, sizeof(port_s), "%u", (unsigned)port);
  if (getaddrinfo(host, port_s, &hints, &res) != 0 || !res) {
    return false;
  }

  int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (sock < 0) {
    freeaddrinfo(res);
    return false;
  }

  int reuse = 1;
  setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  struct timeval tv = {.tv_sec = 2, .tv_usec = 500000};
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

  struct sockaddr_in local = {0};
  local.sin_family = AF_INET;
  local.sin_addr.s_addr = htonl(INADDR_ANY);
  local.sin_port = htons(local_port);
  if (bind(sock, (struct sockaddr *)&local, sizeof(local)) != 0) {
    ESP_LOGW(TAG, "STUN bind UDP %u failed (errno=%d)", (unsigned)local_port, errno);
    close(sock);
    freeaddrinfo(res);
    return false;
  }

  uint8_t req[20] = {0};
  req[0] = 0x00;
  req[1] = 0x01;  // Binding Request
  req[4] = 0x21;
  req[5] = 0x12;
  req[6] = 0xA4;
  req[7] = 0x42;  // Magic Cookie
  esp_fill_random(&req[8], 12);

  bool ok = false;
  if (sendto(sock, req, sizeof(req), 0, res->ai_addr, res->ai_addrlen) == sizeof(req)) {
    uint8_t buf[256];
    ssize_t n = recvfrom(sock, buf, sizeof(buf), 0, NULL, NULL);
    if (n >= 20 && memcmp(&buf[8], &req[8], 12) == 0) {
      size_t pos = 20;
      while (pos + 4 <= (size_t)n) {
        uint16_t atype = (uint16_t)((buf[pos] << 8) | buf[pos + 1]);
        uint16_t alen = (uint16_t)((buf[pos + 2] << 8) | buf[pos + 3]);
        const uint8_t *val = &buf[pos + 4];
        pos += 4 + ((alen + 3U) & ~3U);
        if (pos > (size_t)n) break;
        if (atype == 0x0020 && alen >= 8 && val[1] == 0x01) {
          uint16_t xp = (uint16_t)((val[2] << 8) | val[3]) ^ 0x2112U;
          uint8_t ip4[4] = {
              (uint8_t)(val[4] ^ 0x21),
              (uint8_t)(val[5] ^ 0x12),
              (uint8_t)(val[6] ^ 0xA4),
              (uint8_t)(val[7] ^ 0x42),
          };
          snprintf(out_ip, out_ip_sz, "%u.%u.%u.%u", ip4[0], ip4[1], ip4[2], ip4[3]);
          *out_port = xp;
          ok = true;
          break;
        } else if (atype == 0x0001 && alen >= 8 && val[1] == 0x01) {
          uint16_t mp = (uint16_t)((val[2] << 8) | val[3]);
          snprintf(out_ip, out_ip_sz, "%u.%u.%u.%u", val[4], val[5], val[6], val[7]);
          *out_port = mp;
          ok = true;
          break;
        }
      }
    }
  }

  close(sock);
  freeaddrinfo(res);
  return ok;
}

static bool stun_discover(uint16_t local_port, char *out_ip, size_t out_ip_sz,
                          uint16_t *out_port) {
  static const struct {
    const char *host;
    uint16_t port;
  } k_stuns[] = {
      {"stun.miwifi.com", 3478},
      {"stun.chat.bilibili.com", 3478},
      {"stun.cloudflare.com", 3478},
  };
  for (size_t i = 0; i < sizeof(k_stuns) / sizeof(k_stuns[0]); i++) {
    if (stun_query_one(k_stuns[i].host, k_stuns[i].port, local_port, out_ip,
                       out_ip_sz, out_port)) {
      snprintf(s_stun_ep, sizeof(s_stun_ep), "%s:%u", out_ip, (unsigned)*out_port);
      ESP_LOGI(TAG, "STUN (%s) UDP %u -> %s", k_stuns[i].host,
               (unsigned)local_port, s_stun_ep);
      return true;
    }
  }
  ESP_LOGW(TAG, "all STUN servers failed");
  return false;
}

// ============================================================================
// HTTPS Signaling via Singapore /voice-api/wg-signal
// ============================================================================
typedef struct {
  char buf[512];
  size_t len;
} sig_resp_t;

static esp_err_t sig_http_evt(esp_http_client_event_t *evt) {
  if (evt->event_id == HTTP_EVENT_ON_DATA && evt->user_data && evt->data_len > 0) {
    sig_resp_t *r = (sig_resp_t *)evt->user_data;
    size_t room = sizeof(r->buf) - 1 - r->len;
    size_t take = (size_t)evt->data_len < room ? (size_t)evt->data_len : room;
    if (take > 0) {
      memcpy(r->buf + r->len, evt->data, take);
      r->len += take;
      r->buf[r->len] = '\0';
    }
  }
  return ESP_OK;
}

static bool exchange_wg_signal(const char *my_ip, uint16_t my_port,
                               char *peer_ip, size_t peer_ip_sz,
                               uint16_t *peer_port, int *peer_age_s) {
  if (!has_backup_url()) return false;
  const char *base = CONFIG_VOICE_BACKUP_GW_URL;
  size_t blen = strlen(base);
  while (blen > 0 && base[blen - 1] == '/') blen--;

  char url[240];
  snprintf(url, sizeof(url), "%.*s/wg-signal", (int)blen, base);

  bool is_punching = (my_ip != NULL && my_ip[0] != '\0' && my_port > 0);
  char req_body[192];
  snprintf(req_body, sizeof(req_body),
           "{\"role\":\"box\",\"ip\":\"%s\",\"port\":%u,\"connected\":%s}",
           is_punching ? my_ip : "", (unsigned)(is_punching ? my_port : 0),
           is_punching ? "false" : "true");

  sig_resp_t resp = {0};
  esp_http_client_config_t cfg = {
      .url = url,
      .method = HTTP_METHOD_POST,
      .timeout_ms = 6000,
      .event_handler = sig_http_evt,
      .user_data = &resp,
      .crt_bundle_attach = esp_crt_bundle_attach,
  };
  esp_http_client_handle_t h = esp_http_client_init(&cfg);
  if (!h) return false;

  esp_http_client_set_header(h, "Content-Type", "application/json");
  if (voice_config_has_token()) {
    esp_http_client_set_header(h, "X-Voice-Token", voice_config_get_token());
  }
  esp_http_client_set_post_field(h, req_body, strlen(req_body));

  esp_err_t err = esp_http_client_perform(h);
  int status = esp_http_client_get_status_code(h);
  esp_http_client_cleanup(h);

  if (err != ESP_OK || status != 200 || resp.len == 0) {
    ESP_LOGW(TAG, "wg-signal failed: err=%s status=%d", esp_err_to_name(err), status);
    return false;
  }

  cJSON *root = cJSON_Parse(resp.buf);
  if (!root) return false;

  // Ensure wall clock is synced so WireGuard TAI64N handshake timestamps succeed.
  cJSON *jnow = cJSON_GetObjectItem(root, "now");
  if (cJSON_IsNumber(jnow) && jnow->valuedouble > 1700000000.0) {
    time_t cur = time(NULL);
    if (cur < 1700000000) {
      struct timeval tv = {.tv_sec = (time_t)jnow->valuedouble, .tv_usec = 0};
      settimeofday(&tv, NULL);
      ESP_LOGI(TAG, "system clock synced from wg-signal: %lld", (long long)tv.tv_sec);
    }
  }

  cJSON *jip = cJSON_GetObjectItem(root, "peer_ip");
  cJSON *jport = cJSON_GetObjectItem(root, "peer_port");
  cJSON *jage = cJSON_GetObjectItem(root, "peer_age_s");

  bool got_peer = false;
  if (cJSON_IsString(jip) && jip->valuestring[0] &&
      cJSON_IsNumber(jport) && jport->valueint > 0 && jport->valueint <= 65535) {
    strlcpy(peer_ip, jip->valuestring, peer_ip_sz);
    *peer_port = (uint16_t)jport->valueint;
    *peer_age_s = cJSON_IsNumber(jage) ? jage->valueint : 0;
    snprintf(s_peer_ep, sizeof(s_peer_ep), "%s:%u", peer_ip, (unsigned)*peer_port);
    got_peer = true;
  } else {
    peer_ip[0] = '\0';
    *peer_port = 0;
    *peer_age_s = -1;
  }

  cJSON_Delete(root);
  return got_peer;
}

// ============================================================================
// WireGuard Lifecycle
// ============================================================================
static void wg_stop(void) {
  if (s_wg_active) {
    esp_wireguard_disconnect(&s_wg_ctx);
    memset(&s_wg_ctx, 0, sizeof(s_wg_ctx));
    s_wg_active = false;
  }
  s_wg_up = false;
}

static bool wg_connect_peer(const char *peer_ip, uint16_t peer_port) {
  wg_stop();

  strlcpy(s_wg_endpoint_buf, peer_ip, sizeof(s_wg_endpoint_buf));
  memset(&s_wg_cfg, 0, sizeof(s_wg_cfg));
  s_wg_cfg.private_key = (char *)CONFIG_VOICE_WG_PRIVATE_KEY;
  s_wg_cfg.listen_port = CONFIG_VOICE_WG_LISTEN_PORT;
  s_wg_cfg.public_key = (char *)CONFIG_VOICE_WG_PEER_PUBKEY;
  s_wg_cfg.allowed_ip = (char *)CONFIG_VOICE_WG_LOCAL_IP;
  s_wg_cfg.allowed_ip_mask = (char *)CONFIG_VOICE_WG_LOCAL_MASK;
  s_wg_cfg.endpoint = s_wg_endpoint_buf;
  s_wg_cfg.port = (int)peer_port;
  s_wg_cfg.persistent_keepalive = 20;

  esp_err_t err = esp_wireguard_init(&s_wg_cfg, &s_wg_ctx);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "esp_wireguard_init failed: %s", esp_err_to_name(err));
    return false;
  }

  err = esp_wireguard_connect(&s_wg_ctx);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "esp_wireguard_connect failed: %s", esp_err_to_name(err));
    esp_wireguard_disconnect(&s_wg_ctx);
    memset(&s_wg_ctx, 0, sizeof(s_wg_ctx));
    return false;
  }
  s_wg_active = true;
  ESP_LOGI(TAG, "WireGuard punching %s:%u from local UDP %d...",
           peer_ip, (unsigned)peer_port, CONFIG_VOICE_WG_LISTEN_PORT);
  return true;
}

static bool wg_start_and_punch(const char *my_ip, uint16_t my_port,
                               const char *peer_ip, uint16_t peer_port) {
  char cur_ip[48] = {0};
  strlcpy(cur_ip, peer_ip, sizeof(cur_ip));
  uint16_t cur_port = peer_port;

  if (!wg_connect_peer(cur_ip, cur_port)) {
    return false;
  }

  // Wait up to WG_PUNCH_WAIT_MS for handshake + HTTP /health through tunnel.
  // If gaming laptop refreshes its STUN port mid-punch, immediately retarget!
  int64_t deadline = now_ms() + WG_PUNCH_WAIT_MS;
  int64_t last_sig = now_ms();
  int retarget_cnt = 0;
  while (now_ms() < deadline) {
    if (esp_wireguardif_peer_is_up(&s_wg_ctx) == ESP_OK) {
      s_wg_up = true;
      ESP_LOGI(TAG, "WireGuard handshake UP with %s:%u! Probing %s/health...",
               cur_ip, (unsigned)cur_port, CONFIG_VOICE_WG_PEER_GW_URL);
      if (probe_health_url(CONFIG_VOICE_WG_PEER_GW_URL, 3500)) {
        ESP_LOGI(TAG, "WireGuard direct gateway READY: %s", CONFIG_VOICE_WG_PEER_GW_URL);
        return true;
      }
    }
    if (now_ms() - last_sig >= 3000) {
      last_sig = now_ms();
      char tmp_ip[48] = {0};
      uint16_t tmp_port = 0;
      int tmp_age = -1;
      if (exchange_wg_signal(my_ip, my_port, tmp_ip, sizeof(tmp_ip), &tmp_port, &tmp_age) &&
          tmp_ip[0] != '\0' && tmp_port > 0 && tmp_age >= 0 && tmp_age <= 300 &&
          (strcmp(tmp_ip, cur_ip) != 0 || tmp_port != cur_port) &&
          retarget_cnt < 2) {
        ESP_LOGI(TAG, "peer endpoint refreshed %s:%u -> %s:%u; retargeting punch",
                 cur_ip, (unsigned)cur_port, tmp_ip, (unsigned)tmp_port);
        strlcpy(cur_ip, tmp_ip, sizeof(cur_ip));
        cur_port = tmp_port;
        retarget_cnt++;
        if (!wg_connect_peer(cur_ip, cur_port)) {
          return false;
        }
        int64_t ext = now_ms() + 12000;
        if (ext > deadline) deadline = ext;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(500));
  }

  ESP_LOGW(TAG, "WireGuard punch timed out after %d ms (NAT may be symmetric or peer offline)",
           WG_PUNCH_WAIT_MS);
  wg_stop();
  return false;
}

static bool try_wg_punch_route(void) {
  if (!has_wg_keys()) return false;
  // Release local UDP port before STUN query.
  wg_stop();

  char my_ip[32] = {0};
  uint16_t my_port = 0;
  if (!stun_discover((uint16_t)CONFIG_VOICE_WG_LISTEN_PORT, my_ip, sizeof(my_ip), &my_port)) {
    return false;
  }

  char peer_ip[48] = {0};
  uint16_t peer_port = 0;
  int peer_age = -1;
  if (!exchange_wg_signal(my_ip, my_port, peer_ip, sizeof(peer_ip), &peer_port, &peer_age)) {
    ESP_LOGW(TAG, "no gaming laptop endpoint available from wg-signal");
    return false;
  }
  if (peer_age > 600) {
    ESP_LOGW(TAG, "gaming laptop signal stale (%ds old)", peer_age);
    return false;
  }
  ESP_LOGI(TAG, "wg-signal peer gaming=%s:%u (age=%ds)", peer_ip, (unsigned)peer_port, peer_age);
  return wg_start_and_punch(my_ip, my_port, peer_ip, peer_port);
}

static void set_active_route(gw_route_t r, bool ok) {
  if (r == GW_ROUTE_LAN) {
    wg_stop();
    voice_config_set_active_url(NULL);
  } else if (r == GW_ROUTE_WG) {
    voice_config_set_active_url(CONFIG_VOICE_WG_PEER_GW_URL);
  } else {
    wg_stop();
    voice_config_set_active_url(has_backup_url() ? CONFIG_VOICE_BACKUP_GW_URL : NULL);
  }
  bool changed = (s_route != r);
  s_route = r;
  s_gateway_ok = ok;
  if (changed) {
    ESP_LOGI(TAG, "gateway route -> %s (%s, ok=%d)",
             wg_tunnel_get_route_name(), voice_config_get_url(), (int)ok);
  }
}

static void wg_route_task(void *arg) {
  (void)arg;
  // Wait for Wi-Fi STA before initial probe.
  while (!wifi_sta_up()) {
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
  vTaskDelay(pdMS_TO_TICKS(1500));

  for (;;) {
    if (!wifi_sta_up()) {
      wg_stop();
      s_gateway_ok = false;
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    }

    gw_route_mode_t mode = s_mode;
    const char *lan_url = voice_config_get_primary_url();

    if (mode == GW_MODE_LAN) {
      bool ok = probe_health_url(lan_url, 2500);
      set_active_route(GW_ROUTE_LAN, ok);
      if (!ok && is_private_url(lan_url)) maybe_wake_laptop("lan_forced");
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(LAN_PROBE_INTERVAL_MS));
      continue;
    }

    if (mode == GW_MODE_BACKUP) {
      bool ok = has_backup_url() && probe_health_url(CONFIG_VOICE_BACKUP_GW_URL, 5000);
      set_active_route(GW_ROUTE_BACKUP, ok);
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(LAN_PROBE_INTERVAL_MS));
      continue;
    }

    if (mode == GW_MODE_WG) {
      bool ok = false;
      if (s_wg_active && esp_wireguardif_peer_is_up(&s_wg_ctx) == ESP_OK &&
          probe_health_url(CONFIG_VOICE_WG_PEER_GW_URL, 3000)) {
        ok = true;
      } else {
        ok = try_wg_punch_route();
      }
      if (ok) {
        set_active_route(GW_ROUTE_WG, true);
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(WG_KEEPALIVE_INTERVAL_MS));
      } else {
        s_gateway_ok = false;
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(15000));
      }
      continue;
    }

    // ---- AUTO mode: 1) LAN -> 2) WireGuard direct punch -> 3) Singapore backup ----
    bool net_changed = s_net_changed;
    s_net_changed = false;
    if (net_changed) {
      ESP_LOGI(TAG, "STA network changed; immediately re-evaluating optimal gateway route");
    }

    if (!net_changed && s_route == GW_ROUTE_WG && s_wg_active) {
      if (esp_wireguardif_peer_is_up(&s_wg_ctx) == ESP_OK &&
          probe_health_url(CONFIG_VOICE_WG_PEER_GW_URL, 3500)) {
        s_gateway_ok = true;
        // Refresh signaling heartbeat while keeping tunnel up.
        char tmp_ip[48] = {0};
        uint16_t tmp_port = 0;
        int tmp_age = -1;
        exchange_wg_signal("", 0, tmp_ip, sizeof(tmp_ip), &tmp_port, &tmp_age);
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(WG_KEEPALIVE_INTERVAL_MS));
        continue;
      }
      ESP_LOGW(TAG, "WireGuard tunnel lost; re-evaluating route...");
      wg_stop();
    }

    // Step 1: Try home LAN direct first (zero latency).
    if (probe_health_url(lan_url, 2500)) {
      set_active_route(GW_ROUTE_LAN, true);
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(LAN_PROBE_INTERVAL_MS));
      continue;
    }

    if (is_private_url(lan_url)) {
      maybe_wake_laptop("probe");
    }

    // Step 2: Try WireGuard UDP hole-punch directly to gaming laptop.
    if (try_wg_punch_route()) {
      set_active_route(GW_ROUTE_WG, true);
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(WG_KEEPALIVE_INTERVAL_MS));
      continue;
    }

    // Step 3: Automatic fallback to Singapore backup server.
    if (has_backup_url() && probe_health_url(CONFIG_VOICE_BACKUP_GW_URL, 5000)) {
      set_active_route(GW_ROUTE_BACKUP, true);
    } else {
      set_active_route(has_backup_url() ? GW_ROUTE_BACKUP : GW_ROUTE_LAN, false);
    }

    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(BACKUP_RETRY_INTERVAL_MS));
  }
}

void wg_tunnel_start(void) {
  if (s_task != NULL) return;
  xTaskCreate(wg_route_task, "gw_route", 6144, NULL, 3, &s_task);
}

void wg_tunnel_notify_unreachable(void) {
  if (s_route == GW_ROUTE_LAN && is_private_url(voice_config_get_primary_url())) {
    maybe_wake_laptop("turn");
  }
  if (s_task != NULL) {
    xTaskNotifyGive(s_task);
  }
}

void wg_tunnel_notify_net_change(void) {
  s_net_changed = true;
  if (s_task != NULL) {
    xTaskNotifyGive(s_task);
  }
}

gw_route_t wg_tunnel_get_route(void) { return s_route; }

const char *wg_tunnel_get_route_name(void) {
  switch (s_route) {
    case GW_ROUTE_LAN:
      return "lan";
    case GW_ROUTE_WG:
      return "wg";
    case GW_ROUTE_BACKUP:
      return "backup";
    default:
      return "unknown";
  }
}

const char *wg_tunnel_get_mode_name(void) {
  switch (s_mode) {
    case GW_MODE_AUTO:
      return "auto";
    case GW_MODE_LAN:
      return "lan";
    case GW_MODE_WG:
      return "wg";
    case GW_MODE_BACKUP:
      return "backup";
    default:
      return "auto";
  }
}

bool wg_tunnel_gateway_ok(void) { return s_gateway_ok; }

bool wg_tunnel_is_wg_up(void) { return s_wg_up; }

void wg_tunnel_get_diag(wg_tunnel_diag_t *out) {
  if (!out) return;
  memset(out, 0, sizeof(*out));
  out->route = s_route;
  out->mode = s_mode;
  out->gateway_ok = s_gateway_ok;
  out->wg_up = s_wg_up;
  strlcpy(out->stun_ep, s_stun_ep, sizeof(out->stun_ep));
  strlcpy(out->peer_ep, s_peer_ep, sizeof(out->peer_ep));
  strlcpy(out->active_url, voice_config_get_url(), sizeof(out->active_url));
}

bool wg_tunnel_set_mode_str(const char *mode_str) {
  if (!mode_str) return false;
  if (strcmp(mode_str, "auto") == 0) {
    s_mode = GW_MODE_AUTO;
  } else if (strcmp(mode_str, "lan") == 0) {
    s_mode = GW_MODE_LAN;
  } else if (strcmp(mode_str, "wg") == 0) {
    s_mode = GW_MODE_WG;
  } else if (strcmp(mode_str, "backup") == 0) {
    s_mode = GW_MODE_BACKUP;
  } else {
    return false;
  }
  ESP_LOGI(TAG, "route mode switched -> %s", mode_str);
  if (s_task != NULL) {
    xTaskNotifyGive(s_task);
  }
  return true;
}
