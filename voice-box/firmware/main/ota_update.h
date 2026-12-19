// Signed OTA update over HTTPS (A/B partitions).
#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Downloads `url`, verifies the CLOTA1 trailer (SHA-256 + ECDSA P-256
// signature made with the release key), writes the payload to the inactive
// OTA slot and stages it for the next boot.  Does not reboot; the caller
// reports the result first.  Refuses a version that is not newer than the
// running one unless `force` is true.
esp_err_t ota_update_run(const char *url, const char *version, bool force);

// Called a few seconds after a normal boot.  No-op unless the running image
// is still ESP_OTA_IMG_PENDING_VERIFY.
void ota_confirm_running_image(void);

const char *ota_running_version(void);

// True when `remote` is a valid semantic version strictly newer than
// `current`.  Malformed input is never "newer".
bool ota_version_is_newer(const char *remote, const char *current);

#ifdef __cplusplus
}
#endif
