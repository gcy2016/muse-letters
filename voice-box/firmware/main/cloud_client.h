// Outbound WSS link to the relay server.
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Optional hook for two-step OTA confirmation dialog (unused when
// CONFIG_VOICE_OTA_CONFIRM_DIALOG is n, default direct update).
typedef void (*cloud_ota_offer_cb_t)(const char *url, const char *version, bool force);
typedef void (*cloud_update_status_cb_t)(bool up_to_date, const char *version);

esp_err_t cloud_start(void);

bool cloud_connected(void);
bool cloud_configured(void);

// Ask the relay (over the live uplink) to push the latest firmware.
bool cloud_request_update(void);

// Optional standby hook for two-step OTA confirmation.
void cloud_set_ota_offer_cb(cloud_ota_offer_cb_t cb);
void cloud_set_update_status_cb(cloud_update_status_cb_t cb);
esp_err_t cloud_confirm_pending_ota(void);
void cloud_cancel_pending_ota(void);

// Report message delivery/read receipt & miss-you event over live WSS link.
bool cloud_send_msg_ack(const char *msg_id);
bool cloud_send_msg_read(const char *msg_id);
bool cloud_send_miss_you(void);
bool cloud_send_miss_you_wait(uint32_t timeout_ms, bool *out_server_ok);

// Token handling (NVS only, never logged).
esp_err_t cloud_set_token(const char *token);
bool cloud_has_token(void);
const char *cloud_get_token(void);

#ifdef __cplusplus
}
#endif
