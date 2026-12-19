// Wake-on-LAN (WoL) magic packet sender and NVS-backed target MAC config.
#include "wol.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "sdkconfig.h"
#include "wifi_ap.h"

static const char *TAG = "wol";

#define WOL_NVS_NS "wol_cfg"
#define WOL_NVS_MAC "mac"
#define WOL_PACKET_LEN 102
#define WOL_BURST_COUNT 3
#define WOL_BURST_INTERVAL_MS 100

static SemaphoreHandle_t s_lock;
static uint8_t s_mac_bytes[6];
static char s_mac_str[18];
static uint32_t s_sent_count;
static uint32_t s_fail_count;
static bool s_last_ok;
static char s_last_trigger[16] = "none";
static char s_last_error[48];

static void lock(void) {
  if (s_lock != NULL) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
  }
}

static void unlock(void) {
  if (s_lock != NULL) {
    xSemaphoreGive(s_lock);
  }
}

static int hex_val(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

bool wol_parse_mac(const char *str, uint8_t out_mac[6], char *out_norm,
                   size_t norm_len) {
  if (str == NULL) {
    return false;
  }
  while (*str == ' ' || *str == '\t') {
    str++;
  }
  size_t len = strlen(str);
  while (len > 0 && (str[len - 1] == ' ' || str[len - 1] == '\t' ||
                     str[len - 1] == '\r' || str[len - 1] == '\n')) {
    len--;
  }
  if (len != 17) {
    return false;
  }

  uint8_t mac[6];
  char sep = 0;
  for (int i = 0; i < 6; i++) {
    int hi = hex_val(str[i * 3]);
    int lo = hex_val(str[i * 3 + 1]);
    if (hi < 0 || lo < 0) {
      return false;
    }
    mac[i] = (uint8_t)((hi << 4) | lo);
    if (i < 5) {
      char s = str[i * 3 + 2];
      if (s != '-' && s != ':') {
        return false;
      }
      if (sep == 0) {
        sep = s;
      } else if (s != sep) {
        return false;
      }
    }
  }

  bool all_zero = true;
  bool all_ff = true;
  for (int i = 0; i < 6; i++) {
    if (mac[i] != 0x00) all_zero = false;
    if (mac[i] != 0xFF) all_ff = false;
  }
  if (all_zero || all_ff) {
    return false;
  }

  if (out_mac != NULL) {
    memcpy(out_mac, mac, 6);
  }
  if (out_norm != NULL && norm_len >= 18) {
    snprintf(out_norm, norm_len, "%02X-%02X-%02X-%02X-%02X-%02X", mac[0],
             mac[1], mac[2], mac[3], mac[4], mac[5]);
  }
  return true;
}

void wol_init(void) {
  if (s_lock == NULL) {
    s_lock = xSemaphoreCreateMutex();
  }

  // Factory default from Kconfig (CC-28-AA-79-1F-AC).
  if (!wol_parse_mac(CONFIG_WOL_DEFAULT_MAC, s_mac_bytes, s_mac_str,
                     sizeof(s_mac_str))) {
    // Hardcoded safety fallback in case Kconfig was misconfigured.
    wol_parse_mac("CC-28-AA-79-1F-AC", s_mac_bytes, s_mac_str,
                  sizeof(s_mac_str));
  }

  const char *source = "default";
  nvs_handle_t nvs;
  if (nvs_open(WOL_NVS_NS, NVS_READONLY, &nvs) == ESP_OK) {
    char buf[24];
    size_t len = sizeof(buf);
    uint8_t parsed[6];
    char norm[18];
    if (nvs_get_str(nvs, WOL_NVS_MAC, buf, &len) == ESP_OK &&
        wol_parse_mac(buf, parsed, norm, sizeof(norm))) {
      memcpy(s_mac_bytes, parsed, 6);
      strlcpy(s_mac_str, norm, sizeof(s_mac_str));
      source = "nvs";
    }
    nvs_close(nvs);
  }

  ESP_LOGI(TAG, "WoL ready: target_mac=%s (source=%s)", s_mac_str, source);
}

esp_err_t wol_set_mac(const char *mac_str) {
  uint8_t parsed[6];
  char norm[18];
  if (!wol_parse_mac(mac_str, parsed, norm, sizeof(norm))) {
    return ESP_ERR_INVALID_ARG;
  }

  nvs_handle_t nvs;
  esp_err_t err = nvs_open(WOL_NVS_NS, NVS_READWRITE, &nvs);
  if (err != ESP_OK) {
    return err;
  }
  err = nvs_set_str(nvs, WOL_NVS_MAC, norm);
  if (err == ESP_OK) {
    err = nvs_commit(nvs);
  }
  nvs_close(nvs);

  if (err == ESP_OK) {
    lock();
    memcpy(s_mac_bytes, parsed, 6);
    strlcpy(s_mac_str, norm, sizeof(s_mac_str));
    unlock();
    ESP_LOGI(TAG, "WoL target MAC updated: %s", norm);
  }
  return err;
}

void wol_get_mac(char *buf, size_t len) {
  if (buf == NULL || len == 0) {
    return;
  }
  lock();
  strlcpy(buf, s_mac_str, len);
  unlock();
}

static void record_outcome(const char *trigger_src, bool ok,
                           const char *error) {
  lock();
  if (ok) {
    s_sent_count++;
  } else {
    s_fail_count++;
  }
  s_last_ok = ok;
  strlcpy(s_last_trigger, (trigger_src && trigger_src[0]) ? trigger_src : "api",
          sizeof(s_last_trigger));
  strlcpy(s_last_error, error ? error : "", sizeof(s_last_error));
  unlock();
}

esp_err_t wol_send(const char *mac_override, const char *trigger_src,
                   wol_result_t *out_res) {
  wol_result_t res;
  memset(&res, 0, sizeof(res));

  uint8_t target_mac[6];
  if (mac_override != NULL && mac_override[0] != '\0') {
    if (!wol_parse_mac(mac_override, target_mac, res.mac, sizeof(res.mac))) {
      strlcpy(res.error, "invalid_mac", sizeof(res.error));
      record_outcome(trigger_src, false, res.error);
      if (out_res) *out_res = res;
      ESP_LOGW(TAG, "WoL rejected invalid MAC override");
      return ESP_ERR_INVALID_ARG;
    }
  } else {
    lock();
    memcpy(target_mac, s_mac_bytes, 6);
    strlcpy(res.mac, s_mac_str, sizeof(res.mac));
    unlock();
  }

  if (!wifi_sta_up()) {
    strlcpy(res.error, "sta_offline", sizeof(res.error));
    record_outcome(trigger_src, false, res.error);
    if (out_res) *out_res = res;
    ESP_LOGW(TAG, "WoL failed: STA offline (trigger=%s)",
             trigger_src ? trigger_src : "api");
    return ESP_ERR_INVALID_STATE;
  }

  esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  esp_netif_ip_info_t ip_info;
  memset(&ip_info, 0, sizeof(ip_info));
  if (sta == NULL || esp_netif_get_ip_info(sta, &ip_info) != ESP_OK ||
      ip_info.ip.addr == 0) {
    strlcpy(res.error, "sta_no_ip", sizeof(res.error));
    record_outcome(trigger_src, false, res.error);
    if (out_res) *out_res = res;
    ESP_LOGW(TAG, "WoL failed: STA has no IP");
    return ESP_ERR_INVALID_STATE;
  }

  // Build standard 102-byte magic packet: 6x 0xFF + 16x target MAC.
  uint8_t pkt[WOL_PACKET_LEN];
  memset(pkt, 0xFF, 6);
  for (int i = 0; i < 16; i++) {
    memcpy(pkt + 6 + i * 6, target_mac, 6);
  }

  uint32_t subnet_bcast =
      (ip_info.ip.addr & ip_info.netmask.addr) | (~ip_info.netmask.addr);
  esp_ip4_addr_t bcast_addr = {.addr = subnet_bcast};
  snprintf(res.broadcast_ip, sizeof(res.broadcast_ip), IPSTR,
           IP2STR(&bcast_addr));

  int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (sock < 0) {
    snprintf(res.error, sizeof(res.error), "socket_err_%d", errno);
    record_outcome(trigger_src, false, res.error);
    if (out_res) *out_res = res;
    ESP_LOGE(TAG, "WoL socket() failed: errno=%d", errno);
    return ESP_FAIL;
  }

  int bcast_en = 1;
  if (setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &bcast_en, sizeof(bcast_en)) <
      0) {
    snprintf(res.error, sizeof(res.error), "broadcast_opt_err_%d", errno);
    close(sock);
    record_outcome(trigger_src, false, res.error);
    if (out_res) *out_res = res;
    ESP_LOGE(TAG, "WoL SO_BROADCAST failed: errno=%d", errno);
    return ESP_FAIL;
  }

  // Bind to STA local IP so lwIP routes 255.255.255.255 and subnet broadcast
  // out of the STA interface (home LAN), not the softAP interface.
  struct sockaddr_in local_addr;
  memset(&local_addr, 0, sizeof(local_addr));
  local_addr.sin_family = AF_INET;
  local_addr.sin_port = htons(0);
  local_addr.sin_addr.s_addr = ip_info.ip.addr;
  if (bind(sock, (struct sockaddr *)&local_addr, sizeof(local_addr)) < 0) {
    snprintf(res.error, sizeof(res.error), "bind_sta_err_%d", errno);
    close(sock);
    record_outcome(trigger_src, false, res.error);
    if (out_res) *out_res = res;
    ESP_LOGE(TAG, "WoL bind(STA) failed: errno=%d", errno);
    return ESP_FAIL;
  }

  uint32_t dest_ips[2];
  size_t dest_ip_cnt = 0;
  dest_ips[dest_ip_cnt++] = htonl(INADDR_BROADCAST);  // 255.255.255.255
  if (subnet_bcast != htonl(INADDR_BROADCAST) && subnet_bcast != 0) {
    dest_ips[dest_ip_cnt++] = subnet_bcast;
  }
  static const uint16_t k_ports[2] = {9, 7};

  uint8_t sent = 0;
  int last_errno = 0;
  for (int burst = 0; burst < WOL_BURST_COUNT; burst++) {
    for (size_t di = 0; di < dest_ip_cnt; di++) {
      for (size_t pi = 0; pi < 2; pi++) {
        struct sockaddr_in dst;
        memset(&dst, 0, sizeof(dst));
        dst.sin_family = AF_INET;
        dst.sin_port = htons(k_ports[pi]);
        dst.sin_addr.s_addr = dest_ips[di];
        int n = sendto(sock, pkt, sizeof(pkt), 0, (struct sockaddr *)&dst,
                       sizeof(dst));
        if (n == (int)sizeof(pkt)) {
          sent++;
        } else {
          last_errno = errno;
        }
      }
    }
    if (burst + 1 < WOL_BURST_COUNT) {
      vTaskDelay(pdMS_TO_TICKS(WOL_BURST_INTERVAL_MS));
    }
  }

  close(sock);

  res.packets_sent = sent;
  if (sent > 0) {
    res.ok = true;
    res.error[0] = '\0';
    record_outcome(trigger_src, true, "");
    ESP_LOGI(TAG,
             "WoL sent: target=%s trigger=%s bcast=%s pkts=%u (3x100ms)",
             res.mac, trigger_src ? trigger_src : "api", res.broadcast_ip,
             (unsigned)sent);
    if (out_res) *out_res = res;
    return ESP_OK;
  }

  snprintf(res.error, sizeof(res.error), "sendto_err_%d", last_errno);
  record_outcome(trigger_src, false, res.error);
  ESP_LOGE(TAG, "WoL sendto failed: target=%s errno=%d", res.mac, last_errno);
  if (out_res) *out_res = res;
  return ESP_FAIL;
}

void wol_get_status(wol_status_t *out) {
  if (out == NULL) {
    return;
  }
  memset(out, 0, sizeof(*out));
  lock();
  strlcpy(out->mac, s_mac_str, sizeof(out->mac));
  out->sent_count = s_sent_count;
  out->fail_count = s_fail_count;
  out->last_ok = s_last_ok;
  strlcpy(out->last_trigger, s_last_trigger, sizeof(out->last_trigger));
  strlcpy(out->last_error, s_last_error, sizeof(out->last_error));
  unlock();
}
