// Signed OTA update over HTTPS.
//
// A release is  <app.bin> + 256-byte trailer:
//   0   magic "CLOTA1\0\0"
//   8   uint32le format version (1)
//   12  uint32le payload length
//   16  SHA-256 of the payload (32 bytes)
//   48  uint32le signature length (DER ECDSA, <= 72)
//   52  ECDSA P-256/SHA-256 signature (DER); remainder zero
// The public key is embedded at build time (main/certs/ota-sign.pub.pem).
// Only images signed by the release key are accepted; the download itself
// runs over HTTPS verified against the public CA bundle (the server's 443
// Let's Encrypt certificate).

#include "ota_update.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cloud_client.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/pk.h"
#include "mbedtls/sha256.h"

static const char *TAG = "ota";

// One OTA at a time: two concurrent runs would write the same slot.
static volatile bool s_ota_busy;

#define TRAILER_LEN 256
#define MAX_IMAGE_BYTES (4 * 1024 * 1024 - TRAILER_LEN)

extern const char k_ota_pub_start[] asm("_binary_ota_sign_pub_pem_start");
extern const char k_ota_pub_end[] asm("_binary_ota_sign_pub_pem_end");

static uint32_t rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static int parse_semver(const char *s, int out[3]) {
  if (s == NULL) return -1;
  for (int i = 0; i < 3; i++) {
    if (!isdigit((unsigned char)*s)) return -1;
    int v = 0;
    int digits = 0;
    while (isdigit((unsigned char)*s)) {
      v = v * 10 + (*s - '0');
      if (v > 100000) return -1;
      s++;
      digits++;
    }
    if (digits == 0) return -1;
    out[i] = v;
    if (i < 2) {
      if (*s != '.') return -1;
      s++;
    }
  }
  // Tolerate a pre-release/build suffix, but not junk before it.
  if (*s != '\0' && *s != '-' && *s != '+') return -1;
  return 0;
}

bool ota_version_is_newer(const char *remote, const char *current) {
  int r[3], c[3];
  if (parse_semver(remote, r) != 0 || parse_semver(current, c) != 0) {
    return false;
  }
  for (int i = 0; i < 3; i++) {
    if (r[i] != c[i]) return r[i] > c[i];
  }
  return false;
}

static bool verify_trailer(const uint8_t *img, size_t total,
                           size_t *payload_len) {
  if (total <= TRAILER_LEN) {
    ESP_LOGE(TAG, "image too short");
    return false;
  }
  const uint8_t *t = img + total - TRAILER_LEN;
  if (memcmp(t, "CLOTA1", 6) != 0) {
    ESP_LOGE(TAG, "missing CLOTA1 signature trailer");
    return false;
  }
  if (rd32(t + 8) != 1) {
    ESP_LOGE(TAG, "unsupported trailer format %lu",
             (unsigned long)rd32(t + 8));
    return false;
  }
  uint32_t plen = rd32(t + 12);
  if (plen == 0 || plen + TRAILER_LEN != total) {
    ESP_LOGE(TAG, "payload length mismatch (%lu vs %u)", (unsigned long)plen,
             (unsigned)(total - TRAILER_LEN));
    return false;
  }
  uint32_t sig_len = rd32(t + 48);
  if (sig_len == 0 || sig_len > 72 || 52 + sig_len > TRAILER_LEN) {
    ESP_LOGE(TAG, "bad signature length %lu", (unsigned long)sig_len);
    return false;
  }

  uint8_t digest[32];
  mbedtls_sha256(img, plen, digest, 0);
  if (memcmp(digest, t + 16, sizeof(digest)) != 0) {
    ESP_LOGE(TAG, "SHA-256 mismatch");
    return false;
  }

  mbedtls_pk_context pk;
  mbedtls_pk_init(&pk);
  int rc = mbedtls_pk_parse_public_key(
      &pk, (const unsigned char *)k_ota_pub_start,
      (size_t)(k_ota_pub_end - k_ota_pub_start));
  if (rc != 0) {
    ESP_LOGE(TAG, "cannot parse embedded public key (-0x%04x)", -rc);
    mbedtls_pk_free(&pk);
    return false;
  }
  rc = mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, digest, 0, t + 52, sig_len);
  mbedtls_pk_free(&pk);
  if (rc != 0) {
    ESP_LOGE(TAG, "signature verification failed (-0x%04x)", -rc);
    return false;
  }
  *payload_len = plen;
  return true;
}

static uint8_t *download(const char *url, size_t *out_len) {
  esp_http_client_config_t cfg = {
      .url = url,
      .timeout_ms = 20000,
      .buffer_size = 4096,
      .keep_alive_enable = false,
  };
  // Firmware is served through the server's public 443 (nginx), whose
  // Let's Encrypt IP certificate chains to a public root.
  cfg.crt_bundle_attach = esp_crt_bundle_attach;

  esp_http_client_handle_t http = esp_http_client_init(&cfg);
  if (http == NULL) {
    return NULL;
  }
  // The box token is a credential: only send it to the configured relay
  // host, never to an arbitrary URL a command happened to name.
  const char *host_begin = strstr(url, "://");
  host_begin = host_begin ? host_begin + 3 : url;
  const char *host_end = host_begin;
  while (*host_end && *host_end != ':' && *host_end != '/' &&
         *host_end != '@') {
    host_end++;
  }
  size_t host_len = (size_t)(host_end - host_begin);
  if (host_len == strlen(CONFIG_RELAY_CLOUD_HOST) &&
      strncmp(host_begin, CONFIG_RELAY_CLOUD_HOST, host_len) == 0) {
    char auth[160];
    snprintf(auth, sizeof(auth), "Bearer %s", cloud_get_token());
    esp_http_client_set_header(http, "Authorization", auth);
  } else {
    ESP_LOGW(TAG, "OTA host %.*s is not the relay host; token withheld",
             (int)host_len, host_begin);
  }
  esp_http_client_set_header(http, "Accept", "application/octet-stream");

  esp_err_t err = esp_http_client_open(http, 0);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "open %s: %s", url, esp_err_to_name(err));
    esp_http_client_cleanup(http);
    return NULL;
  }
  int64_t clen = esp_http_client_fetch_headers(http);
  int status = esp_http_client_get_status_code(http);
  if (status != 200 || clen <= TRAILER_LEN || clen > MAX_IMAGE_BYTES) {
    ESP_LOGE(TAG, "HTTP %d, content-length %lld", status, (long long)clen);
    esp_http_client_close(http);
    esp_http_client_cleanup(http);
    return NULL;
  }

  uint8_t *buf = heap_caps_malloc((size_t)clen, MALLOC_CAP_SPIRAM);
  if (buf == NULL) {
    buf = malloc((size_t)clen);
  }
  if (buf == NULL) {
    ESP_LOGE(TAG, "out of memory for %lld bytes", (long long)clen);
    esp_http_client_close(http);
    esp_http_client_cleanup(http);
    return NULL;
  }

  size_t got = 0;
  while (got < (size_t)clen) {
    int n = esp_http_client_read(http, (char *)buf + got, (int)clen - (int)got);
    if (n < 0) {
      ESP_LOGE(TAG, "read failed at %u", (unsigned)got);
      free(buf);
      esp_http_client_close(http);
      esp_http_client_cleanup(http);
      return NULL;
    }
    if (n == 0) break;
    got += (size_t)n;
  }
  esp_http_client_close(http);
  esp_http_client_cleanup(http);
  if (got != (size_t)clen) {
    ESP_LOGE(TAG, "short download: %u/%lld", (unsigned)got, (long long)clen);
    free(buf);
    return NULL;
  }
  *out_len = got;
  return buf;
}

static esp_err_t do_update(const char *url, const char *want_version,
                           bool force) {
  size_t total = 0;
  uint8_t *img = download(url, &total);
  if (img == NULL) {
    return ESP_FAIL;
  }
  size_t plen = 0;
  if (!verify_trailer(img, total, &plen)) {
    free(img);
    return ESP_ERR_INVALID_CRC;
  }

  const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
  if (part == NULL || plen > part->size) {
    ESP_LOGE(TAG, "no OTA slot / image too big (%u > %u)", (unsigned)plen,
             part ? (unsigned)part->size : 0);
    free(img);
    return ESP_ERR_NO_MEM;
  }
  ESP_LOGI(TAG, "writing %u bytes to %s at 0x%lx", (unsigned)plen, part->label,
           (unsigned long)part->address);

  esp_ota_handle_t handle = 0;
  esp_err_t err = esp_ota_begin(part, plen, &handle);
  if (err != ESP_OK) {
    free(img);
    return err;
  }
  err = esp_ota_write(handle, img, plen);
  free(img);
  if (err == ESP_OK) {
    err = esp_ota_end(handle);
  }
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "OTA write/end failed: %s", esp_err_to_name(err));
    return err;
  }
  // Anti-rollback / anti-relabel: the version that counts is the one inside
  // the signed image (its app descriptor is part of the signed payload),
  // not the string the update command claimed.  A genuine but old image
  // relabelled as new fails the equality check here.
  esp_app_desc_t desc;
  if (esp_ota_get_partition_description(part, &desc) != ESP_OK) {
    ESP_LOGE(TAG, "cannot read new image descriptor");
    return ESP_FAIL;
  }
  if (strcmp(desc.version, want_version) != 0) {
    ESP_LOGE(TAG, "image version %s != commanded %s, refusing to boot it",
             desc.version, want_version);
    return ESP_ERR_INVALID_VERSION;
  }
  if (!force && !ota_version_is_newer(desc.version, ota_running_version())) {
    ESP_LOGE(TAG, "image version %s is not newer than running %s",
             desc.version, ota_running_version());
    return ESP_ERR_INVALID_VERSION;
  }
  err = esp_ota_set_boot_partition(part);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "set boot partition: %s", esp_err_to_name(err));
    return err;
  }
  ESP_LOGI(TAG, "update staged in %s", part->label);
  return ESP_OK;
}

esp_err_t ota_update_run(const char *url, const char *version, bool force) {
  if (url == NULL || version == NULL) {
    return ESP_ERR_INVALID_ARG;
  }
  if (!force && !ota_version_is_newer(version, ota_running_version())) {
    ESP_LOGW(TAG, "OTA version %s is not newer than %s", version,
             ota_running_version());
    return ESP_ERR_INVALID_ARG;
  }
  if (s_ota_busy) {
    ESP_LOGW(TAG, "OTA already in progress, refusing a second one");
    return ESP_ERR_INVALID_STATE;
  }
  s_ota_busy = true;
  ESP_LOGI(TAG, "OTA to %s from %s (force=%d)", version, url, (int)force);
  esp_err_t err = do_update(url, version, force);
  s_ota_busy = false;
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "OTA failed: %s", esp_err_to_name(err));
  }
  return err;
}

void ota_confirm_running_image(void) {
  const esp_partition_t *running = esp_ota_get_running_partition();
  esp_ota_img_states_t state;
  if (running != NULL &&
      esp_ota_get_state_partition(running, &state) == ESP_OK &&
      state == ESP_OTA_IMG_PENDING_VERIFY) {
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    ESP_LOGI(TAG, "new image confirmed valid: %s", esp_err_to_name(err));
  }
}

const char *ota_running_version(void) { return CONFIG_APP_PROJECT_VER; }
