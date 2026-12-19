// Outbound WSS link to the relay server.
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Starts the cloud task.  It waits for a STA uplink and a provisioned token,
// then keeps a WSS connection to CONFIG_RELAY_CLOUD_HOST:PORT/box with
// exponential-backoff reconnects and an application heartbeat.
esp_err_t cloud_start(void);

bool cloud_connected(void);
bool cloud_configured(void);

// Ask the relay (over the live uplink) to push the latest firmware.
// Returns false when the uplink is down.
bool cloud_request_update(void);

// Token handling (NVS only, never logged).
esp_err_t cloud_set_token(const char *token);
bool cloud_has_token(void);
const char *cloud_get_token(void);

#ifdef __cplusplus
}
#endif
