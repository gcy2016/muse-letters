// HTTPS front end (setup page + status/provisioning/update endpoints).
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t ws_server_start(void);

#ifdef __cplusplus
}
#endif
