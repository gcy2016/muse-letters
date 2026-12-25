// Wi-Fi for the relay box: always-on softAP for local setup, plus a STA uplink
// that joins one of the saved networks (strongest signal first).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WIFI_MAX_SAVED 8

typedef struct {
  bool ap_up;
  bool sta_up;          // got an IP
  bool sta_connecting;  // scanning / associating / waiting for IP
  char sta_ssid[33];    // network currently in use (empty when down)
  char sta_ip[16];
  int8_t sta_rssi;
  uint8_t saved_count;
  char last_error[48];  // human readable, no secrets
} wifi_status_t;

typedef struct {
  char ssid[33];
  int8_t rssi;
  bool secure;
  bool saved;
} wifi_scan_item_t;

esp_err_t wifi_start(void);

bool wifi_ap_up(void);
bool wifi_sta_up(void);

// "192.168.4.1" by default. Returns ESP_ERR_INVALID_STATE before the AP is up.
esp_err_t wifi_get_ap_ip(char *buf, size_t len);
const char *wifi_get_ap_ssid(void);

void wifi_get_status(wifi_status_t *out);

// Adds/replaces an entry in the saved-network list and starts connecting to it
// immediately (no reboot). The password is only written to NVS; it is never
// logged or reported through the status API.
esp_err_t wifi_add_network(const char *ssid, const char *password);

// List saved SSIDs (never exposes passwords).
size_t wifi_get_saved_ssids(char ssids[][33], size_t max_n);

// Request immediate switch to a saved network by SSID.
esp_err_t wifi_connect_saved(const char *ssid);

// Scan nearby APs (skipped gracefully if currently associating).
esp_err_t wifi_scan_nearby(wifi_scan_item_t *out, size_t max_n, size_t *out_n);

// Removes every saved network. The softAP keeps running.
esp_err_t wifi_clear_networks(void);

#ifdef __cplusplus
}
#endif
