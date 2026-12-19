// Voice gateway runtime configuration (NVS-backed, secrets never logged).
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

void voice_config_init(void);

// Returns the active base URL (e.g. "https://RELAY_HOST_PLACEHOLDER/voice-api").
const char *voice_config_get_url(void);

// Returns the active X-Voice-Token (empty string if not provisioned).
const char *voice_config_get_token(void);
bool voice_config_has_token(void);

esp_err_t voice_config_set_url(const char *url);
esp_err_t voice_config_set_token(const char *token);

#ifdef __cplusplus
}
#endif
