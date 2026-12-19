// Wake-on-LAN (WoL) magic packet sender and NVS-backed target MAC config.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  bool ok;
  char mac[18];           // Normalized "XX-XX-XX-XX-XX-XX"
  char broadcast_ip[16];  // STA subnet broadcast IPv4 (e.g. "192.168.31.255")
  uint8_t packets_sent;   // Total UDP packets successfully sent
  char error[48];         // Empty on success; short reason code on failure
} wol_result_t;

typedef struct {
  char mac[18];
  uint32_t sent_count;
  uint32_t fail_count;
  bool last_ok;
  char last_trigger[16];  // "none" | "cloud" | "voice"
  char last_error[48];
} wol_status_t;

// Initialize WoL module and load target MAC from NVS (falling back to
// CONFIG_WOL_DEFAULT_MAC). Must be called after nvs_flash_init().
void wol_init(void);

// Parse a MAC address string accepting '-' or ':' separators (case-insensitive).
// Rejects malformed strings, all-zero (00-00-00-00-00-00) and broadcast
// (FF-FF-FF-FF-FF-FF). If out_norm is non-NULL (norm_len >= 18), writes
// uppercase "XX-XX-XX-XX-XX-XX".
bool wol_parse_mac(const char *str, uint8_t out_mac[6], char *out_norm,
                   size_t norm_len);

// Validate and persist a new default target MAC in NVS.
esp_err_t wol_set_mac(const char *mac_str);

// Copy the currently configured target MAC ("XX-XX-XX-XX-XX-XX") into buf.
void wol_get_mac(char *buf, size_t len);

// Unified Wake-on-LAN sender shared by all triggers (cloud, local voice, etc.).
// - mac_override: optional MAC string; pass NULL or "" to use configured MAC.
// - trigger_src:  short label for logging/status (e.g. "cloud", "voice").
// - out_res:      optional detailed result output.
// Sends 3 bursts spaced ~100 ms apart to both 255.255.255.255 and the STA
// subnet broadcast address on UDP ports 9 and 7, bound to the STA interface.
esp_err_t wol_send(const char *mac_override, const char *trigger_src,
                   wol_result_t *out_res);

void wol_get_status(wol_status_t *out);

#ifdef __cplusplus
}
#endif
