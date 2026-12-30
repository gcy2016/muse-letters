// Voice gateway runtime configuration (NVS-backed, secrets never logged).
#include "voice_config.h"

#include <string.h>

#include "esp_log.h"
#include "nvs.h"
#include "sdkconfig.h"

static const char *TAG = "voice_cfg";

#define VOICE_NVS_NS "voice_gw"
#define VOICE_NVS_URL "url"
#define VOICE_NVS_TOKEN "token"

static char s_url[192];
static char s_active_url[192];
static char s_token[129];

static void trim_trailing_slash(char *s) {
  size_t len = strlen(s);
  while (len > 1 && s[len - 1] == '/') {
    s[--len] = '\0';
  }
}

void voice_config_init(void) {
  strlcpy(s_url, CONFIG_VOICE_GATEWAY_BASE_URL, sizeof(s_url));
  trim_trailing_slash(s_url);
  strlcpy(s_token, CONFIG_VOICE_GATEWAY_DEFAULT_TOKEN, sizeof(s_token));

  nvs_handle_t nvs;
  if (nvs_open(VOICE_NVS_NS, NVS_READONLY, &nvs) != ESP_OK) {
    return;
  }

  char buf[192];
  size_t len = sizeof(buf);
  if (nvs_get_str(nvs, VOICE_NVS_URL, buf, &len) == ESP_OK && buf[0] != '\0') {
    strlcpy(s_url, buf, sizeof(s_url));
    trim_trailing_slash(s_url);
  }

  len = sizeof(s_token);
  char tbuf[129];
  if (nvs_get_str(nvs, VOICE_NVS_TOKEN, tbuf, &len) == ESP_OK &&
      tbuf[0] != '\0') {
    strlcpy(s_token, tbuf, sizeof(s_token));
  }

  nvs_close(nvs);
  ESP_LOGI(TAG, "voice gateway url=%s token=%s", s_url,
           s_token[0] ? "set" : "unset");
}

const char *voice_config_get_url(void) {
  return s_active_url[0] ? s_active_url : s_url;
}

const char *voice_config_get_primary_url(void) { return s_url; }

void voice_config_set_active_url(const char *url) {
  if (url == NULL || url[0] == '\0') {
    s_active_url[0] = '\0';
    return;
  }
  char clean[192];
  strlcpy(clean, url, sizeof(clean));
  trim_trailing_slash(clean);
  strlcpy(s_active_url, clean, sizeof(s_active_url));
}

const char *voice_config_get_token(void) { return s_token; }

bool voice_config_has_token(void) { return s_token[0] != '\0'; }

esp_err_t voice_config_set_url(const char *url) {
  if (url == NULL || url[0] == '\0' || strlen(url) >= sizeof(s_url)) {
    return ESP_ERR_INVALID_ARG;
  }
  if (strncmp(url, "https://", 8) != 0 && strncmp(url, "http://", 7) != 0) {
    return ESP_ERR_INVALID_ARG;
  }
  nvs_handle_t nvs;
  esp_err_t err = nvs_open(VOICE_NVS_NS, NVS_READWRITE, &nvs);
  if (err != ESP_OK) {
    return err;
  }
  char clean[192];
  strlcpy(clean, url, sizeof(clean));
  trim_trailing_slash(clean);
  err = nvs_set_str(nvs, VOICE_NVS_URL, clean);
  if (err == ESP_OK) {
    err = nvs_commit(nvs);
  }
  nvs_close(nvs);
  if (err == ESP_OK) {
    strlcpy(s_url, clean, sizeof(s_url));
    ESP_LOGI(TAG, "voice gateway url updated: %s", s_url);
  }
  return err;
}

esp_err_t voice_config_set_token(const char *token) {
  if (token == NULL || token[0] == '\0' || strlen(token) >= sizeof(s_token)) {
    return ESP_ERR_INVALID_ARG;
  }
  nvs_handle_t nvs;
  esp_err_t err = nvs_open(VOICE_NVS_NS, NVS_READWRITE, &nvs);
  if (err != ESP_OK) {
    return err;
  }
  err = nvs_set_str(nvs, VOICE_NVS_TOKEN, token);
  if (err == ESP_OK) {
    err = nvs_commit(nvs);
  }
  nvs_close(nvs);
  if (err == ESP_OK) {
    strlcpy(s_token, token, sizeof(s_token));
    ESP_LOGI(TAG, "voice gateway token stored (not printed)");
  }
  return err;
}
