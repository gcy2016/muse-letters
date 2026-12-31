// Wi-Fi for the relay box.
//
// The softAP is always on: the phone joins "CANLink-Relay" and opens
// https://192.168.4.1/ for the debug/provisioning page.  When at least one
// network is saved, the box also runs STA (APSTA).  It scans and joins the
// saved network with the strongest signal, then retries with exponential
// backoff.  If none can be joined the box stays reachable on its own AP.
//
// Passwords are stored in our own NVS blob only, never logged and never sent
// anywhere.  The Wi-Fi driver uses WIFI_STORAGE_RAM so it keeps no second copy.

#include "wifi_ap.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "lwip/ip_addr.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "wg_tunnel.h"

static const char *TAG = "wifi";

#define WIFI_NVS_NS "relay_wifi"
#define WIFI_NVS_LIST "networks"

typedef struct {
  char ssid[33];
  char pass[65];
} saved_net_t;

static volatile bool s_ap_up;
static volatile bool s_sta_up;
static volatile bool s_sta_connecting;
static TaskHandle_t s_supervisor;
// Reconnect backoff state: a failed STA attempt (wrong password, AP gone)
// must not turn into a scan/connect storm that starves the AP.  The
// supervisor may not start a new attempt before s_next_attempt_ms; every
// failure doubles the wait from 2 s up to 60 s, a successful join resets it.
static volatile int64_t s_next_attempt_ms;
static volatile uint32_t s_fail_count;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

static void note_attempt_failed(void) {
  uint32_t wait_s = 2u << (s_fail_count < 5 ? s_fail_count : 5);
  if (wait_s > 60) wait_s = 60;
  s_fail_count++;
  s_next_attempt_ms = now_ms() + (int64_t)wait_s * 1000;
  ESP_LOGW(TAG, "STA retry backoff: next attempt in %lu s",
           (unsigned long)wait_s);
}

static void note_attempt_succeeded(void) {
  s_fail_count = 0;
  s_next_attempt_ms = 0;
}
static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_scan_lock;
static bool s_sta_netif_created;
static saved_net_t s_nets[WIFI_MAX_SAVED];
static size_t s_net_count;
static char s_preferred_ssid[33];
static char s_cur_ssid[33];
static char s_cur_ip[16];
static int8_t s_cur_rssi;
static char s_last_error[48];

static void set_error(const char *msg) {
  strlcpy(s_last_error, msg ? msg : "", sizeof(s_last_error));
}

static void lock(void) {
  if (s_lock != NULL) xSemaphoreTake(s_lock, portMAX_DELAY);
}
static void unlock(void) {
  if (s_lock != NULL) xSemaphoreGive(s_lock);
}

static void load_networks(void) {
  nvs_handle_t nvs;
  if (nvs_open(WIFI_NVS_NS, NVS_READONLY, &nvs) != ESP_OK) {
    return;
  }
  size_t len = sizeof(s_nets);
  if (nvs_get_blob(nvs, WIFI_NVS_LIST, s_nets, &len) == ESP_OK &&
      len >= sizeof(saved_net_t)) {
    s_net_count = len / sizeof(saved_net_t);
    if (s_net_count > WIFI_MAX_SAVED) {
      s_net_count = WIFI_MAX_SAVED;
    }
    for (size_t i = 0; i < s_net_count; i++) {
      s_nets[i].ssid[32] = '\0';
      s_nets[i].pass[64] = '\0';
    }
  }
  nvs_close(nvs);
}

static esp_err_t save_networks(void) {
  nvs_handle_t nvs;
  esp_err_t err = nvs_open(WIFI_NVS_NS, NVS_READWRITE, &nvs);
  if (err != ESP_OK) {
    return err;
  }
  err = nvs_set_blob(nvs, WIFI_NVS_LIST, s_nets,
                     s_net_count * sizeof(saved_net_t));
  if (err == ESP_OK) {
    err = nvs_commit(nvs);
  }
  nvs_close(nvs);
  return err;
}

static int find_network(const char *ssid) {
  for (size_t i = 0; i < s_net_count; i++) {
    if (strcmp(s_nets[i].ssid, ssid) == 0) {
      return (int)i;
    }
  }
  return -1;
}

static void apply_sta_config(const saved_net_t *net) {
  wifi_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  strlcpy((char *)cfg.sta.ssid, net->ssid, sizeof(cfg.sta.ssid));
  strlcpy((char *)cfg.sta.password, net->pass, sizeof(cfg.sta.password));
  cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
  cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
  cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
  esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "sta config for \"%s\": %s", net->ssid,
             esp_err_to_name(err));
    set_error("sta config failed");
  }
}

// Scans and returns the saved network seen with the strongest signal.  Runs in
// the supervisor task; a scan takes a couple of seconds and can briefly
// interrupt AP traffic, so it is only done while the uplink is down.
static const saved_net_t *pick_best_network(void) {
  if (s_scan_lock != NULL && xSemaphoreTake(s_scan_lock, 0) != pdTRUE) {
    return NULL;
  }
  wifi_scan_config_t scan = {.show_hidden = false};
  esp_err_t err = esp_wifi_scan_start(&scan, true);
  if (err != ESP_OK) {
    if (s_scan_lock != NULL) xSemaphoreGive(s_scan_lock);
    ESP_LOGW(TAG, "scan failed: %s", esp_err_to_name(err));
    set_error("scan failed");
    return NULL;
  }

  uint16_t ap_num = 0;
  esp_wifi_scan_get_ap_num(&ap_num);
  if (ap_num == 0 || ap_num > 64) {
    ap_num = ap_num > 64 ? 64 : ap_num;
  }
  wifi_ap_record_t *recs = calloc(ap_num ? ap_num : 1, sizeof(*recs));
  if (recs == NULL) {
    if (s_scan_lock != NULL) xSemaphoreGive(s_scan_lock);
    return NULL;
  }
  if (ap_num > 0 && esp_wifi_scan_get_ap_records(&ap_num, recs) != ESP_OK) {
    free(recs);
    if (s_scan_lock != NULL) xSemaphoreGive(s_scan_lock);
    return NULL;
  }
  if (s_scan_lock != NULL) xSemaphoreGive(s_scan_lock);

  const saved_net_t *best = NULL;
  int8_t best_rssi = -128;
  lock();
  for (uint16_t i = 0; i < ap_num; i++) {
    // Skip enterprise APs (no plain-password join).  Compare numerically:
    // enterprise modes are 5 (WPA2-ENT) and 10+ (WPA3-ENT family), while
    // personal WPA3 modes 6/7 must pass - transition-mode home routers.
    if (recs[i].authmode == WIFI_AUTH_WPA2_ENTERPRISE ||
        (int)recs[i].authmode >= 10) {
      continue;
    }
    int idx = find_network((const char *)recs[i].ssid);
    if (idx >= 0 && recs[i].rssi > best_rssi) {
      best = &s_nets[idx];
      best_rssi = recs[i].rssi;
    }
  }
  unlock();
  free(recs);
  return best;
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id,
                               void *data) {
  (void)arg;
  if (base == WIFI_EVENT) {
    switch (id) {
      case WIFI_EVENT_AP_START:
        s_ap_up = true;
        ESP_LOGI(TAG, "softAP started, ssid=\"%s\"", CONFIG_RELAY_AP_SSID);
        break;
      case WIFI_EVENT_AP_STOP:
        s_ap_up = false;
        ESP_LOGW(TAG, "softAP stopped");
        if (s_supervisor) xTaskNotifyGive(s_supervisor);
        break;
      case WIFI_EVENT_AP_STACONNECTED: {
        wifi_event_ap_staconnected_t *e = (wifi_event_ap_staconnected_t *)data;
        ESP_LOGI(TAG, "phone joined, aid=%d", e->aid);
        break;
      }
      case WIFI_EVENT_AP_STADISCONNECTED: {
        wifi_event_ap_stadisconnected_t *e =
            (wifi_event_ap_stadisconnected_t *)data;
        ESP_LOGI(TAG, "station left, aid=%d", e->aid);
        break;
      }
      case WIFI_EVENT_STA_START:
        // Driver start is not a connection attempt.  s_sta_connecting is
        // owned by the supervisor (set just before esp_wifi_connect(),
        // cleared by DISCONNECTED / GOT_IP); setting it here deadlocked
        // STA bring-up: no attempt was ever started, so no event ever
        // cleared the flag.
        if (s_supervisor) xTaskNotifyGive(s_supervisor);
        break;
      case WIFI_EVENT_STA_DISCONNECTED: {
        wifi_event_sta_disconnected_t *e = (wifi_event_sta_disconnected_t *)data;
        s_sta_up = false;
        s_sta_connecting = false;
        lock();
        s_cur_ip[0] = '\0';
        s_cur_ssid[0] = '\0';
        s_cur_rssi = 0;
        unlock();
        ESP_LOGW(TAG, "STA disconnected, reason=%d", e->reason);
        set_error("STA disconnected");
        note_attempt_failed();
        if (s_supervisor) xTaskNotifyGive(s_supervisor);
        break;
      }
      default:
        break;
    }
  } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
    ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
    s_sta_up = true;
    s_sta_connecting = false;
    note_attempt_succeeded();
    lock();
    snprintf(s_cur_ip, sizeof(s_cur_ip), IPSTR, IP2STR(&e->ip_info.ip));
    set_error("");
    unlock();
    ESP_LOGI(TAG, "STA got ip " IPSTR, IP2STR(&e->ip_info.ip));
    {
      // Make DNS observable and give lwIP a public fallback resolver:
      // cloud playback is the first feature that needs name lookups,
      // and a DHCP offer without a usable DNS used to fail silently.
      esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
      if (netif) {
        esp_netif_dns_info_t dns = {0};
        if (esp_netif_get_dns_info(netif, ESP_NETIF_DNS_MAIN, &dns) ==
            ESP_OK) {
          ESP_LOGI(TAG, "DNS main " IPSTR, IP2STR(&dns.ip.u_addr.ip4));
          if (dns.ip.u_addr.ip4.addr == 0) {
            dns.ip.type = ESP_IPADDR_TYPE_V4;
            dns.ip.u_addr.ip4.addr = ipaddr_addr("223.5.5.5");
            esp_netif_set_dns_info(netif, ESP_NETIF_DNS_MAIN, &dns);
            ESP_LOGW(TAG, "DNS main was empty, set to 223.5.5.5");
          }
        }
        esp_netif_dns_info_t fb = {0};
        fb.ip.type = ESP_IPADDR_TYPE_V4;
        fb.ip.u_addr.ip4.addr = ipaddr_addr("223.5.5.5");
        esp_netif_set_dns_info(netif, ESP_NETIF_DNS_FALLBACK, &fb);
      }
    }

    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
      lock();
      s_cur_rssi = ap.rssi;
      strlcpy(s_cur_ssid, (const char *)ap.ssid, sizeof(s_cur_ssid));
      unlock();
      ESP_LOGI(TAG, "STA joined \"%s\" rssi=%d", s_cur_ssid, ap.rssi);
    }
    wg_tunnel_notify_net_change();
  }
}

static void wifi_supervisor_task(void *arg) {
  (void)arg;
  uint32_t backoff_ms = 2000;
  bool first = true;
  for (;;) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(first ? 2000 : 10000));
    first = false;

    if (!s_ap_up) {
      // AP_STOP is rare (driver error / regulatory change). Bring it back.
      ESP_LOGW(TAG, "restarting Wi-Fi to recover the softAP");
      esp_wifi_stop();
      vTaskDelay(pdMS_TO_TICKS(1000));
      esp_err_t err = esp_wifi_start();
      if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_start: %s", esp_err_to_name(err));
      }
      continue;
    }

    lock();
    size_t net_cnt = s_net_count;
    bool has_pref = (s_preferred_ssid[0] != '\0');
    saved_net_t target = {0};
    if (has_pref) {
      int pidx = find_network(s_preferred_ssid);
      s_preferred_ssid[0] = '\0';
      if (pidx >= 0) {
        target = s_nets[pidx];
      } else {
        has_pref = false;
      }
    }
    unlock();

    if (net_cnt == 0 || s_sta_up) {
      backoff_ms = 2000;
      continue;
    }

    if (s_sta_connecting) {
      // An attempt is already in flight; its outcome arrives as an event.
      continue;
    }
    if (!has_pref) {
      int64_t wait_ms = s_next_attempt_ms - now_ms();
      if (wait_ms > 0) {
        // Backoff after a failed attempt: sleep it out instead of rescanning
        // immediately (the disconnect event wakes us early, hence this gate).
        vTaskDelay(pdMS_TO_TICKS((uint32_t)wait_ms));
        continue;
      }

      const saved_net_t *best = pick_best_network();
      if (best == NULL) {
        ESP_LOGW(TAG, "no saved network visible, staying in AP mode");
        set_error("saved network not found");
        note_attempt_failed();
        vTaskDelay(pdMS_TO_TICKS(backoff_ms));
        if (backoff_ms < 60000) backoff_ms *= 2;
        continue;
      }
      lock();
      target = *best;
      unlock();
    }

    s_sta_connecting = true;
    apply_sta_config(&target);
    ESP_LOGI(TAG, "STA connecting to \"%s\"", target.ssid);
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
      ESP_LOGW(TAG, "esp_wifi_connect: %s", esp_err_to_name(err));
      s_sta_connecting = false;
      note_attempt_failed();
      vTaskDelay(pdMS_TO_TICKS(backoff_ms));
      if (backoff_ms < 60000) backoff_ms *= 2;
    }
  }
}

static void build_ap_config(wifi_config_t *cfg) {
  memset(cfg, 0, sizeof(*cfg));
  snprintf((char *)cfg->ap.ssid, sizeof(cfg->ap.ssid), "%s",
           CONFIG_RELAY_AP_SSID);
  cfg->ap.ssid_len = 0;
  cfg->ap.channel = CONFIG_RELAY_AP_CHANNEL;
  cfg->ap.max_connection = CONFIG_RELAY_AP_MAX_STA;
  cfg->ap.beacon_interval = 100;
  cfg->ap.pmf_cfg.required = false;

  const size_t pass_len = strlen(CONFIG_RELAY_AP_PASSWORD);
  if (pass_len >= 8 && pass_len <= 63) {
    snprintf((char *)cfg->ap.password, sizeof(cfg->ap.password), "%s",
             CONFIG_RELAY_AP_PASSWORD);
    cfg->ap.authmode = WIFI_AUTH_WPA2_PSK;
  } else {
    cfg->ap.authmode = WIFI_AUTH_OPEN;
    ESP_LOGW(TAG, "AP password is not 8..63 chars, starting an OPEN network");
  }
}

esp_err_t wifi_start(void) {
  ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif init");
  esp_err_t err = esp_event_loop_create_default();
  if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
    return err;
  }

  s_lock = xSemaphoreCreateMutex();
  s_scan_lock = xSemaphoreCreateMutex();
  if (s_lock == NULL || s_scan_lock == NULL) {
    return ESP_ERR_NO_MEM;
  }

  wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
  ESP_RETURN_ON_ERROR(esp_wifi_init(&init_cfg), TAG, "wifi init");
  ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(
                          WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler,
                          NULL, NULL),
                      TAG, "wifi handler");
  ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(
                          IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler,
                          NULL, NULL),
                      TAG, "ip handler");

  load_networks();

  esp_netif_create_default_wifi_ap();
  wifi_config_t ap_cfg;
  build_ap_config(&ap_cfg);

  bool want_sta = s_net_count > 0;
  if (want_sta) {
    esp_netif_create_default_wifi_sta();
    s_sta_netif_created = true;
  }

  ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "storage");
  ESP_RETURN_ON_ERROR(esp_wifi_set_mode(want_sta ? WIFI_MODE_APSTA : WIFI_MODE_AP),
                      TAG, "wifi mode");
  ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg), TAG,
                      "ap config");
  ESP_RETURN_ON_ERROR(esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT20), TAG,
                      "bandwidth");
  esp_wifi_set_ps(WIFI_PS_NONE);
  ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "wifi start");

  if (xTaskCreatePinnedToCore(wifi_supervisor_task, "wifi_sup", 4096, NULL, 4,
                              &s_supervisor, 0) != pdPASS) {
    return ESP_ERR_NO_MEM;
  }
  return ESP_OK;
}

bool wifi_ap_up(void) { return s_ap_up; }
bool wifi_sta_up(void) { return s_sta_up; }

void wifi_get_status(wifi_status_t *out) {
  if (out == NULL) {
    return;
  }
  memset(out, 0, sizeof(*out));
  out->ap_up = s_ap_up;
  out->sta_up = s_sta_up;
  out->sta_connecting = s_sta_connecting;
  out->sta_rssi = s_cur_rssi;
  lock();
  strlcpy(out->sta_ssid, s_cur_ssid, sizeof(out->sta_ssid));
  strlcpy(out->sta_ip, s_cur_ip, sizeof(out->sta_ip));
  strlcpy(out->last_error, s_last_error, sizeof(out->last_error));
  out->saved_count = (uint8_t)s_net_count;
  unlock();
}

esp_err_t wifi_get_ap_ip(char *buf, size_t len) {
  if (buf == NULL || len < 8) {
    return ESP_ERR_INVALID_ARG;
  }
  esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
  if (netif == NULL) {
    return ESP_ERR_INVALID_STATE;
  }
  esp_netif_ip_info_t ip;
  if (esp_netif_get_ip_info(netif, &ip) != ESP_OK || ip.ip.addr == 0) {
    return ESP_ERR_INVALID_STATE;
  }
  snprintf(buf, len, IPSTR, IP2STR(&ip.ip));
  return ESP_OK;
}

const char *wifi_get_ap_ssid(void) { return CONFIG_RELAY_AP_SSID; }

static void ensure_apsta_mode(void) {
  wifi_mode_t mode;
  if (esp_wifi_get_mode(&mode) == ESP_OK && mode == WIFI_MODE_AP) {
    if (!s_sta_netif_created) {
      esp_netif_create_default_wifi_sta();
      s_sta_netif_created = true;
    }
    esp_wifi_set_mode(WIFI_MODE_APSTA);
  }
}

esp_err_t wifi_add_network(const char *ssid, const char *password) {
  if (ssid == NULL || ssid[0] == '\0' || strlen(ssid) > 32) {
    return ESP_ERR_INVALID_ARG;
  }
  if (password == NULL) password = "";
  if (strlen(password) > 64 || (strlen(password) > 0 && strlen(password) < 8)) {
    return ESP_ERR_INVALID_ARG;
  }

  ESP_LOGI(TAG, "provisioning network \"%s\"", ssid);
  lock();
  int idx = find_network(ssid);
  if (idx < 0) {
    if (s_net_count >= WIFI_MAX_SAVED) {
      memmove(&s_nets[0], &s_nets[1],
              (WIFI_MAX_SAVED - 1) * sizeof(saved_net_t));
      s_net_count = WIFI_MAX_SAVED - 1;
    }
    idx = (int)s_net_count++;
    memset(&s_nets[idx], 0, sizeof(saved_net_t));
  }
  strlcpy(s_nets[idx].ssid, ssid, sizeof(s_nets[idx].ssid));
  strlcpy(s_nets[idx].pass, password, sizeof(s_nets[idx].pass));
  strlcpy(s_preferred_ssid, ssid, sizeof(s_preferred_ssid));
  esp_err_t err = save_networks();
  unlock();
  if (err != ESP_OK) {
    return err;
  }

  // First saved network: switch AP -> APSTA.  The netif must exist before the
  // mode change; Wi-Fi is already started, so no second esp_wifi_start().
  ensure_apsta_mode();
  s_fail_count = 0;
  s_next_attempt_ms = 0;
  s_sta_up = false;
  if (s_supervisor) xTaskNotifyGive(s_supervisor);
  return ESP_OK;
}

size_t wifi_get_saved_ssids(char ssids[][33], size_t max_n) {
  if (ssids == NULL || max_n == 0) return 0;
  size_t n = 0;
  lock();
  n = s_net_count < max_n ? s_net_count : max_n;
  for (size_t i = 0; i < n; i++) {
    strlcpy(ssids[i], s_nets[i].ssid, 33);
  }
  unlock();
  return n;
}

esp_err_t wifi_connect_saved(const char *ssid) {
  if (ssid == NULL || ssid[0] == '\0' || strlen(ssid) > 32) {
    return ESP_ERR_INVALID_ARG;
  }
  lock();
  if (find_network(ssid) < 0) {
    unlock();
    return ESP_ERR_NOT_FOUND;
  }
  if (s_sta_up && strcmp(s_cur_ssid, ssid) == 0) {
    s_preferred_ssid[0] = '\0';
    unlock();
    return ESP_OK;
  }
  strlcpy(s_preferred_ssid, ssid, sizeof(s_preferred_ssid));
  unlock();

  ensure_apsta_mode();
  s_fail_count = 0;
  s_next_attempt_ms = 0;
  if (s_sta_up || s_sta_connecting) {
    esp_wifi_disconnect();
  }
  if (s_supervisor) xTaskNotifyGive(s_supervisor);
  return ESP_OK;
}

static int cmp_scan_rssi_desc(const void *a, const void *b) {
  const wifi_scan_item_t *ia = (const wifi_scan_item_t *)a;
  const wifi_scan_item_t *ib = (const wifi_scan_item_t *)b;
  if (ib->rssi != ia->rssi) return (int)ib->rssi - (int)ia->rssi;
  return strcmp(ia->ssid, ib->ssid);
}

esp_err_t wifi_scan_nearby(wifi_scan_item_t *out, size_t max_n, size_t *out_n) {
  if (out_n != NULL) *out_n = 0;
  if (out == NULL || max_n == 0) return ESP_ERR_INVALID_ARG;
  if (s_sta_connecting) return ESP_ERR_INVALID_STATE;
  if (s_scan_lock != NULL && xSemaphoreTake(s_scan_lock, 0) != pdTRUE) {
    return ESP_ERR_INVALID_STATE;
  }

  ensure_apsta_mode();

  wifi_scan_config_t scan = {.show_hidden = false};
  esp_err_t err = esp_wifi_scan_start(&scan, true);
  if (err != ESP_OK) {
    if (s_scan_lock != NULL) xSemaphoreGive(s_scan_lock);
    return err;
  }

  uint16_t ap_num = 0;
  esp_wifi_scan_get_ap_num(&ap_num);
  if (ap_num > 64) ap_num = 64;

  wifi_ap_record_t *recs = NULL;
  if (ap_num > 0) {
    recs = calloc(ap_num, sizeof(*recs));
    if (recs == NULL) {
      if (s_scan_lock != NULL) xSemaphoreGive(s_scan_lock);
      return ESP_ERR_NO_MEM;
    }
    err = esp_wifi_scan_get_ap_records(&ap_num, recs);
    if (err != ESP_OK) {
      free(recs);
      if (s_scan_lock != NULL) xSemaphoreGive(s_scan_lock);
      return err;
    }
  }
  if (s_scan_lock != NULL) xSemaphoreGive(s_scan_lock);

  wifi_scan_item_t *tmp = calloc(64, sizeof(*tmp));
  if (tmp == NULL) {
    free(recs);
    return ESP_ERR_NO_MEM;
  }
  size_t count = 0;
  lock();
  for (uint16_t i = 0; i < ap_num; i++) {
    const char *ssid = (const char *)recs[i].ssid;
    if (ssid[0] == '\0') continue;
    // Deduplicate by SSID, keeping the strongest signal.
    int dup = -1;
    for (size_t j = 0; j < count; j++) {
      if (strcmp(tmp[j].ssid, ssid) == 0) {
        dup = (int)j;
        break;
      }
    }
    if (dup >= 0) {
      if (recs[i].rssi > tmp[dup].rssi) {
        tmp[dup].rssi = recs[i].rssi;
        tmp[dup].secure = (recs[i].authmode != WIFI_AUTH_OPEN);
      }
      continue;
    }
    if (count >= 64) break;
    strlcpy(tmp[count].ssid, ssid, sizeof(tmp[count].ssid));
    tmp[count].rssi = recs[i].rssi;
    tmp[count].secure = (recs[i].authmode != WIFI_AUTH_OPEN);
    tmp[count].saved = (find_network(ssid) >= 0);
    count++;
  }
  unlock();
  free(recs);

  if (count > 1) {
    qsort(tmp, count, sizeof(tmp[0]), cmp_scan_rssi_desc);
  }
  size_t copy_n = count < max_n ? count : max_n;
  if (copy_n > 0) {
    memcpy(out, tmp, copy_n * sizeof(wifi_scan_item_t));
  }
  free(tmp);
  if (out_n != NULL) *out_n = copy_n;
  return ESP_OK;
}

esp_err_t wifi_clear_networks(void) {
  lock();
  s_net_count = 0;
  s_preferred_ssid[0] = '\0';
  memset(s_nets, 0, sizeof(s_nets));
  esp_err_t err = save_networks();
  unlock();
  return err;
}
