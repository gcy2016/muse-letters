// Outbound WSS link to the relay server.
//
// Wire protocol (one WebSocket text frame per message):
//   box -> server : JSON control objects {"type":"hello"|"status"|"hb"|
//                   "ota_result"|"check_update"}.
//   server -> box : {"cmd":"update",...}, {"type":"hb"} and
//                   {"type":"hb_ack"}.
// The base firmware carries no payload channel: non-JSON messages are
// ignored and counted. Feature firmware built on this tree hooks its own
// payload handler into handle_text(). No arbitrary command execution is
// exposed; only the OTA update object is accepted.
//
// TLS uses the embedded relay CA (main/certs/relay-ca.pem); the server
// certificate must chain to that CA and match the configured host.  Each box
// authenticates with its own bearer token stored in NVS.

#include "cloud_client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_crt_bundle.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "audio_hal.h"
#include "box_sync.h"
#include "nvs.h"
#include "ota_update.h"
#include "voice_app.h"
#include "wifi_ap.h"
#include "wol.h"
#include "music_player.h"

static const char *TAG = "cloud";

#define CLOUD_NVS_NS "relay_cloud"
#define CLOUD_NVS_TOKEN "token"
#define TX_QUEUE_LEN 16
#define RX_LINE_MAX 1024
#define HB_INTERVAL_MS 20000
#define RX_TIMEOUT_MS 75000
#define STATUS_INTERVAL_MS 30000
#define MIC_DUMP_TOTAL_SAMPLES (AUDIO_MIC_SAMPLE_RATE * 2)
// Relay /box WebSocket enforces max_msg_size=4096. 1280 int16 samples =
// 2560 bytes -> 3416 chars base64 -> ~3500 bytes JSON (<=3570 bytes even with
// max 40-char escaped id), giving >520 bytes headroom under 4096 and 25 exact
// chunks for 32000 samples.
#define MIC_DUMP_CHUNK_SAMPLES 1280
#define MIC_DUMP_CAPTURE_TIMEOUT_MS 10000
#define MIC_DUMP_INTER_FRAME_MS 30


typedef struct {
  uint16_t len;
  char data[CONFIG_RELAY_MAX_LINE_LEN + 2];
} cloud_msg_t;

typedef struct {
  char url[256];
  char version[24];
  bool force;
} ota_job_t;

typedef struct {
  char id[41];
  char mac[24];
  bool beep;
} wol_job_t;

typedef struct {
  char id[41];
} mic_dump_job_t;

static QueueHandle_t s_txq;
static SemaphoreHandle_t s_ws_mutex;
static esp_websocket_client_handle_t s_client;
static volatile bool s_connected;
static volatile bool s_mic_dump_running;
static volatile int64_t s_last_rx_ms;
static volatile uint32_t s_rx_unknown;
static volatile uint32_t s_tx_dropped;
static char s_token[129];
static char s_box_id[24];
static portMUX_TYPE s_ota_mux = portMUX_INITIALIZER_UNLOCKED;
static cloud_ota_offer_cb_t s_ota_offer_cb;
static cloud_update_status_cb_t s_update_status_cb;
static ota_job_t s_pending_ota;
static bool s_has_pending_ota;
static SemaphoreHandle_t s_miss_mutex;
static SemaphoreHandle_t s_miss_sem;
static char s_miss_pending_id[40];
static volatile bool s_miss_ack_ok;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

esp_err_t cloud_set_token(const char *token) {
  if (token == NULL || token[0] == '\0' || strlen(token) > 128) {
    return ESP_ERR_INVALID_ARG;
  }
  nvs_handle_t nvs;
  esp_err_t err = nvs_open(CLOUD_NVS_NS, NVS_READWRITE, &nvs);
  if (err != ESP_OK) {
    return err;
  }
  err = nvs_set_str(nvs, CLOUD_NVS_TOKEN, token);
  if (err == ESP_OK) {
    err = nvs_commit(nvs);
  }
  nvs_close(nvs);
  if (err == ESP_OK) {
    strlcpy(s_token, token, sizeof(s_token));
    ESP_LOGI(TAG, "box token stored (not printed)");
  }
  return err;
}

bool cloud_has_token(void) { return s_token[0] != '\0'; }
bool cloud_configured(void) { return cloud_has_token(); }
bool cloud_connected(void) { return s_connected; }
const char *cloud_get_token(void) { return s_token; }

static void load_token(void) {
  nvs_handle_t nvs;
  if (nvs_open(CLOUD_NVS_NS, NVS_READONLY, &nvs) != ESP_OK) {
    return;
  }
  size_t len = sizeof(s_token);
  if (nvs_get_str(nvs, CLOUD_NVS_TOKEN, s_token, &len) != ESP_OK) {
    s_token[0] = '\0';
  }
  nvs_close(nvs);
}

static void make_box_id(void) {
  uint8_t mac[6] = {0};
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  snprintf(s_box_id, sizeof(s_box_id), "box-%02x%02x%02x%02x%02x%02x", mac[0],
           mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static bool send_text(const char *text, size_t len) {
  if (!s_connected || text == NULL || len == 0) {
    return false;
  }
  if (s_ws_mutex != NULL &&
      xSemaphoreTake(s_ws_mutex, pdMS_TO_TICKS(5000)) != pdTRUE) {
    return false;
  }
  bool ok = false;
  if (s_client != NULL && s_connected) {
    int n = esp_websocket_client_send_text(s_client, text, (int)len,
                                           pdMS_TO_TICKS(5000));
    ok = (n >= 0);
  }
  if (s_ws_mutex != NULL) {
    xSemaphoreGive(s_ws_mutex);
  }
  return ok;
}

static bool enqueue_text(const char *text, size_t len) {
  if (s_txq == NULL || !s_connected || text == NULL || len == 0 ||
      len > CONFIG_RELAY_MAX_LINE_LEN) {
    return false;
  }
  cloud_msg_t m;
  m.len = (uint16_t)len;
  memcpy(m.data, text, len);
  m.data[len] = '\0';
  if (xQueueSend(s_txq, &m, pdMS_TO_TICKS(100)) != pdTRUE) {
    s_tx_dropped++;
    return false;
  }
  return true;
}

bool cloud_request_update(void) {
  // Ask the relay to push the latest firmware back over the existing
  // uplink; the normal pushed-update path takes it from there.
  static const char k_check[] = "{\"type\":\"check_update\"}";
  return send_text(k_check, sizeof(k_check) - 1);
}

bool cloud_send_msg_ack(const char *msg_id) {
  if (msg_id == NULL || msg_id[0] == '\0' || !s_connected) {
    return false;
  }
  cJSON *root = cJSON_CreateObject();
  if (root == NULL) return false;
  cJSON_AddStringToObject(root, "type", "msg_ack");
  cJSON_AddStringToObject(root, "id", msg_id);
  char *msg = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (msg == NULL) return false;
  bool ok = enqueue_text(msg, strlen(msg));
  free(msg);
  return ok;
}

bool cloud_send_msg_read(const char *msg_id) {
  if (msg_id == NULL || msg_id[0] == '\0' || !s_connected) {
    return false;
  }
  cJSON *root = cJSON_CreateObject();
  if (root == NULL) return false;
  cJSON_AddStringToObject(root, "type", "msg_read");
  cJSON_AddStringToObject(root, "id", msg_id);
  char *msg = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (msg == NULL) return false;
  bool ok = enqueue_text(msg, strlen(msg));
  free(msg);
  return ok;
}

bool cloud_send_miss_you(void) {
  if (!s_connected) return false;
  cJSON *root = cJSON_CreateObject();
  if (root == NULL) return false;
  cJSON_AddStringToObject(root, "type", "miss_you");
  cJSON_AddStringToObject(root, "box", s_box_id);
  char *msg = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (msg == NULL) return false;
  bool ok = enqueue_text(msg, strlen(msg));
  free(msg);
  return ok;
}

bool cloud_send_miss_you_wait(uint32_t timeout_ms, bool *out_server_ok) {
  if (out_server_ok != NULL) *out_server_ok = false;
  if (!s_connected || s_miss_mutex == NULL || s_miss_sem == NULL) {
    return false;
  }
  if (xSemaphoreTake(s_miss_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
    return false;
  }
  char req_id[40];
  snprintf(req_id, sizeof(req_id), "my-%lld", (long long)now_ms());
  (void)xSemaphoreTake(s_miss_sem, 0);  // drain any stale signal
  portENTER_CRITICAL(&s_ota_mux);
  strlcpy(s_miss_pending_id, req_id, sizeof(s_miss_pending_id));
  s_miss_ack_ok = false;
  portEXIT_CRITICAL(&s_ota_mux);

  cJSON *root = cJSON_CreateObject();
  if (root == NULL) {
    xSemaphoreGive(s_miss_mutex);
    return false;
  }
  cJSON_AddStringToObject(root, "type", "miss_you");
  cJSON_AddStringToObject(root, "id", req_id);
  cJSON_AddStringToObject(root, "box", s_box_id);
  char *msg = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (msg == NULL) {
    xSemaphoreGive(s_miss_mutex);
    return false;
  }
  bool sent = send_text(msg, strlen(msg));
  free(msg);
  if (!sent) {
    portENTER_CRITICAL(&s_ota_mux);
    s_miss_pending_id[0] = '\0';
    portEXIT_CRITICAL(&s_ota_mux);
    xSemaphoreGive(s_miss_mutex);
    return false;
  }

  bool got = (xSemaphoreTake(s_miss_sem, pdMS_TO_TICKS(timeout_ms)) == pdTRUE);
  bool server_ok = false;
  portENTER_CRITICAL(&s_ota_mux);
  server_ok = s_miss_ack_ok;
  s_miss_pending_id[0] = '\0';
  portEXIT_CRITICAL(&s_ota_mux);
  xSemaphoreGive(s_miss_mutex);

  if (out_server_ok != NULL) *out_server_ok = (got && server_ok);
  return got;
}

void cloud_set_ota_offer_cb(cloud_ota_offer_cb_t cb) {
  portENTER_CRITICAL(&s_ota_mux);
  s_ota_offer_cb = cb;
  portEXIT_CRITICAL(&s_ota_mux);
}

void cloud_set_update_status_cb(cloud_update_status_cb_t cb) {
  portENTER_CRITICAL(&s_ota_mux);
  s_update_status_cb = cb;
  portEXIT_CRITICAL(&s_ota_mux);
}

static void send_ota_result(bool ok, const char *version, const char *error,
                            const char *state);
static void ota_task(void *arg);

esp_err_t cloud_confirm_pending_ota(void) {
  ota_job_t pending;
  bool have = false;
  portENTER_CRITICAL(&s_ota_mux);
  if (s_has_pending_ota) {
    pending = s_pending_ota;
    s_has_pending_ota = false;
    have = true;
  }
  portEXIT_CRITICAL(&s_ota_mux);
  if (!have) return ESP_ERR_NOT_FOUND;

  ota_job_t *job = calloc(1, sizeof(*job));
  if (job == NULL) {
    send_ota_result(false, pending.version, "out of memory", "rejected");
    return ESP_ERR_NO_MEM;
  }
  *job = pending;
  send_ota_result(true, job->version, "", "downloading");
  if (xTaskCreate(ota_task, "ota", 8192, job, 5, NULL) != pdPASS) {
    free(job);
    send_ota_result(false, pending.version, "task create failed", "rejected");
    return ESP_ERR_NO_MEM;
  }
  return ESP_OK;
}

void cloud_cancel_pending_ota(void) {
  char ver[24] = "";
  bool had = false;
  portENTER_CRITICAL(&s_ota_mux);
  if (s_has_pending_ota) {
    strlcpy(ver, s_pending_ota.version, sizeof(ver));
    s_has_pending_ota = false;
    memset(&s_pending_ota, 0, sizeof(s_pending_ota));
    had = true;
  }
  portEXIT_CRITICAL(&s_ota_mux);
  if (had) {
    send_ota_result(false, ver, "user cancelled", "cancelled");
  }
}

static void json_escape_str(const char *src, char *dst, size_t dst_size);

static void send_json_status(void) {
  wifi_status_t w;
  wifi_get_status(&w);
  voice_status_t v;
  voice_app_get_status(&v);
  audio_diag_t a;
  audio_hal_get_diag(&a);
  char wol_mac[18];
  wol_get_mac(wol_mac, sizeof(wol_mac));
  char esc_ssid[68];
  char esc_merr[256];
  json_escape_str(w.sta_ssid, esc_ssid, sizeof(esc_ssid));
  json_escape_str(music_last_error(), esc_merr, sizeof(esc_merr));
  char body[1024];
  int n = snprintf(
      body, sizeof(body),
      "{\"type\":\"status\",\"fw\":\"%s\",\"uptime_s\":%lu,"
      "\"sta\":{\"ssid\":\"%s\",\"ip\":\"%s\",\"rssi\":%d,\"saved\":%u},"
      "\"wol_mac\":\"%s\",\"tx_dropped\":%lu,\"heap\":%lu,"
      "\"voice\":{\"state\":\"%s\",\"sr_ready\":%s,\"init_step\":\"%s\","
      "\"init_err\":%d,\"wake\":%lu,\"turn\":%lu},"
      "\"audio\":{\"mic_err\":%d,\"spk_err\":%d,\"mic_ok\":%lu,"
      "\"mic_fail\":%lu,\"mic_peak\":%ld,\"spk_ok\":%lu,\"spk_fail\":%lu},"
      "\"music\":{\"playing\":%s,\"dl\":%lu,\"tot\":%lu,\"err\":\"%s\"}}",
      ota_running_version(), (unsigned long)(now_ms() / 1000), esc_ssid,
      w.sta_ip, w.sta_rssi, (unsigned)w.saved_count, wol_mac,
      (unsigned long)s_tx_dropped, (unsigned long)esp_get_free_heap_size(),
      voice_state_name(v.state), v.sr_ready ? "true" : "false",
      v.init_step ? v.init_step : "", (int)v.init_err,
      (unsigned long)v.wake_count, (unsigned long)v.turn_count,
      (int)a.mic_init_err, (int)a.spk_init_err, (unsigned long)a.mic_ok_cnt,
      (unsigned long)a.mic_err_cnt, (long)a.mic_peak_abs,
      (unsigned long)a.spk_ok_cnt, (unsigned long)a.spk_err_cnt,
      music_is_playing() ? "true" : "false",
      (unsigned long)music_downloaded_bytes(),
      (unsigned long)music_total_bytes(), esc_merr);
  if (n > 0 && (size_t)n < sizeof(body)) {
    send_text(body, (size_t)n);
  }
}

static const char *json_field(const char *body, const char *key, char *out,
                              size_t out_len) {
  char pat[40];
  snprintf(pat, sizeof(pat), "\"%s\"", key);
  const char *p = strstr(body, pat);
  if (p == NULL) {
    return NULL;
  }
  p += strlen(pat);
  while (*p == ' ' || *p == '\t') p++;
  if (*p++ != ':') return NULL;
  while (*p == ' ' || *p == '\t') p++;
  if (*p++ != '"') return NULL;
  size_t i = 0;
  while (*p && *p != '"' && i + 1 < out_len) {
    if (*p == '\\' && p[1]) p++;
    out[i++] = *p++;
  }
  out[i] = '\0';
  return out;
}

static void send_ota_result(bool ok, const char *version, const char *error,
                            const char *state) {
  char msg[200];
  int n = snprintf(msg, sizeof(msg),
                   "{\"type\":\"ota_result\",\"ok\":%s,\"version\":\"%s\","
                   "\"state\":\"%s\",\"error\":\"%s\"}",
                   ok ? "true" : "false", version ? version : "",
                   state ? state : "", error ? error : "");
  if (n > 0 && (size_t)n < sizeof(msg)) send_text(msg, (size_t)n);
}

static void ota_task(void *arg) {
  ota_job_t *job = (ota_job_t *)arg;
  ESP_LOGI(TAG, "OTA start: %s -> %s (force=%d)", job->version, job->url,
           (int)job->force);
  esp_err_t err = ota_update_run(job->url, job->version, job->force);
  if (err == ESP_OK) {
    send_ota_result(true, job->version, "", "rebooting");
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
  }
  ESP_LOGE(TAG, "OTA failed: %s", esp_err_to_name(err));
  send_ota_result(false, job->version, esp_err_to_name(err), "failed");
  free(job);
  vTaskDelete(NULL);
}

static void send_wol_result(const char *id, const wol_result_t *r) {
  cJSON *root = cJSON_CreateObject();
  if (root == NULL) {
    return;
  }
  cJSON_AddStringToObject(root, "type", "wol_result");
  cJSON_AddBoolToObject(root, "ok", r ? r->ok : false);
  cJSON_AddStringToObject(root, "id", (id != NULL) ? id : "");
  cJSON_AddStringToObject(root, "mac", (r != NULL) ? r->mac : "");
  cJSON_AddStringToObject(root, "broadcast",
                          (r != NULL) ? r->broadcast_ip : "");
  cJSON_AddNumberToObject(root, "packets", (r != NULL) ? r->packets_sent : 0);
  cJSON_AddStringToObject(root, "error", (r != NULL) ? r->error : "internal");
  char *msg = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (msg != NULL) {
    enqueue_text(msg, strlen(msg));
    free(msg);
  }
}

static void wol_worker_task(void *arg) {
  wol_job_t *job = (wol_job_t *)arg;
  wol_result_t res;
  wol_send(job->mac[0] ? job->mac : NULL, "cloud", &res);
  send_wol_result(job->id, &res);
  if (job->beep) {
    voice_app_notify_wol_tone(res.ok);
  }
  free(job);
  vTaskDelete(NULL);
}

static void json_escape_str(const char *src, char *dst, size_t dst_size) {
  if (dst_size == 0) return;
  size_t j = 0;
  for (size_t i = 0; src != NULL && src[i] != '\0' && j + 2 < dst_size; i++) {
    unsigned char c = (unsigned char)src[i];
    if (c == '"' || c == '\\') {
      dst[j++] = '\\';
      dst[j++] = (char)c;
    } else if (c >= 0x20) {
      dst[j++] = (char)c;
    }
  }
  dst[j] = '\0';
}

static void send_mic_dump_error(const char *id, const char *err_str) {
  char esc_id[84];
  json_escape_str((id != NULL && id[0] != '\0') ? id : "dump", esc_id,
                  sizeof(esc_id));
  char msg[240];
  int n = snprintf(msg, sizeof(msg),
                   "{\"type\":\"mic_dump\",\"id\":\"%s\",\"seq\":0,"
                   "\"count\":0,\"sr\":%d,\"error\":\"%s\"}",
                   esc_id, AUDIO_MIC_SAMPLE_RATE,
                   err_str ? err_str : "internal");
  if (n > 0 && (size_t)n < sizeof(msg)) {
    if (!send_text(msg, (size_t)n)) {
      s_tx_dropped++;
    }
  }
}

static void mic_dump_worker_task(void *arg) {
  mic_dump_job_t *job = (mic_dump_job_t *)arg;
  const char *tag_id = (job->id[0] != '\0') ? job->id : "dump";
  char esc_id[84];
  json_escape_str(tag_id, esc_id, sizeof(esc_id));

  ESP_LOGI(TAG, "mic_dump start: id=%s target=%u samples (%d Hz)", tag_id,
           (unsigned)MIC_DUMP_TOTAL_SAMPLES, AUDIO_MIC_SAMPLE_RATE);

  int16_t *pcm_buf = heap_caps_malloc(
      MIC_DUMP_TOTAL_SAMPLES * sizeof(int16_t),
      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (pcm_buf == NULL) {
    pcm_buf = malloc(MIC_DUMP_TOTAL_SAMPLES * sizeof(int16_t));
  }
  if (pcm_buf == NULL) {
    ESP_LOGE(TAG, "mic_dump OOM allocating PCM buffer");
    send_mic_dump_error(tag_id, "out_of_memory");
    goto cleanup;
  }

  mic_dump_stats_t stats = {0};
  esp_err_t err = voice_app_capture_mic_dump(pcm_buf, MIC_DUMP_TOTAL_SAMPLES,
                                             &stats,
                                             MIC_DUMP_CAPTURE_TIMEOUT_MS);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "mic_dump capture failed: %s (got %lu samples)",
             esp_err_to_name(err), (unsigned long)stats.sample_count);
    send_mic_dump_error(tag_id, esp_err_to_name(err));
    goto cleanup;
  }

  ESP_LOGI(TAG,
           "mic_dump captured %lu samples: i16=[%d..%d] zero=%lu clip=%lu "
           "raw=[%ld..%ld] zero=%lu (shift=%ld)",
           (unsigned long)stats.sample_count, (int)stats.i16_min,
           (int)stats.i16_max, (unsigned long)stats.i16_zero_cnt,
           (unsigned long)stats.i16_clip_cnt, (long)stats.raw_min,
           (long)stats.raw_max, (unsigned long)stats.raw_zero_cnt,
           (long)stats.gain_shift);

  const size_t total = stats.sample_count;
  const size_t count =
      (total + MIC_DUMP_CHUNK_SAMPLES - 1) / MIC_DUMP_CHUNK_SAMPLES;

  // Step 1 (double insurance): send compact ack + stats frame (seq=-1, <512 B)
  // directly over the proven normal send_text() path before any PCM chunks.
  char ack_buf[512];
  int ack_n = snprintf(
      ack_buf, sizeof(ack_buf),
      "{\"type\":\"mic_dump\",\"id\":\"%s\",\"seq\":-1,\"count\":%u,"
      "\"sr\":%d,\"stats\":{\"samples\":%lu,\"gain_shift\":%ld,"
      "\"i16_min\":%d,\"i16_max\":%d,\"i16_zero\":%lu,\"i16_clip\":%lu,"
      "\"raw_min\":%ld,\"raw_max\":%ld,\"raw_zero\":%lu}}",
      esc_id, (unsigned)count, AUDIO_MIC_SAMPLE_RATE,
      (unsigned long)stats.sample_count, (long)stats.gain_shift,
      (int)stats.i16_min, (int)stats.i16_max,
      (unsigned long)stats.i16_zero_cnt, (unsigned long)stats.i16_clip_cnt,
      (long)stats.raw_min, (long)stats.raw_max,
      (unsigned long)stats.raw_zero_cnt);
  if (ack_n <= 0 || (size_t)ack_n >= sizeof(ack_buf) ||
      !send_text(ack_buf, (size_t)ack_n)) {
    ESP_LOGW(TAG, "mic_dump ack send failed (id=%s len=%d)", tag_id, ack_n);
    s_tx_dropped++;
    goto cleanup;
  }
  vTaskDelay(pdMS_TO_TICKS(MIC_DUMP_INTER_FRAME_MS));

  // Step 2: stream PCM chunks (each <= 3.6 KB JSON, well below relay's 4096 B
  // WebSocket max_msg_size) directly via the same send_text() path.
  const size_t max_chunk_bytes = MIC_DUMP_CHUNK_SAMPLES * sizeof(int16_t);
  const size_t b64_cap = ((max_chunk_bytes + 2) / 3) * 4 + 4;
  const size_t json_cap = b64_cap + 256;
  char *b64_buf = heap_caps_malloc(b64_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (b64_buf == NULL) {
    b64_buf = malloc(b64_cap);
  }
  char *json_buf =
      heap_caps_malloc(json_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (json_buf == NULL) {
    json_buf = malloc(json_cap);
  }
  if (b64_buf == NULL || json_buf == NULL) {
    ESP_LOGE(TAG, "mic_dump OOM allocating encode buffers");
    free(b64_buf);
    free(json_buf);
    send_mic_dump_error(tag_id, "out_of_memory");
    goto cleanup;
  }

  size_t sent_chunks = 0;
  for (size_t seq = 0; seq < count; seq++) {
    if (!s_connected) {
      ESP_LOGW(TAG, "mic_dump aborted: cloud disconnected at seq %u/%u",
               (unsigned)seq, (unsigned)count);
      break;
    }
    size_t offset = seq * MIC_DUMP_CHUNK_SAMPLES;
    size_t n_samp = total - offset;
    if (n_samp > MIC_DUMP_CHUNK_SAMPLES) n_samp = MIC_DUMP_CHUNK_SAMPLES;
    size_t b64_len = 0;
    int rc = mbedtls_base64_encode(
        (unsigned char *)b64_buf, b64_cap, &b64_len,
        (const unsigned char *)(pcm_buf + offset), n_samp * sizeof(int16_t));
    if (rc != 0) {
      ESP_LOGE(TAG, "mic_dump base64 encode failed (%d)", rc);
      break;
    }
    b64_buf[b64_len] = '\0';

    int n = snprintf(
        json_buf, json_cap,
        "{\"type\":\"mic_dump\",\"id\":\"%s\",\"seq\":%u,\"count\":%u,"
        "\"sr\":%d,\"data\":\"%s\"}",
        esc_id, (unsigned)seq, (unsigned)count, AUDIO_MIC_SAMPLE_RATE,
        b64_buf);
    if (n <= 0 || (size_t)n >= json_cap || !send_text(json_buf, (size_t)n)) {
      ESP_LOGW(TAG, "mic_dump send failed at seq %u/%u (len=%d)",
               (unsigned)seq, (unsigned)count, n);
      s_tx_dropped++;
      break;
    }
    sent_chunks++;
    vTaskDelay(pdMS_TO_TICKS(MIC_DUMP_INTER_FRAME_MS));
  }

  free(json_buf);
  free(b64_buf);
  ESP_LOGI(TAG, "mic_dump done: id=%s (%u/%u chunks sent)", tag_id,
           (unsigned)sent_chunks, (unsigned)count);

cleanup:
  free(pcm_buf);
  free(job);
  s_mic_dump_running = false;
  vTaskDelete(NULL);
}


static void send_play_result(const char *type, const char *id, bool ok,
                             const char *error) {
  cJSON *root = cJSON_CreateObject();
  if (root == NULL) {
    return;
  }
  cJSON_AddStringToObject(root, "type", type);
  cJSON_AddBoolToObject(root, "ok", ok);
  cJSON_AddStringToObject(root, "id", (id != NULL) ? id : "");
  cJSON_AddStringToObject(root, "error", (error != NULL) ? error : "");
  char *msg = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (msg != NULL) {
    enqueue_text(msg, strlen(msg));
    free(msg);
  }
}

static void handle_text(const char *data, size_t len) {
  if (len == 0) {
    return;
  }
  if (data[0] == '{') {
    if (len >= RX_LINE_MAX) {
      s_rx_unknown++;
      return;
    }
    char body[RX_LINE_MAX + 1];
    memcpy(body, data, len);
    body[len] = '\0';

    if (strstr(body, "\"cmd\":\"update\"") != NULL ||
        strstr(body, "\"cmd\": \"update\"") != NULL) {
      char url[256], ver[24];
      bool force = strstr(body, "\"force\":true") != NULL ||
                   strstr(body, "\"force\": true") != NULL;
      if (json_field(body, "url", url, sizeof(url)) != NULL &&
          json_field(body, "version", ver, sizeof(ver)) != NULL) {
        if (strncmp(url, "https://", 8) != 0) {
          ESP_LOGW(TAG, "refusing non-HTTPS OTA URL");
          send_ota_result(false, ver, "url must be https", "rejected");
          return;
        }
        if (!force && !ota_version_is_newer(ver, ota_running_version())) {
          ESP_LOGW(TAG, "refusing OTA %s <= running %s", ver,
                   ota_running_version());
          send_ota_result(false, ver, "not newer", "rejected");
          return;
        }
        ota_job_t *job = calloc(1, sizeof(*job));
        if (job == NULL) {
          send_ota_result(false, ver, "out of memory", "rejected");
          return;
        }
        strlcpy(job->url, url, sizeof(job->url));
        strlcpy(job->version, ver, sizeof(job->version));
        job->force = force;
#if CONFIG_VOICE_OTA_CONFIRM_DIALOG
        cloud_ota_offer_cb_t cb = NULL;
        portENTER_CRITICAL(&s_ota_mux);
        cb = s_ota_offer_cb;
        if (cb != NULL) {
          s_pending_ota = *job;
          s_has_pending_ota = true;
        }
        portEXIT_CRITICAL(&s_ota_mux);
        if (cb != NULL) {
          free(job);
          send_ota_result(true, ver, "", "awaiting_confirm");
          cb(url, ver, force);
          return;
        }
#endif
        send_ota_result(true, ver, "", "downloading");
        if (xTaskCreate(ota_task, "ota", 8192, job, 5, NULL) != pdPASS) {
          free(job);
          ESP_LOGE(TAG, "cannot start OTA task");
          send_ota_result(false, ver, "task create failed", "rejected");
        }
      }
      return;
    }
    if (strstr(body, "\"cmd\":\"wol\"") != NULL ||
        strstr(body, "\"cmd\": \"wol\"") != NULL) {
      cJSON *root = cJSON_Parse(body);
      if (root != NULL) {
        const cJSON *cmd = cJSON_GetObjectItemCaseSensitive(root, "cmd");
        if (cJSON_IsString(cmd) && cmd->valuestring != NULL &&
            strcmp(cmd->valuestring, "wol") == 0) {
          wol_job_t *job = calloc(1, sizeof(*job));
          const cJSON *jid = cJSON_GetObjectItemCaseSensitive(root, "id");
          const cJSON *jmac = cJSON_GetObjectItemCaseSensitive(root, "mac");
          const cJSON *jbeep = cJSON_GetObjectItemCaseSensitive(root, "beep");
          if (job == NULL) {
            wol_result_t err_res = {.ok = false, .error = "out_of_memory"};
            send_wol_result(
                (cJSON_IsString(jid) && jid->valuestring) ? jid->valuestring
                                                          : "",
                &err_res);
            cJSON_Delete(root);
            return;
          }
          if (cJSON_IsString(jid) && jid->valuestring != NULL) {
            strlcpy(job->id, jid->valuestring, sizeof(job->id));
          }
          if (cJSON_IsString(jmac) && jmac->valuestring != NULL) {
            strlcpy(job->mac, jmac->valuestring, sizeof(job->mac));
          }
          job->beep = cJSON_IsBool(jbeep) ? cJSON_IsTrue(jbeep) : true;
          if (xTaskCreate(wol_worker_task, "wol", 4096, job, 5, NULL) !=
              pdPASS) {
            wol_result_t err_res = {.ok = false,
                                    .error = "task_create_failed"};
            send_wol_result(job->id, &err_res);
            free(job);
          }
          cJSON_Delete(root);
          return;
        }
        cJSON_Delete(root);
      }
      return;
    }
    if (strstr(body, "\"cmd\":\"play\"") != NULL ||
        strstr(body, "\"cmd\": \"play\"") != NULL ||
        strstr(body, "\"cmd\":\"stop\"") != NULL ||
        strstr(body, "\"cmd\": \"stop\"") != NULL) {
      cJSON *root = cJSON_Parse(body);
      if (root != NULL) {
        const cJSON *cmd = cJSON_GetObjectItemCaseSensitive(root, "cmd");
        const cJSON *jid = cJSON_GetObjectItemCaseSensitive(root, "id");
        const char *id =
            (cJSON_IsString(jid) && jid->valuestring) ? jid->valuestring : "";
        if (cJSON_IsString(cmd) && cmd->valuestring != NULL &&
            strcmp(cmd->valuestring, "play") == 0) {
          const cJSON *jurl = cJSON_GetObjectItemCaseSensitive(root, "url");
          const cJSON *jtitle = cJSON_GetObjectItemCaseSensitive(root, "title");
          const cJSON *jartist =
              cJSON_GetObjectItemCaseSensitive(root, "artist");
          const cJSON *jdur = cJSON_GetObjectItemCaseSensitive(root, "dur");
          if (cJSON_IsString(jurl) && jurl->valuestring != NULL &&
              (strncmp(jurl->valuestring, "https://", 8) == 0 ||
               strncmp(jurl->valuestring, "http://", 7) == 0)) {
            const char *title = (cJSON_IsString(jtitle) && jtitle->valuestring)
                                    ? jtitle->valuestring
                                    : NULL;
            const char *artist =
                (cJSON_IsString(jartist) && jartist->valuestring)
                    ? jartist->valuestring
                    : NULL;
            uint32_t dur = (cJSON_IsNumber(jdur) && jdur->valueint > 0)
                               ? (uint32_t)jdur->valueint
                               : 0;
            esp_err_t err =
                music_play_track(jurl->valuestring, title, artist, dur);
            send_play_result("play_result", id, err == ESP_OK,
                             err == ESP_OK ? "" : esp_err_to_name(err));
          } else {
            send_play_result("play_result", id, false, "bad url");
          }
        } else if (cJSON_IsString(cmd) && cmd->valuestring != NULL &&
                   strcmp(cmd->valuestring, "stop") == 0) {
          music_stop();
          send_play_result("stop_result", id, true, "");
        }
        cJSON_Delete(root);
      }
      return;
    }
    if (strstr(body, "\"cmd\":\"mic_dump\"") != NULL ||
        strstr(body, "\"cmd\": \"mic_dump\"") != NULL) {
      cJSON *root = cJSON_Parse(body);
      if (root != NULL) {
        const cJSON *cmd = cJSON_GetObjectItemCaseSensitive(root, "cmd");
        if (cJSON_IsString(cmd) && cmd->valuestring != NULL &&
            strcmp(cmd->valuestring, "mic_dump") == 0) {
          const cJSON *jid = cJSON_GetObjectItemCaseSensitive(root, "id");
          const char *tag_id =
              (cJSON_IsString(jid) && jid->valuestring != NULL &&
               jid->valuestring[0] != '\0')
                  ? jid->valuestring
                  : "dump";
          if (s_mic_dump_running) {
            ESP_LOGW(TAG, "mic_dump already running, rejecting id=%s", tag_id);
            send_mic_dump_error(tag_id, "busy");
            cJSON_Delete(root);
            return;
          }
          mic_dump_job_t *job = calloc(1, sizeof(*job));
          if (job == NULL) {
            send_mic_dump_error(tag_id, "out_of_memory");
            cJSON_Delete(root);
            return;
          }
          strlcpy(job->id, tag_id, sizeof(job->id));
          s_mic_dump_running = true;
          if (xTaskCreate(mic_dump_worker_task, "mic_dump", 6144, job, 4,
                          NULL) != pdPASS) {
            s_mic_dump_running = false;
            send_mic_dump_error(job->id, "task_create_failed");
            free(job);
          }
          cJSON_Delete(root);
          return;
        }
        cJSON_Delete(root);
      }
      return;
    }
    if (strstr(body, "\"type\":\"msg\"") != NULL ||
        strstr(body, "\"type\": \"msg\"") != NULL) {
      cJSON *root = cJSON_Parse(body);
      if (root != NULL) {
        const cJSON *jtype = cJSON_GetObjectItemCaseSensitive(root, "type");
        if (cJSON_IsString(jtype) && jtype->valuestring != NULL &&
            strcmp(jtype->valuestring, "msg") == 0) {
          box_message_t *m = calloc(1, sizeof(*m));
          if (m == NULL) {
            cJSON_Delete(root);
            return;
          }
          const cJSON *jid = cJSON_GetObjectItemCaseSensitive(root, "id");
          const cJSON *jsender =
              cJSON_GetObjectItemCaseSensitive(root, "sender");
          const cJSON *jtext = cJSON_GetObjectItemCaseSensitive(root, "text");
          const cJSON *jmtype =
              cJSON_GetObjectItemCaseSensitive(root, "msg_type");
          const cJSON *jvurl =
              cJSON_GetObjectItemCaseSensitive(root, "voice_url");
          const cJSON *jvdur =
              cJSON_GetObjectItemCaseSensitive(root, "voice_dur_sec");
          const cJSON *jts =
              cJSON_GetObjectItemCaseSensitive(root, "ts_epoch");

          if (cJSON_IsString(jid) && jid->valuestring)
            strlcpy(m->id, jid->valuestring, sizeof(m->id));
          if (cJSON_IsString(jsender) && jsender->valuestring)
            strlcpy(m->sender, jsender->valuestring, sizeof(m->sender));
          if (cJSON_IsString(jtext) && jtext->valuestring)
            strlcpy(m->text, jtext->valuestring, sizeof(m->text));
          if (cJSON_IsString(jvurl) && jvurl->valuestring)
            strlcpy(m->voice_url, jvurl->valuestring, sizeof(m->voice_url));
          if (cJSON_IsNumber(jvdur) && jvdur->valueint > 0)
            m->voice_dur_sec = (uint16_t)jvdur->valueint;
          if (cJSON_IsNumber(jmtype)) {
            m->type = (uint8_t)jmtype->valueint;
          } else if (cJSON_IsString(jmtype) && jmtype->valuestring &&
                     strcasecmp(jmtype->valuestring, "voice") == 0) {
            m->type = BOX_MSG_VOICE;
          } else if (m->voice_url[0] != '\0' && m->text[0] == '\0') {
            m->type = BOX_MSG_VOICE;
          }
          if (cJSON_IsNumber(jts)) m->ts_epoch = (int64_t)jts->valuedouble;

          bool is_dup = false;
          bool added = box_inbox_add(m, &is_dup);
          if ((added || is_dup) && m->id[0] != '\0') {
            (void)cloud_send_msg_ack(m->id);
          }
          free(m);
          cJSON_Delete(root);
          return;
        }
        cJSON_Delete(root);
      }
      return;
    }
    if (strstr(body, "\"type\":\"miss_you_ack\"") != NULL ||
        strstr(body, "\"type\": \"miss_you_ack\"") != NULL) {
      cJSON *root = cJSON_Parse(body);
      if (root != NULL) {
        const cJSON *jid = cJSON_GetObjectItemCaseSensitive(root, "id");
        const cJSON *jok = cJSON_GetObjectItemCaseSensitive(root, "ok");
        bool ok = cJSON_IsTrue(jok);
        bool match = false;
        portENTER_CRITICAL(&s_ota_mux);
        if (s_miss_pending_id[0] != '\0' &&
            (!cJSON_IsString(jid) || jid->valuestring == NULL ||
             jid->valuestring[0] == '\0' ||
             strcmp(s_miss_pending_id, jid->valuestring) == 0)) {
          s_miss_ack_ok = ok;
          match = true;
        }
        portEXIT_CRITICAL(&s_ota_mux);
        if (match && s_miss_sem != NULL) {
          xSemaphoreGive(s_miss_sem);
        }
        ESP_LOGI(TAG, "miss_you_ack ok=%d match=%d", ok ? 1 : 0, match ? 1 : 0);
        cJSON_Delete(root);
      }
      return;
    }
    if (strstr(body, "\"type\":\"daily_refresh\"") != NULL ||
        strstr(body, "\"type\": \"daily_refresh\"") != NULL) {
      ESP_LOGI(TAG, "received daily_refresh from relay");
      box_sync_request_refresh();
      return;
    }
    if (strstr(body, "\"type\":\"update_status\"") != NULL ||
        strstr(body, "\"type\": \"update_status\"") != NULL) {
      cJSON *root = cJSON_Parse(body);
      if (root != NULL) {
        const cJSON *jup = cJSON_GetObjectItemCaseSensitive(root, "up_to_date");
        const cJSON *jver = cJSON_GetObjectItemCaseSensitive(root, "version");
        cloud_update_status_cb_t cb = NULL;
        portENTER_CRITICAL(&s_ota_mux);
        cb = s_update_status_cb;
        portEXIT_CRITICAL(&s_ota_mux);
        if (cb != NULL) {
          cb(cJSON_IsTrue(jup),
             (cJSON_IsString(jver) && jver->valuestring) ? jver->valuestring : "");
        }
        cJSON_Delete(root);
      }
      return;
    }
    if (strstr(body, "\"type\":\"hb\"") != NULL) {
      send_text("{\"type\":\"hb_ack\"}", 18);
      return;
    }
    if (strstr(body, "\"type\":\"hb_ack\"") != NULL) {
      return;
    }
    s_rx_unknown++;
    ESP_LOGW(TAG, "ignoring unknown JSON control message");
    return;
  }

  // Non-JSON payload: the base firmware has no payload channel. Feature
  // firmware built on this tree hooks its own handler in here.
  s_rx_unknown++;
  ESP_LOGW(TAG, "ignoring payload message (%u bytes): base firmware",
           (unsigned)len);
}

static void ws_event_handler(void *arg, esp_event_base_t base, int32_t id,
                             void *data) {
  (void)arg;
  (void)base;
  esp_websocket_event_data_t *ev = (esp_websocket_event_data_t *)data;
  switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
      s_connected = true;
      s_last_rx_ms = now_ms();
      ESP_LOGI(TAG, "connected to relay server");
      box_sync_request_refresh();
      break;
    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_CLOSED:
      s_connected = false;
      ESP_LOGW(TAG, "relay server link down");
      break;
    case WEBSOCKET_EVENT_DATA: {
      s_last_rx_ms = now_ms();
      if (ev == NULL || ev->data_ptr == NULL || ev->data_len <= 0) {
        break;
      }
      // A message may arrive fragmented (payload_offset > 0 on later
      // chunks, op_code 0x00 for continuations).  Reassemble first and
      // only hand complete messages to handle_text; treating each chunk
      // as a whole message mangles long commands.
      static char frag_buf[RX_LINE_MAX + 1];
      static size_t frag_len;
      if (ev->payload_offset == 0) {
        frag_len = 0;
      }
      if (ev->op_code != 0x01 && ev->op_code != 0x00) {
        frag_len = 0;
        break;
      }
      if (ev->payload_len > RX_LINE_MAX ||
          ev->payload_offset != (int)frag_len ||
          frag_len + (size_t)ev->data_len > RX_LINE_MAX) {
        ESP_LOGW(TAG, "dropping oversized/fragmented message (%d bytes)",
                 ev->payload_len);
        frag_len = 0;
        break;
      }
      memcpy(frag_buf + frag_len, ev->data_ptr, (size_t)ev->data_len);
      frag_len += (size_t)ev->data_len;
      if ((int)frag_len >= ev->payload_len) {
        handle_text(frag_buf, frag_len);
        frag_len = 0;
      }
      break;
    }
    case WEBSOCKET_EVENT_ERROR:
      ESP_LOGW(TAG, "websocket error");
      break;
    default:
      break;
  }
}

static bool connect_once(void) {
  char uri[128];
  snprintf(uri, sizeof(uri), "wss://%s:%d%s", CONFIG_RELAY_CLOUD_HOST,
           CONFIG_RELAY_CLOUD_PORT, CONFIG_RELAY_CLOUD_PATH);
  char headers[220];
  snprintf(headers, sizeof(headers),
           "Authorization: Bearer %s\r\nX-Box-Id: %s\r\n", s_token, s_box_id);

  esp_websocket_client_config_t cfg = {
      .uri = uri,
      .headers = headers,
      .disable_auto_reconnect = true,
      .reconnect_timeout_ms = 5000,
      .network_timeout_ms = 10000,
      .ping_interval_sec = 0,
      .buffer_size = 1024,
      .task_stack = 8192,
  };
  // The cloud endpoint is the server's public 443 (nginx reverse proxy),
  // whose Let's Encrypt IP certificate chains to a public root: verify
  // with the ESP-IDF public CA bundle, not a private CA.
  cfg.crt_bundle_attach = esp_crt_bundle_attach;

  s_client = esp_websocket_client_init(&cfg);
  if (s_client == NULL) {
    return false;
  }
  esp_websocket_register_events(s_client, WEBSOCKET_EVENT_ANY, ws_event_handler,
                                NULL);
  if (esp_websocket_client_start(s_client) != ESP_OK) {
    esp_websocket_client_destroy(s_client);
    s_client = NULL;
    return false;
  }
  for (int i = 0; i < 100 && !s_connected; i++) {
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  return s_connected;
}

static void cloud_task(void *arg) {
  (void)arg;
  uint32_t backoff_ms = 2000;

  for (;;) {
    if (!wifi_sta_up() || !cloud_has_token() ||
        CONFIG_RELAY_CLOUD_HOST[0] == '\0' ||
        strcmp(CONFIG_RELAY_CLOUD_HOST, "RELAY_HOST_PLACEHOLDER") == 0) {
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    }
    if (!connect_once()) {
      ESP_LOGW(TAG, "connect failed, retry in %lu ms",
               (unsigned long)backoff_ms);
      if (s_client != NULL) {
        esp_websocket_client_stop(s_client);
        esp_websocket_client_destroy(s_client);
        s_client = NULL;
      }
      vTaskDelay(pdMS_TO_TICKS(backoff_ms));
      if (backoff_ms < 60000) backoff_ms *= 2;
      continue;
    }
    backoff_ms = 2000;

    char hello[256];
    int hn = snprintf(hello, sizeof(hello),
                      "{\"type\":\"hello\",\"box\":\"%s\",\"fw\":\"%s\","
                      "\"uptime_s\":%lu,\"caps\":[\"voice\",\"wol\"]}",
                      s_box_id, ota_running_version(),
                      (unsigned long)(now_ms() / 1000));
    if (hn > 0 && (size_t)hn < sizeof(hello)) send_text(hello, (size_t)hn);
    send_json_status();

    int64_t last_hb = now_ms();
    int64_t last_status = now_ms();
    while (s_connected) {
      cloud_msg_t m;
      while (xQueueReceive(s_txq, &m, 0) == pdTRUE) {
        if (!send_text(m.data, m.len)) {
          s_tx_dropped++;
        }
      }

      int64_t t = now_ms();
      if (t - last_hb >= HB_INTERVAL_MS) {
        last_hb = t;
        char hb[128];
        int n = snprintf(hb, sizeof(hb),
                         "{\"type\":\"hb\",\"ts\":%lld,\"fw\":\"%s\"}",
                         (long long)t, ota_running_version());
        if (n > 0 && (size_t)n < sizeof(hb)) send_text(hb, (size_t)n);
      }
      if (t - last_status >= STATUS_INTERVAL_MS) {
        last_status = t;
        send_json_status();
      }
      if (t - s_last_rx_ms > RX_TIMEOUT_MS) {
        ESP_LOGW(TAG, "heartbeat timeout");
        break;
      }
      vTaskDelay(pdMS_TO_TICKS(50));
    }

    s_connected = false;
    if (s_client != NULL) {
      esp_websocket_client_stop(s_client);
      if (s_ws_mutex != NULL) {
        xSemaphoreTake(s_ws_mutex, portMAX_DELAY);
      }
      esp_websocket_client_destroy(s_client);
      s_client = NULL;
      if (s_ws_mutex != NULL) {
        xSemaphoreGive(s_ws_mutex);
      }
    }
  }
}

esp_err_t cloud_start(void) {
  s_txq = xQueueCreate(TX_QUEUE_LEN, sizeof(cloud_msg_t));
  if (s_txq == NULL) {
    return ESP_ERR_NO_MEM;
  }
  s_ws_mutex = xSemaphoreCreateMutex();
  if (s_ws_mutex == NULL) {
    return ESP_ERR_NO_MEM;
  }
  s_miss_mutex = xSemaphoreCreateMutex();
  s_miss_sem = xSemaphoreCreateBinary();
  if (s_miss_mutex == NULL || s_miss_sem == NULL) {
    return ESP_ERR_NO_MEM;
  }
  load_token();
  make_box_id();
  if (!cloud_has_token()) {
    ESP_LOGW(TAG, "no box token provisioned; cloud link disabled");
  }
  if (xTaskCreate(cloud_task, "cloud", 6144, NULL, 5, NULL) != pdPASS) {
    return ESP_ERR_NO_MEM;
  }
  return ESP_OK;
}
