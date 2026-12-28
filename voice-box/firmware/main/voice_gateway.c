// HTTPS client for /voice-api/stt and /voice-api/ask (three-lane gateway).
#include "voice_gateway.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "sdkconfig.h"
#include "voice_config.h"

static const char *TAG = "voice_gw";

#define MAX_HISTORY_ITEMS 10
#define HISTORY_IDLE_TTL_MS (10LL * 60LL * 1000LL)
#define MAX_HTTP_RESP_BYTES (2 * 1024 * 1024)
#define INIT_NDJSON_LINE_BYTES (32 * 1024)
#define MAX_NDJSON_LINE_BYTES (512 * 1024)
#define STREAM_QUEUE_SEND_TIMEOUT_MS 60000

// Streaming /stt?stream=1 chunked uploader parameters:
// 1600 samples @ 16 kHz = 100 ms = 3200 bytes PCM (+ 7 bytes HTTP chunk
// framing = 3207 bytes, fitting inside a single 4096-byte TLS record).
#define STT_STREAM_CHUNK_SAMPLES 1600
#define STT_STREAM_TX_BUF_BYTES (STT_STREAM_CHUNK_SAMPLES * sizeof(int16_t) + 32)
#define STT_STREAM_RX_BUF_BYTES 1024
#define STT_STREAM_INIT_LINE_BYTES 2048
#define STT_STREAM_MAX_LINE_BYTES (32 * 1024)
#define STT_STREAM_HTTP_TIMEOUT_MS 12000
#define STT_STREAM_RESP_TIMEOUT_MS 15000
#define STT_STREAM_FINISH_WAIT_MS 30000

typedef struct {
  char role[12];
  char *content;
} history_item_t;

static history_item_t s_history[MAX_HISTORY_ITEMS];
static size_t s_history_count;
static int64_t s_last_turn_ms;
static volatile bool s_ask_abort = false;

void voice_gateway_abort_ask(void) { s_ask_abort = true; }
void voice_gateway_clear_abort(void) { s_ask_abort = false; }

typedef struct {
  char *buf;
  size_t len;
  size_t cap;
  bool overflow;
} resp_buf_t;

static void resp_buf_free(resp_buf_t *rb) {
  free(rb->buf);
  rb->buf = NULL;
  rb->len = 0;
  rb->cap = 0;
  rb->overflow = false;
}

static bool resp_buf_append(resp_buf_t *rb, const char *data, size_t n) {
  if (rb->overflow) return false;
  if (rb->len + n + 1 > MAX_HTTP_RESP_BYTES) {
    rb->overflow = true;
    return false;
  }
  if (rb->len + n + 1 > rb->cap) {
    size_t new_cap = rb->cap ? rb->cap * 2 : 16384;
    while (new_cap < rb->len + n + 1) {
      new_cap *= 2;
    }
    if (new_cap > MAX_HTTP_RESP_BYTES) {
      new_cap = MAX_HTTP_RESP_BYTES;
    }
    char *nbuf =
        heap_caps_realloc(rb->buf, new_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (nbuf == NULL) {
      nbuf = realloc(rb->buf, new_cap);
    }
    if (nbuf == NULL) {
      rb->overflow = true;
      return false;
    }
    rb->buf = nbuf;
    rb->cap = new_cap;
  }
  memcpy(rb->buf + rb->len, data, n);
  rb->len += n;
  rb->buf[rb->len] = '\0';
  return true;
}

static esp_err_t http_event_handler(esp_http_client_event_t *evt) {
  if (s_ask_abort) {
    return ESP_ERR_INVALID_STATE;
  }
  resp_buf_t *rb = (resp_buf_t *)evt->user_data;
  if (evt->event_id == HTTP_EVENT_ON_DATA && rb != NULL &&
      evt->data != NULL && evt->data_len > 0) {
    resp_buf_append(rb, (const char *)evt->data, (size_t)evt->data_len);
  }
  return ESP_OK;
}

static void history_clear_if_expired(void) {
  int64_t now = esp_timer_get_time() / 1000;
  if (s_history_count > 0 && (now - s_last_turn_ms) > HISTORY_IDLE_TTL_MS) {
    for (size_t i = 0; i < s_history_count; i++) {
      free(s_history[i].content);
      s_history[i].content = NULL;
    }
    s_history_count = 0;
    ESP_LOGI(TAG, "cleared expired conversation history");
  }
}

static void history_push(const char *role, const char *content) {
  if (role == NULL || content == NULL || content[0] == '\0') return;
  if (s_history_count >= MAX_HISTORY_ITEMS) {
    free(s_history[0].content);
    memmove(&s_history[0], &s_history[1],
            (MAX_HISTORY_ITEMS - 1) * sizeof(history_item_t));
    s_history_count = MAX_HISTORY_ITEMS - 1;
  }
  size_t len = strlen(content);
  if (len > 500) len = 500;
  char *copy = malloc(len + 1);
  if (copy == NULL) return;
  memcpy(copy, content, len);
  copy[len] = '\0';
  strlcpy(s_history[s_history_count].role, role,
          sizeof(s_history[s_history_count].role));
  s_history[s_history_count].content = copy;
  s_history_count++;
  s_last_turn_ms = esp_timer_get_time() / 1000;
}

uint32_t voice_gateway_history_count(void) { return (uint32_t)s_history_count; }

static void write_le16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xff);
  p[1] = (uint8_t)((v >> 8) & 0xff);
}

static void write_le32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xff);
  p[1] = (uint8_t)((v >> 8) & 0xff);
  p[2] = (uint8_t)((v >> 16) & 0xff);
  p[3] = (uint8_t)((v >> 24) & 0xff);
}

static void build_wav_header(uint8_t hdr[44], uint32_t sample_rate,
                             uint16_t channels, uint16_t bits_per_sample,
                             uint32_t pcm_bytes) {
  uint32_t byte_rate = sample_rate * channels * (bits_per_sample / 8);
  uint16_t block_align = channels * (bits_per_sample / 8);
  memcpy(hdr + 0, "RIFF", 4);
  write_le32(hdr + 4, 36 + pcm_bytes);
  memcpy(hdr + 8, "WAVE", 4);
  memcpy(hdr + 12, "fmt ", 4);
  write_le32(hdr + 16, 16);
  write_le16(hdr + 20, 1);  // PCM
  write_le16(hdr + 22, channels);
  write_le32(hdr + 24, sample_rate);
  write_le32(hdr + 28, byte_rate);
  write_le16(hdr + 32, block_align);
  write_le16(hdr + 34, bits_per_sample);
  memcpy(hdr + 36, "data", 4);
  write_le32(hdr + 40, pcm_bytes);
}

static esp_err_t do_https_post(const char *url, const char *content_type,
                               const uint8_t *body, size_t body_len,
                               int timeout_ms, int *out_status,
                               resp_buf_t *resp) {
  esp_http_client_config_t cfg = {
      .url = url,
      .method = HTTP_METHOD_POST,
      .timeout_ms = timeout_ms,
      .crt_bundle_attach = esp_crt_bundle_attach,
      .event_handler = http_event_handler,
      .user_data = resp,
      .buffer_size = 4096,
      .buffer_size_tx = 4096,
  };
  esp_http_client_handle_t client = esp_http_client_init(&cfg);
  if (client == NULL) {
    return ESP_ERR_NO_MEM;
  }

  esp_http_client_set_header(client, "Content-Type", content_type);
  esp_http_client_set_header(client, "X-Voice-Token", voice_config_get_token());
  esp_http_client_set_post_field(client, (const char *)body, (int)body_len);

  esp_err_t err = esp_http_client_perform(client);
  int status = esp_http_client_get_status_code(client);
  esp_http_client_cleanup(client);

  if (out_status) *out_status = status;
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "POST %s failed: %s", url, esp_err_to_name(err));
    return err;
  }
  if (resp->overflow) {
    ESP_LOGE(TAG, "POST %s response buffer overflow", url);
    return ESP_ERR_NO_MEM;
  }
  if (status != 200) {
    ESP_LOGE(TAG, "POST %s HTTP %d: %.160s", url, status,
             resp->buf ? resp->buf : "");
    return ESP_FAIL;
  }
  return ESP_OK;
}

static bool contains_icase(const char *haystack, const char *needle) {
  if (haystack == NULL || needle == NULL || needle[0] == '\0') return false;
  size_t nlen = strlen(needle);
  for (const char *p = haystack; *p != '\0'; p++) {
    if (strncasecmp(p, needle, nlen) == 0) {
      return true;
    }
  }
  return false;
}

static bool is_blank_str(const char *s) {
  if (s == NULL) return true;
  while (*s != '\0') {
    if (*s != ' ' && *s != '\t' && *s != '\r' && *s != '\n') {
      return false;
    }
    s++;
  }
  return true;
}

static esp_err_t voice_gateway_stt_legacy(const int16_t *pcm,
                                          size_t sample_count,
                                          uint32_t sample_rate, char *out_text,
                                          size_t out_text_len) {
  if (pcm == NULL || sample_count == 0 || out_text == NULL ||
      out_text_len == 0) {
    return ESP_ERR_INVALID_ARG;
  }
  out_text[0] = '\0';
  if (!voice_config_has_token()) {
    ESP_LOGW(TAG, "X-Voice-Token not provisioned");
    return ESP_ERR_INVALID_STATE;
  }
  if (s_ask_abort) {
    return ESP_ERR_INVALID_STATE;
  }

  static const char *k_boundary = "----ESP32VoiceBoundary7MA4YWxkTrZu0gW";
  char part_head[192];
  int head_len = snprintf(
      part_head, sizeof(part_head),
      "--%s\r\n"
      "Content-Disposition: form-data; name=\"audio\"; filename=\"audio.wav\"\r\n"
      "Content-Type: audio/wav\r\n\r\n",
      k_boundary);
  char part_tail[64];
  int tail_len = snprintf(part_tail, sizeof(part_tail), "\r\n--%s--\r\n",
                          k_boundary);

  uint32_t pcm_bytes = (uint32_t)(sample_count * sizeof(int16_t));
  size_t total_len = (size_t)head_len + 44 + pcm_bytes + (size_t)tail_len;
  uint8_t *body =
      heap_caps_malloc(total_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (body == NULL) {
    ESP_LOGE(TAG, "OOM allocating multipart body (%u bytes)",
             (unsigned)total_len);
    return ESP_ERR_NO_MEM;
  }

  uint8_t wav_hdr[44];
  build_wav_header(wav_hdr, sample_rate, 1, 16, pcm_bytes);

  size_t off = 0;
  memcpy(body + off, part_head, (size_t)head_len);
  off += (size_t)head_len;
  memcpy(body + off, wav_hdr, 44);
  off += 44;
  memcpy(body + off, pcm, pcm_bytes);
  off += pcm_bytes;
  memcpy(body + off, part_tail, (size_t)tail_len);

  char url[224];
  snprintf(url, sizeof(url), "%s/stt", voice_config_get_url());
  char ctype[96];
  snprintf(ctype, sizeof(ctype), "multipart/form-data; boundary=%s",
           k_boundary);

  resp_buf_t resp = {0};
  int status = 0;
  esp_err_t err =
      do_https_post(url, ctype, body, total_len, 30000, &status, &resp);
  free(body);

  if (s_ask_abort) {
    resp_buf_free(&resp);
    return ESP_ERR_INVALID_STATE;
  }
  if (err != ESP_OK) {
    resp_buf_free(&resp);
    return err;
  }

  cJSON *root = cJSON_Parse(resp.buf ? resp.buf : "");
  resp_buf_free(&resp);
  if (root == NULL) {
    ESP_LOGE(TAG, "/stt returned invalid JSON");
    return ESP_FAIL;
  }
  const cJSON *ut = cJSON_GetObjectItemCaseSensitive(root, "user_text");
  if (cJSON_IsString(ut) && ut->valuestring != NULL) {
    strlcpy(out_text, ut->valuestring, out_text_len);
  }
  cJSON_Delete(root);
  return ESP_OK;
}

typedef struct {
  char *line_buf;
  size_t line_len;
  size_t line_cap;
  bool is_html;
  bool bad_format;
  bool server_err_frame;
  bool saw_final;
  bool online_used;
  uint32_t partial_count;
  uint32_t heartbeats;
  bool saw_endpoint;
  char *final_text;
} stt_ndjson_ctx_t;

static void stt_ndjson_cleanup(stt_ndjson_ctx_t *nd) {
  free(nd->line_buf);
  nd->line_buf = NULL;
  nd->line_len = 0;
  nd->line_cap = 0;
  free(nd->final_text);
  nd->final_text = NULL;
}

static bool stt_ndjson_line_append(stt_ndjson_ctx_t *nd, const char *data,
                                   size_t n) {
  if (n == 0) return true;
  if (nd->line_len + n + 1 > STT_STREAM_MAX_LINE_BYTES) {
    ESP_LOGW(TAG, "stream /stt NDJSON line exceeded %u bytes cap",
             (unsigned)STT_STREAM_MAX_LINE_BYTES);
    return false;
  }
  if (nd->line_len + n + 1 > nd->line_cap) {
    size_t new_cap =
        nd->line_cap ? nd->line_cap * 2 : STT_STREAM_INIT_LINE_BYTES;
    while (new_cap < nd->line_len + n + 1) {
      new_cap *= 2;
    }
    if (new_cap > STT_STREAM_MAX_LINE_BYTES) {
      new_cap = STT_STREAM_MAX_LINE_BYTES;
    }
    char *nbuf = heap_caps_realloc(nd->line_buf, new_cap,
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (nbuf == NULL) {
      nbuf = realloc(nd->line_buf, new_cap);
    }
    if (nbuf == NULL) {
      ESP_LOGE(TAG, "OOM growing stream /stt line buffer (%u bytes)",
               (unsigned)new_cap);
      return false;
    }
    nd->line_buf = nbuf;
    nd->line_cap = new_cap;
  }
  memcpy(nd->line_buf + nd->line_len, data, n);
  nd->line_len += n;
  nd->line_buf[nd->line_len] = '\0';
  return true;
}

static void stt_ndjson_handle_line(stt_ndjson_ctx_t *nd, char *raw_line) {
  char *line = raw_line;
  while (*line == ' ' || *line == '\t' || *line == '\r') {
    line++;
  }
  size_t len = strlen(line);
  while (len > 0 &&
         (line[len - 1] == ' ' || line[len - 1] == '\t' ||
          line[len - 1] == '\r')) {
    line[--len] = '\0';
  }
  if (len == 0) return;

  if (line[0] != '{') {
    nd->bad_format = true;
    return;
  }

  cJSON *root = cJSON_Parse(line);
  if (root == NULL || !cJSON_IsObject(root)) {
    ESP_LOGW(TAG, "stream /stt NDJSON line JSON parse failed");
    nd->bad_format = true;
    if (root) cJSON_Delete(root);
    return;
  }

  const cJSON *jtype = cJSON_GetObjectItemCaseSensitive(root, "type");
  if (!cJSON_IsString(jtype) || jtype->valuestring == NULL) {
    ESP_LOGW(TAG, "stream /stt JSON missing 'type' field");
    nd->bad_format = true;
    cJSON_Delete(root);
    return;
  }

  const char *type = jtype->valuestring;
  // Only final.user_text is a transcript. Local VAD owns the upload EOF:
  // older servers can still send endpoint hints while the user is talking.
  if (strcmp(type, "ping") == 0) {
    nd->heartbeats++;
  } else if (strcmp(type, "endpoint") == 0) {
    nd->saw_endpoint = true;
  } else if (strcmp(type, "partial") == 0) {
    nd->partial_count++;
  } else if (strcmp(type, "final") == 0) {
    const cJSON *ut = cJSON_GetObjectItemCaseSensitive(root, "user_text");
    if (!cJSON_IsString(ut) || ut->valuestring == NULL) {
      ESP_LOGW(TAG, "stream /stt final frame missing string 'user_text'");
      nd->bad_format = true;
    } else {
      free(nd->final_text);
      nd->final_text = strdup(ut->valuestring);
      if (nd->final_text == NULL) {
        nd->bad_format = true;
      } else {
        nd->saw_final = true;
      }
      const cJSON *jou = cJSON_GetObjectItemCaseSensitive(root, "online_used");
      nd->online_used = cJSON_IsBool(jou) && cJSON_IsTrue(jou);
    }
  } else if (strcmp(type, "error") == 0) {
    const cJSON *jerr = cJSON_GetObjectItemCaseSensitive(root, "error");
    ESP_LOGW(TAG, "stream /stt error frame: %s",
             (cJSON_IsString(jerr) && jerr->valuestring) ? jerr->valuestring
                                                         : "unknown");
    nd->server_err_frame = true;
  } else {
    ESP_LOGW(TAG, "stream /stt unexpected frame type: %s", type);
    nd->bad_format = true;
  }

  cJSON_Delete(root);
}

static void stt_ndjson_feed(stt_ndjson_ctx_t *nd, const char *data,
                            size_t data_len) {
  const char *p = data;
  size_t rem = data_len;
  while (rem > 0) {
    if (nd->line_len == 0) {
      while (rem > 0 &&
             (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
        p++;
        rem--;
      }
      if (rem == 0) break;
      if (*p != '{') {
        nd->bad_format = true;
        break;
      }
    }

    const char *nl = (const char *)memchr(p, '\n', rem);
    if (nl == NULL) {
      if (!stt_ndjson_line_append(nd, p, rem)) {
        nd->bad_format = true;
      }
      break;
    }

    size_t seg_len = (size_t)(nl - p);
    if (!stt_ndjson_line_append(nd, p, seg_len)) {
      nd->bad_format = true;
      break;
    }

    if (nd->line_len > 0 && nd->line_buf != NULL) {
      stt_ndjson_handle_line(nd, nd->line_buf);
    }
    nd->line_len = 0;
    if (nd->line_buf != NULL) {
      nd->line_buf[0] = '\0';
    }

    p = nl + 1;
    rem -= (seg_len + 1);

    if (nd->bad_format || nd->server_err_frame || nd->saw_final) {
      break;
    }
  }
}

static esp_err_t stt_http_event_handler(esp_http_client_event_t *evt) {
  stt_ndjson_ctx_t *nd = (stt_ndjson_ctx_t *)evt->user_data;
  if (nd == NULL) return ESP_OK;

  if (evt->event_id == HTTP_EVENT_ON_HEADER && evt->header_key != NULL &&
      evt->header_value != NULL &&
      strcasecmp(evt->header_key, "Content-Type") == 0) {
    if (contains_icase(evt->header_value, "html")) {
      nd->is_html = true;
      nd->bad_format = true;
    }
  }
  return ESP_OK;
}

typedef struct {
  uint32_t id;
  bool active;
  bool worker_busy;
  bool input_finished;
  bool abort_requested;

  const int16_t *pcm_base;
  size_t max_samples;
  uint32_t sample_rate;
  size_t avail_samples;

  int64_t t_begin_ms;
  int64_t t_finish_ms;

  esp_err_t open_err;
  int http_status;
  bool write_err;
  bool read_err;
  bool bad_format;
  bool server_err_frame;
  bool saw_final;
  bool online_used;
  uint32_t partial_count;
  size_t bytes_sent;
  uint32_t chunks_sent;
  char *final_text;
} stt_stream_session_t;

static SemaphoreHandle_t s_stt_init_lock;
static SemaphoreHandle_t s_stt_mutex;
static SemaphoreHandle_t s_stt_wake_sem;
static SemaphoreHandle_t s_stt_done_sem;
static uint8_t *s_stt_tx_buf;
static char *s_stt_rx_buf;
static volatile bool s_stt_worker_ready;
static uint32_t s_stt_next_id;
static stt_stream_session_t s_stt_sess;

// The LAN gateway responds before upload EOF, padding each line to 1024
// bytes. Drain one frame per 100 ms PCM chunk to keep its send window open.
// IDF 5.3 returns -ESP_ERR_HTTP_EAGAIN for a read with no bytes available.
static bool stt_poll_response(esp_http_client_handle_t client,
                              stt_ndjson_ctx_t *nd) {
  esp_http_client_set_timeout_ms(client, 10);
  int n = esp_http_client_read(client, s_stt_rx_buf, STT_STREAM_RX_BUF_BYTES);
  esp_http_client_set_timeout_ms(client, STT_STREAM_HTTP_TIMEOUT_MS);
  if (n == -ESP_ERR_HTTP_EAGAIN) return true;
  if (n <= 0) {
    ESP_LOGW(TAG, "stream /stt poll ended before upload EOF (%d)", n);
    return false;
  }
  stt_ndjson_feed(nd, s_stt_rx_buf, (size_t)n);
  return !nd->bad_format && !nd->server_err_frame && !nd->saw_final;
}

static void stt_stream_task(void *arg) {
  (void)arg;
  for (;;) {
    xSemaphoreTake(s_stt_wake_sem, portMAX_DELAY);

    xSemaphoreTake(s_stt_mutex, portMAX_DELAY);
    if (!s_stt_sess.active || !s_stt_sess.worker_busy) {
      xSemaphoreGive(s_stt_mutex);
      continue;
    }
    uint32_t my_id = s_stt_sess.id;
    const int16_t *pcm_base = s_stt_sess.pcm_base;
    bool aborted = s_stt_sess.abort_requested;
    xSemaphoreGive(s_stt_mutex);

    esp_err_t open_err = ESP_OK;
    int http_status = 0;
    bool write_err = false;
    bool read_err = false;
    size_t bytes_sent = 0;
    uint32_t chunks_sent = 0;
    stt_ndjson_ctx_t nd = {0};

    if (!aborted) {
      char url[240];
      snprintf(url, sizeof(url), "%s/stt?stream=1", voice_config_get_url());

      esp_http_client_config_t cfg = {
          .url = url,
          .method = HTTP_METHOD_POST,
          .timeout_ms = STT_STREAM_HTTP_TIMEOUT_MS,
          .crt_bundle_attach = esp_crt_bundle_attach,
          .event_handler = stt_http_event_handler,
          .user_data = &nd,
          .buffer_size = 4096,
          .buffer_size_tx = 2048,
      };
      esp_http_client_handle_t client = esp_http_client_init(&cfg);
      if (client == NULL) {
        open_err = ESP_ERR_NO_MEM;
      } else {
        esp_http_client_set_header(client, "Content-Type", "audio/pcm");
        esp_http_client_set_header(client, "X-Voice-Token",
                                   voice_config_get_token());
        // write_len = -1 sets Transfer-Encoding: chunked; caller frames chunks.
        open_err = esp_http_client_open(client, -1);
        if (open_err != ESP_OK) {
          ESP_LOGW(TAG, "stream /stt open failed: %s",
                   esp_err_to_name(open_err));
        } else {
          size_t sent_samples = 0;
          bool headers_ready = false;
          for (;;) {
            xSemaphoreTake(s_stt_mutex, portMAX_DELAY);
            aborted = s_stt_sess.abort_requested || s_ask_abort ||
                      (s_stt_sess.id != my_id);
            bool fin = s_stt_sess.input_finished;
            size_t avail = s_stt_sess.avail_samples;
            xSemaphoreGive(s_stt_mutex);

            if (aborted) {
              break;
            }

            size_t unsent = (avail > sent_samples) ? (avail - sent_samples) : 0;
            if (unsent >= STT_STREAM_CHUNK_SAMPLES || (fin && unsent > 0)) {
              size_t take = (unsent > STT_STREAM_CHUNK_SAMPLES)
                                ? STT_STREAM_CHUNK_SAMPLES
                                : unsent;
              size_t pcm_bytes = take * sizeof(int16_t);
              int hdr_len =
                  snprintf((char *)s_stt_tx_buf, 16, "%x\r\n",
                           (unsigned)pcm_bytes);
              memcpy(s_stt_tx_buf + hdr_len, pcm_base + sent_samples,
                     pcm_bytes);
              s_stt_tx_buf[hdr_len + pcm_bytes] = '\r';
              s_stt_tx_buf[hdr_len + pcm_bytes + 1] = '\n';
              int frame_len = hdr_len + (int)pcm_bytes + 2;

              if (esp_http_client_write(client, (const char *)s_stt_tx_buf,
                                        frame_len) != frame_len) {
                ESP_LOGW(TAG, "stream /stt chunk write failed at %u B",
                         (unsigned)bytes_sent);
                write_err = true;
                break;
              }
              sent_samples += take;
              bytes_sent += pcm_bytes;
              chunks_sent++;
              if (!fin && chunks_sent == 1) {
                // A buffering proxy may not reply until EOF. In that case
                // finish sending normally and fetch the headers below.
                esp_http_client_set_timeout_ms(client, 150);
                int64_t ret = esp_http_client_fetch_headers(client);
                esp_http_client_set_timeout_ms(client, STT_STREAM_HTTP_TIMEOUT_MS);
                if (ret >= 0) {
                  headers_ready = true;
                  http_status = esp_http_client_get_status_code(client);
                  if (http_status != 200 || nd.bad_format) break;
                } else if (ret != -ESP_ERR_HTTP_EAGAIN) {
                  read_err = true;
                  break;
                }
              }
              if (!fin && headers_ready && !stt_poll_response(client, &nd)) {
                read_err = true;
                break;
              }
              continue;
            }

            if (fin && unsent == 0) {
              break;
            }

            xSemaphoreTake(s_stt_wake_sem, pdMS_TO_TICKS(100));
          }

          if (!aborted && !write_err && !read_err && sent_samples > 0 &&
              (!headers_ready || (http_status == 200 && !nd.bad_format))) {
            if (esp_http_client_write(client, "0\r\n\r\n", 5) != 5) {
              ESP_LOGW(TAG, "stream /stt EOF chunk write failed");
              write_err = true;
            } else {
              int64_t hdr_ret = headers_ready ? 0 : esp_http_client_fetch_headers(client);
              http_status = esp_http_client_get_status_code(client);
              if (hdr_ret < 0) {
                ESP_LOGW(TAG, "stream /stt fetch_headers failed (%lld)",
                         (long long)hdr_ret);
                read_err = true;
              } else if (http_status == 200 && !nd.bad_format) {
                int64_t deadline_ms = (esp_timer_get_time() / 1000) +
                                      STT_STREAM_RESP_TIMEOUT_MS;
                while (!nd.saw_final && !nd.bad_format &&
                       !nd.server_err_frame) {
                  xSemaphoreTake(s_stt_mutex, portMAX_DELAY);
                  aborted = s_stt_sess.abort_requested || s_ask_abort ||
                            (s_stt_sess.id != my_id);
                  xSemaphoreGive(s_stt_mutex);
                  if (aborted) {
                    break;
                  }
                  if ((esp_timer_get_time() / 1000) >= deadline_ms) {
                    ESP_LOGW(TAG, "stream /stt response deadline exceeded");
                    read_err = true;
                    break;
                  }
                  int r = esp_http_client_read(client, s_stt_rx_buf,
                                               STT_STREAM_RX_BUF_BYTES);
                  if (r > 0) {
                    stt_ndjson_feed(&nd, s_stt_rx_buf, (size_t)r);
                    continue;
                  }
                  if (r == 0) {
                    if (nd.line_len > 0 && nd.line_buf != NULL) {
                      stt_ndjson_handle_line(&nd, nd.line_buf);
                      nd.line_len = 0;
                    }
                    break;
                  }
                  ESP_LOGW(TAG, "stream /stt read error (%d)", r);
                  read_err = true;
                  break;
                }
              }
            }
          }
        }
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
      }
    }

    xSemaphoreTake(s_stt_mutex, portMAX_DELAY);
    if (s_stt_sess.id == my_id) {
      s_stt_sess.open_err = open_err;
      s_stt_sess.http_status = http_status;
      s_stt_sess.write_err = write_err;
      s_stt_sess.read_err = read_err;
      s_stt_sess.bad_format = nd.bad_format;
      s_stt_sess.server_err_frame = nd.server_err_frame;
      s_stt_sess.saw_final = nd.saw_final;
      s_stt_sess.online_used = nd.online_used;
      s_stt_sess.partial_count = nd.partial_count;
      s_stt_sess.bytes_sent = bytes_sent;
      s_stt_sess.chunks_sent = chunks_sent;
      free(s_stt_sess.final_text);
      s_stt_sess.final_text = nd.final_text;
      nd.final_text = NULL;
      s_stt_sess.worker_busy = false;
    }
    xSemaphoreGive(s_stt_mutex);

    if (!aborted) {
      ESP_LOGI(TAG, "STT frames: status=%d ping=%u partial=%u endpoint=%d final=%d",
               http_status, (unsigned)nd.heartbeats, (unsigned)nd.partial_count,
               nd.saw_endpoint, nd.saw_final);
    }
    stt_ndjson_cleanup(&nd);
    xSemaphoreGive(s_stt_done_sem);
  }
}

esp_err_t voice_gateway_stt_init(void) {
  if (s_stt_worker_ready) return ESP_OK;

  if (s_stt_init_lock == NULL) {
    SemaphoreHandle_t m = xSemaphoreCreateMutex();
    if (m == NULL) return ESP_ERR_NO_MEM;
    if (__sync_bool_compare_and_swap(&s_stt_init_lock, NULL, m) == false) {
      vSemaphoreDelete(m);
    }
  }

  xSemaphoreTake(s_stt_init_lock, portMAX_DELAY);
  if (s_stt_worker_ready) {
    xSemaphoreGive(s_stt_init_lock);
    return ESP_OK;
  }

  if (s_stt_mutex == NULL) s_stt_mutex = xSemaphoreCreateMutex();
  if (s_stt_wake_sem == NULL) s_stt_wake_sem = xSemaphoreCreateBinary();
  if (s_stt_done_sem == NULL) s_stt_done_sem = xSemaphoreCreateBinary();
  if (s_stt_tx_buf == NULL) {
    s_stt_tx_buf = heap_caps_malloc(STT_STREAM_TX_BUF_BYTES,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_stt_tx_buf == NULL) s_stt_tx_buf = malloc(STT_STREAM_TX_BUF_BYTES);
  }
  if (s_stt_rx_buf == NULL) {
    s_stt_rx_buf = heap_caps_malloc(STT_STREAM_RX_BUF_BYTES,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_stt_rx_buf == NULL) s_stt_rx_buf = malloc(STT_STREAM_RX_BUF_BYTES);
  }

  if (s_stt_mutex == NULL || s_stt_wake_sem == NULL || s_stt_done_sem == NULL ||
      s_stt_tx_buf == NULL || s_stt_rx_buf == NULL) {
    ESP_LOGE(TAG, "OOM allocating streaming STT resources");
    xSemaphoreGive(s_stt_init_lock);
    return ESP_ERR_NO_MEM;
  }

  if (xTaskCreatePinnedToCore(stt_stream_task, "stt_stream", 10240, NULL, 4,
                              NULL, 0) != pdPASS) {
    ESP_LOGE(TAG, "failed to create stt_stream task");
    xSemaphoreGive(s_stt_init_lock);
    return ESP_ERR_NO_MEM;
  }

  s_stt_worker_ready = true;
  xSemaphoreGive(s_stt_init_lock);
  return ESP_OK;
}

void voice_gateway_stt_stream_abort(void) {
  if (!s_stt_worker_ready) return;

  xSemaphoreTake(s_stt_mutex, portMAX_DELAY);
  if (!s_stt_sess.active) {
    xSemaphoreGive(s_stt_mutex);
    return;
  }
  uint32_t my_id = s_stt_sess.id;
  s_stt_sess.abort_requested = true;
  bool wait_worker = s_stt_sess.worker_busy;
  xSemaphoreGive(s_stt_mutex);

  while (wait_worker) {
    xSemaphoreGive(s_stt_wake_sem);
    if (xSemaphoreTake(s_stt_done_sem, pdMS_TO_TICKS(50)) == pdTRUE) {
      xSemaphoreGive(s_stt_done_sem);
      break;
    }
    xSemaphoreTake(s_stt_mutex, portMAX_DELAY);
    wait_worker = (s_stt_sess.id == my_id && s_stt_sess.worker_busy);
    xSemaphoreGive(s_stt_mutex);
  }

  xSemaphoreTake(s_stt_mutex, portMAX_DELAY);
  if (s_stt_sess.id == my_id) {
    free(s_stt_sess.final_text);
    s_stt_sess.final_text = NULL;
    s_stt_sess.active = false;
    s_stt_sess.worker_busy = false;
  }
  xSemaphoreGive(s_stt_mutex);
}

esp_err_t voice_gateway_stt_stream_begin(const int16_t *pcm_base,
                                         size_t max_samples,
                                         uint32_t sample_rate) {
  if (pcm_base == NULL || max_samples == 0 || sample_rate == 0) {
    return ESP_ERR_INVALID_ARG;
  }
  if (sample_rate != 16000) {
    return ESP_ERR_NOT_SUPPORTED;
  }
  if (!voice_config_has_token()) {
    return ESP_ERR_INVALID_STATE;
  }
  esp_err_t err = voice_gateway_stt_init();
  if (err != ESP_OK) {
    return err;
  }

  // Ensure any prior session is cleanly closed before starting a new one.
  voice_gateway_stt_stream_abort();

  xSemaphoreTake(s_stt_mutex, portMAX_DELAY);
  xSemaphoreTake(s_stt_done_sem, 0);
  free(s_stt_sess.final_text);
  memset(&s_stt_sess, 0, sizeof(s_stt_sess));
  s_stt_sess.id = ++s_stt_next_id;
  s_stt_sess.active = true;
  s_stt_sess.worker_busy = true;
  s_stt_sess.pcm_base = pcm_base;
  s_stt_sess.max_samples = max_samples;
  s_stt_sess.sample_rate = sample_rate;
  s_stt_sess.avail_samples = 0;
  s_stt_sess.t_begin_ms = esp_timer_get_time() / 1000;
  xSemaphoreGive(s_stt_mutex);

  xSemaphoreGive(s_stt_wake_sem);
  return ESP_OK;
}

void voice_gateway_stt_stream_feed(size_t recorded_samples) {
  if (!s_stt_worker_ready) return;

  bool wake = false;
  xSemaphoreTake(s_stt_mutex, portMAX_DELAY);
  if (s_stt_sess.active && !s_stt_sess.input_finished &&
      !s_stt_sess.abort_requested) {
    if (recorded_samples > s_stt_sess.max_samples) {
      recorded_samples = s_stt_sess.max_samples;
    }
    if (recorded_samples > s_stt_sess.avail_samples) {
      s_stt_sess.avail_samples = recorded_samples;
      wake = s_stt_sess.worker_busy;
    }
  }
  xSemaphoreGive(s_stt_mutex);

  if (wake) {
    xSemaphoreGive(s_stt_wake_sem);
  }
}

esp_err_t voice_gateway_stt(const int16_t *pcm, size_t sample_count,
                            uint32_t sample_rate, char *out_text,
                            size_t out_text_len) {
  if (pcm == NULL || sample_count == 0 || out_text == NULL ||
      out_text_len == 0) {
    return ESP_ERR_INVALID_ARG;
  }
  out_text[0] = '\0';
  if (!voice_config_has_token()) {
    ESP_LOGW(TAG, "X-Voice-Token not provisioned");
    return ESP_ERR_INVALID_STATE;
  }
  if (s_ask_abort) {
    return ESP_ERR_INVALID_STATE;
  }

  if (!s_stt_worker_ready && voice_gateway_stt_init() != ESP_OK) {
    ESP_LOGW(TAG, "stream /stt worker unavailable; using legacy /stt");
    return voice_gateway_stt_legacy(pcm, sample_count, sample_rate, out_text,
                                    out_text_len);
  }

  bool match_active = false;
  xSemaphoreTake(s_stt_mutex, portMAX_DELAY);
  if (s_stt_sess.active && !s_stt_sess.abort_requested &&
      s_stt_sess.pcm_base == pcm && s_stt_sess.sample_rate == sample_rate &&
      sample_count <= s_stt_sess.max_samples) {
    match_active = true;
  }
  xSemaphoreGive(s_stt_mutex);

  if (!match_active) {
    voice_gateway_stt_stream_abort();
    if (voice_gateway_stt_stream_begin(pcm, sample_count, sample_rate) !=
        ESP_OK) {
      ESP_LOGW(TAG, "stream /stt begin failed; fallback -> legacy /stt");
      return voice_gateway_stt_legacy(pcm, sample_count, sample_rate, out_text,
                                      out_text_len);
    }
  }

  int64_t t_finish_ms = esp_timer_get_time() / 1000;
  bool wait_worker = false;
  uint32_t my_id = 0;
  xSemaphoreTake(s_stt_mutex, portMAX_DELAY);
  my_id = s_stt_sess.id;
  s_stt_sess.avail_samples = sample_count;
  s_stt_sess.input_finished = true;
  s_stt_sess.t_finish_ms = t_finish_ms;
  wait_worker = s_stt_sess.worker_busy;
  xSemaphoreGive(s_stt_mutex);

  bool wait_timed_out = false;
  bool aborted = s_ask_abort;
  if (wait_worker) {
    int64_t wait_deadline =
        (esp_timer_get_time() / 1000) + STT_STREAM_FINISH_WAIT_MS;
    xSemaphoreGive(s_stt_wake_sem);
    for (;;) {
      if (s_ask_abort) {
        aborted = true;
        break;
      }
      if (xSemaphoreTake(s_stt_done_sem, pdMS_TO_TICKS(50)) == pdTRUE) {
        xSemaphoreGive(s_stt_done_sem);
        break;
      }
      xSemaphoreTake(s_stt_mutex, portMAX_DELAY);
      bool still_busy = (s_stt_sess.id == my_id && s_stt_sess.worker_busy);
      bool req_abort = (s_stt_sess.id == my_id && s_stt_sess.abort_requested);
      xSemaphoreGive(s_stt_mutex);
      if (req_abort) {
        aborted = true;
        break;
      }
      if (!still_busy) {
        break;
      }
      if ((esp_timer_get_time() / 1000) >= wait_deadline) {
        wait_timed_out = true;
        break;
      }
    }
  } else {
    xSemaphoreTake(s_stt_done_sem, 0);
  }

  if (aborted || s_ask_abort) {
    ESP_LOGI(TAG, "stream /stt aborted by user");
    voice_gateway_stt_stream_abort();
    return ESP_ERR_INVALID_STATE;
  }

  if (wait_timed_out) {
    ESP_LOGW(TAG, "stream /stt finish wait timeout; aborting stream");
    voice_gateway_stt_stream_abort();
    if (s_ask_abort) {
      return ESP_ERR_INVALID_STATE;
    }
    return voice_gateway_stt_legacy(pcm, sample_count, sample_rate, out_text,
                                    out_text_len);
  }

  xSemaphoreTake(s_stt_mutex, portMAX_DELAY);
  bool sess_aborted = s_stt_sess.abort_requested;
  esp_err_t open_err = s_stt_sess.open_err;
  int http_status = s_stt_sess.http_status;
  bool write_err = s_stt_sess.write_err;
  bool read_err = s_stt_sess.read_err;
  bool bad_format = s_stt_sess.bad_format;
  bool server_err_frame = s_stt_sess.server_err_frame;
  bool saw_final = s_stt_sess.saw_final;
  bool online_used = s_stt_sess.online_used;
  uint32_t partial_count = s_stt_sess.partial_count;
  size_t bytes_sent = s_stt_sess.bytes_sent;
  uint32_t chunks_sent = s_stt_sess.chunks_sent;
  int64_t t_begin_ms = s_stt_sess.t_begin_ms;
  char *final_text = s_stt_sess.final_text;
  s_stt_sess.final_text = NULL;
  s_stt_sess.active = false;
  s_stt_sess.worker_busy = false;
  xSemaphoreGive(s_stt_mutex);

  if (sess_aborted || s_ask_abort) {
    free(final_text);
    return ESP_ERR_INVALID_STATE;
  }

  bool empty_text = is_blank_str(final_text);
  bool stream_ok = (open_err == ESP_OK && !write_err && !read_err &&
                    http_status == 200 && !bad_format && !server_err_frame &&
                    saw_final && !empty_text);

  if (stream_ok) {
    strlcpy(out_text, final_text, out_text_len);
    free(final_text);
    int64_t now = esp_timer_get_time() / 1000;
    ESP_LOGI(TAG,
             "stream /stt ok: post_vad=%lld ms total=%lld ms sent=%u B "
             "(%u chunks) partials=%u online=%d",
             (long long)(now - t_finish_ms), (long long)(now - t_begin_ms),
             (unsigned)bytes_sent, (unsigned)chunks_sent,
             (unsigned)partial_count, (int)online_used);
    return ESP_OK;
  }

  free(final_text);
  ESP_LOGW(TAG,
           "stream /stt fallback -> legacy /stt (open=%s status=%d "
           "write_err=%d read_err=%d bad_fmt=%d srv_err=%d final=%d empty=%d)",
           esp_err_to_name(open_err), http_status, (int)write_err,
           (int)read_err, (int)bad_format, (int)server_err_frame,
           (int)saw_final, (int)empty_text);
  return voice_gateway_stt_legacy(pcm, sample_count, sample_rate, out_text,
                                  out_text_len);
}

static char *build_ask_request_json(const char *user_text, bool stream_mode) {
  cJSON *req = cJSON_CreateObject();
  if (req == NULL) return NULL;
  cJSON_AddStringToObject(req, "text", user_text);
  if (stream_mode) {
    cJSON_AddNumberToObject(req, "stream", 1);
  }
  cJSON *hist = cJSON_AddArrayToObject(req, "history");
  for (size_t i = 0; i < s_history_count; i++) {
    cJSON *item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "role", s_history[i].role);
    cJSON_AddStringToObject(item, "content", s_history[i].content);
    cJSON_AddItemToArray(hist, item);
  }
  char *req_str = cJSON_PrintUnformatted(req);
  cJSON_Delete(req);
  return req_str;
}

static bool decode_b64_mp3(const char *b64_str, uint8_t **out_mp3,
                           size_t *out_len) {
  *out_mp3 = NULL;
  *out_len = 0;
  if (b64_str == NULL || b64_str[0] == '\0') return false;

  size_t b64_len = strlen(b64_str);
  size_t max_out = (b64_len * 3) / 4 + 4;
  uint8_t *mp3 =
      heap_caps_malloc(max_out, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (mp3 == NULL) {
    mp3 = malloc(max_out);
  }
  if (mp3 == NULL) {
    ESP_LOGE(TAG, "OOM allocating MP3 buffer (%u bytes)", (unsigned)max_out);
    return false;
  }

  size_t dec_len = 0;
  int rc = mbedtls_base64_decode(mp3, max_out, &dec_len,
                                 (const unsigned char *)b64_str, b64_len);
  if (rc != 0 || dec_len == 0) {
    ESP_LOGE(TAG, "base64 decode failed: %d", rc);
    free(mp3);
    return false;
  }
  *out_mp3 = mp3;
  *out_len = dec_len;
  return true;
}

uint32_t voice_gateway_clear_audio_queue(QueueHandle_t audio_queue,
                                         size_t *out_drained_bytes) {
  if (out_drained_bytes) *out_drained_bytes = 0;
  if (audio_queue == NULL) return 0;

  uint32_t count = 0;
  size_t bytes = 0;
  voice_audio_chunk_t pending;
  while (xQueueReceive(audio_queue, &pending, 0) == pdTRUE) {
    free(pending.sentence_text);
    if (pending.mp3_data != NULL) {
      bytes += pending.mp3_len;
      free(pending.mp3_data);
      count++;
    }
  }
  if (out_drained_bytes) *out_drained_bytes = bytes;
  return count;
}

typedef struct {
  const char *user_text;
  QueueHandle_t audio_queue;
  int64_t t0_ms;
  char *line_buf;
  size_t line_len;
  size_t line_cap;
  int http_status;
  bool ctype_is_ndjson;
  bool not_ndjson;
  bool parse_error;
  bool stream_error;
  bool saw_done;
  bool filtered_noise;
  bool skip_followup;
  bool history_updated;
  bool first_chunk_logged;
  uint32_t enqueued_chunks;
  size_t total_mp3_bytes;
  char *reply_text;
} stream_ask_ctx_t;

static void stream_ctx_cleanup(stream_ask_ctx_t *st) {
  free(st->line_buf);
  st->line_buf = NULL;
  st->line_len = 0;
  st->line_cap = 0;
  free(st->reply_text);
  st->reply_text = NULL;
}

static bool stream_line_append(stream_ask_ctx_t *st, const char *data,
                               size_t n) {
  if (n == 0) return true;
  if (st->line_len + n + 1 > MAX_NDJSON_LINE_BYTES) {
    ESP_LOGW(TAG, "NDJSON line exceeded %u bytes cap",
             (unsigned)MAX_NDJSON_LINE_BYTES);
    return false;
  }
  if (st->line_len + n + 1 > st->line_cap) {
    size_t new_cap = st->line_cap ? st->line_cap * 2 : INIT_NDJSON_LINE_BYTES;
    while (new_cap < st->line_len + n + 1) {
      new_cap *= 2;
    }
    if (new_cap > MAX_NDJSON_LINE_BYTES) {
      new_cap = MAX_NDJSON_LINE_BYTES;
    }
    char *nbuf = heap_caps_realloc(st->line_buf, new_cap,
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (nbuf == NULL) {
      nbuf = realloc(st->line_buf, new_cap);
    }
    if (nbuf == NULL) {
      ESP_LOGE(TAG, "OOM growing NDJSON line buffer (%u bytes)",
               (unsigned)new_cap);
      return false;
    }
    st->line_buf = nbuf;
    st->line_cap = new_cap;
  }
  memcpy(st->line_buf + st->line_len, data, n);
  st->line_len += n;
  st->line_buf[st->line_len] = '\0';
  return true;
}

static void stream_handle_ndjson_line(stream_ask_ctx_t *st, char *raw_line) {
  char *line = raw_line;
  while (*line == ' ' || *line == '\t' || *line == '\r') {
    line++;
  }
  size_t len = strlen(line);
  while (len > 0 &&
         (line[len - 1] == ' ' || line[len - 1] == '\t' ||
          line[len - 1] == '\r')) {
    line[--len] = '\0';
  }
  if (len == 0) return;

  if (line[0] != '{') {
    st->not_ndjson = true;
    return;
  }

  cJSON *root = cJSON_Parse(line);
  if (root == NULL || !cJSON_IsObject(root)) {
    ESP_LOGW(TAG, "NDJSON line JSON parse failed");
    st->not_ndjson = true;
    if (root) cJSON_Delete(root);
    return;
  }

  const cJSON *jtype = cJSON_GetObjectItemCaseSensitive(root, "type");
  if (!cJSON_IsString(jtype) || jtype->valuestring == NULL) {
    ESP_LOGW(TAG, "response JSON has no 'type' field (not NDJSON)");
    st->not_ndjson = true;
    cJSON_Delete(root);
    return;
  }

  const char *type = jtype->valuestring;
  if (strcmp(type, "chunk") == 0) {
    const cJSON *jreset = cJSON_GetObjectItemCaseSensitive(root, "reset");
    if (cJSON_IsBool(jreset) && cJSON_IsTrue(jreset)) {
      size_t drained_bytes = 0;
      uint32_t drained =
          voice_gateway_clear_audio_queue(st->audio_queue, &drained_bytes);
      st->enqueued_chunks =
          (drained >= st->enqueued_chunks) ? 0 : (st->enqueued_chunks - drained);
      st->total_mp3_bytes = (drained_bytes >= st->total_mp3_bytes)
                                ? 0
                                : (st->total_mp3_bytes - drained_bytes);
      ESP_LOGW(TAG, "stream chunk reset=true: cleared %u unplayed chunk(s)",
               (unsigned)drained);
    }

    const cJSON *jseq = cJSON_GetObjectItemCaseSensitive(root, "seq");
    int seq = cJSON_IsNumber(jseq) ? jseq->valueint : (int)st->enqueued_chunks;
    const cJSON *jtok = cJSON_GetObjectItemCaseSensitive(root, "tts_ok");
    const cJSON *jb64 = cJSON_GetObjectItemCaseSensitive(root, "audio_b64");
    bool tok = cJSON_IsBool(jtok) && cJSON_IsTrue(jtok);

    if (tok && cJSON_IsString(jb64) && jb64->valuestring != NULL &&
        jb64->valuestring[0] != '\0') {
      uint8_t *mp3 = NULL;
      size_t dec_len = 0;
      if (decode_b64_mp3(jb64->valuestring, &mp3, &dec_len)) {
        const cJSON *jtext = cJSON_GetObjectItemCaseSensitive(root, "text");
        char *sent_text = NULL;
        if (cJSON_IsString(jtext) && jtext->valuestring != NULL &&
            jtext->valuestring[0] != '\0') {
          sent_text = strdup(jtext->valuestring);
        }
        voice_audio_chunk_t chunk = {
            .mp3_data = mp3,
            .mp3_len = dec_len,
            .sentence_text = sent_text,
            .seq = seq,
            .is_eof = false,
        };
        bool queued = false;
        int64_t deadline_ms =
            (esp_timer_get_time() / 1000) + STREAM_QUEUE_SEND_TIMEOUT_MS;
        while (!s_ask_abort) {
          if (xQueueSend(st->audio_queue, &chunk, pdMS_TO_TICKS(100)) ==
              pdTRUE) {
            queued = true;
            break;
          }
          if ((esp_timer_get_time() / 1000) >= deadline_ms) {
            break;
          }
        }
        if (queued) {
          st->enqueued_chunks++;
          st->total_mp3_bytes += dec_len;
          if (!st->first_chunk_logged) {
            st->first_chunk_logged = true;
            int64_t ttfa_ms = (esp_timer_get_time() / 1000) - st->t0_ms;
            ESP_LOGI(TAG, "stream first chunk seq=%d queued in %lld ms (%u B)",
                     seq, (long long)ttfa_ms, (unsigned)dec_len);
          } else {
            ESP_LOGI(TAG, "stream chunk seq=%d queued (%u B)", seq,
                     (unsigned)dec_len);
          }
        } else {
          if (s_ask_abort) {
            ESP_LOGI(TAG, "stream /ask aborted while queuing seq=%d", seq);
          } else {
            ESP_LOGE(TAG, "audio_queue send timeout on seq=%d", seq);
          }
          free(mp3);
          free(sent_text);
          st->stream_error = true;
        }
      }
    }
  } else if (strcmp(type, "done") == 0) {
    st->saw_done = true;
    const cJSON *jlane = cJSON_GetObjectItemCaseSensitive(root, "lane");
    if (cJSON_IsString(jlane) && jlane->valuestring != NULL) {
      if (strcmp(jlane->valuestring, "filtered") == 0) {
        st->filtered_noise = true;
      } else if (strcmp(jlane->valuestring, "song") == 0) {
        st->skip_followup = true;
      }
    }
    const cJSON *jrt = cJSON_GetObjectItemCaseSensitive(root, "reply_text");
    if (cJSON_IsString(jrt) && jrt->valuestring != NULL) {
      free(st->reply_text);
      st->reply_text = strdup(jrt->valuestring);
      if (!st->history_updated && st->reply_text != NULL &&
          st->reply_text[0] != '\0') {
        history_push("user", st->user_text);
        history_push("assistant", st->reply_text);
        st->history_updated = true;
      }
    }
  } else if (strcmp(type, "error") == 0) {
    const cJSON *jerr = cJSON_GetObjectItemCaseSensitive(root, "error");
    ESP_LOGE(TAG, "stream /ask error frame: %s",
             (cJSON_IsString(jerr) && jerr->valuestring) ? jerr->valuestring
                                                         : "unknown");
    st->stream_error = true;
  }

  cJSON_Delete(root);
}

static esp_err_t http_stream_event_handler(esp_http_client_event_t *evt) {
  stream_ask_ctx_t *st = (stream_ask_ctx_t *)evt->user_data;
  if (st == NULL) return ESP_OK;

  if (s_ask_abort) {
    st->stream_error = true;
    return ESP_ERR_INVALID_STATE;
  }

  if (evt->event_id == HTTP_EVENT_ON_HEADER) {
    if (evt->header_key != NULL && evt->header_value != NULL &&
        strcasecmp(evt->header_key, "Content-Type") == 0) {
      if (contains_icase(evt->header_value, "ndjson")) {
        st->ctype_is_ndjson = true;
      } else if (contains_icase(evt->header_value, "html")) {
        st->not_ndjson = true;
      }
    }
    return ESP_OK;
  }

  if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data != NULL &&
      evt->data_len > 0) {
    int status = esp_http_client_get_status_code(evt->client);
    st->http_status = status;
    if (status != 200 || st->not_ndjson || st->parse_error ||
        st->stream_error || st->saw_done) {
      return ESP_OK;
    }

    const char *p = (const char *)evt->data;
    size_t rem = (size_t)evt->data_len;
    while (rem > 0) {
      if (st->line_len == 0) {
        while (rem > 0 &&
               (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
          p++;
          rem--;
        }
        if (rem == 0) break;
        if (*p != '{') {
          st->not_ndjson = true;
          break;
        }
      }

      const char *nl = (const char *)memchr(p, '\n', rem);
      if (nl == NULL) {
        if (!stream_line_append(st, p, rem)) {
          st->not_ndjson = true;
        }
        break;
      }

      size_t seg_len = (size_t)(nl - p);
      if (!stream_line_append(st, p, seg_len)) {
        st->not_ndjson = true;
        break;
      }

      if (st->line_len > 0) {
        stream_handle_ndjson_line(st, st->line_buf);
      }
      st->line_len = 0;
      if (st->line_buf != NULL) {
        st->line_buf[0] = '\0';
      }

      p = nl + 1;
      rem -= (seg_len + 1);

      if (s_ask_abort) {
        st->stream_error = true;
        return ESP_ERR_INVALID_STATE;
      }
      if (st->not_ndjson || st->parse_error || st->stream_error ||
          st->saw_done) {
        break;
      }
    }
  }
  return ESP_OK;
}

static esp_err_t voice_gateway_ask_legacy(const char *user_text,
                                          QueueHandle_t audio_queue,
                                          voice_ask_reply_t *out) {
  if (s_ask_abort) {
    return ESP_ERR_INVALID_STATE;
  }
  char *req_str = build_ask_request_json(user_text, false);
  if (req_str == NULL) return ESP_ERR_NO_MEM;

  char url[240];
  snprintf(url, sizeof(url), "%s/ask", voice_config_get_url());

  resp_buf_t resp = {0};
  int status = 0;
  esp_err_t err =
      do_https_post(url, "application/json", (const uint8_t *)req_str,
                    strlen(req_str), CONFIG_VOICE_GATEWAY_TIMEOUT_MS, &status,
                    &resp);
  free(req_str);

  if (s_ask_abort) {
    resp_buf_free(&resp);
    return ESP_ERR_INVALID_STATE;
  }
  if (err != ESP_OK) {
    resp_buf_free(&resp);
    return err;
  }

  cJSON *root = cJSON_Parse(resp.buf ? resp.buf : "");
  resp_buf_free(&resp);
  if (root == NULL) {
    ESP_LOGE(TAG, "/ask returned invalid JSON");
    return ESP_FAIL;
  }

  const cJSON *rt = cJSON_GetObjectItemCaseSensitive(root, "reply_text");
  const cJSON *tok = cJSON_GetObjectItemCaseSensitive(root, "tts_ok");
  const cJSON *b64 = cJSON_GetObjectItemCaseSensitive(root, "audio_b64");
  const cJSON *jlane = cJSON_GetObjectItemCaseSensitive(root, "lane");

  if (cJSON_IsString(jlane) && jlane->valuestring != NULL) {
    if (strcmp(jlane->valuestring, "filtered") == 0) {
      out->filtered_noise = true;
    } else if (strcmp(jlane->valuestring, "song") == 0) {
      out->skip_followup = true;
    }
  }
  if (cJSON_IsString(rt) && rt->valuestring != NULL) {
    out->reply_text = strdup(rt->valuestring);
  }
  out->tts_ok = cJSON_IsBool(tok) && cJSON_IsTrue(tok);
  out->streamed = false;

  if (out->tts_ok && cJSON_IsString(b64) && b64->valuestring != NULL &&
      b64->valuestring[0] != '\0') {
    uint8_t *mp3 = NULL;
    size_t dec_len = 0;
    if (decode_b64_mp3(b64->valuestring, &mp3, &dec_len)) {
      if (audio_queue != NULL) {
        char *sent_text = NULL;
        if (out->reply_text != NULL && out->reply_text[0] != '\0') {
          sent_text = strdup(out->reply_text);
        }
        voice_audio_chunk_t chunk = {
            .mp3_data = mp3,
            .mp3_len = dec_len,
            .sentence_text = sent_text,
            .seq = 0,
            .is_eof = false,
        };
        bool queued = false;
        int64_t deadline_ms =
            (esp_timer_get_time() / 1000) + STREAM_QUEUE_SEND_TIMEOUT_MS;
        while (!s_ask_abort) {
          if (xQueueSend(audio_queue, &chunk, pdMS_TO_TICKS(100)) == pdTRUE) {
            queued = true;
            break;
          }
          if ((esp_timer_get_time() / 1000) >= deadline_ms) {
            break;
          }
        }
        if (queued) {
          out->mp3_data = NULL;
          out->mp3_len = dec_len;
          out->chunks = 1;
        } else {
          if (s_ask_abort) {
            ESP_LOGI(TAG, "legacy /ask aborted while queuing chunk");
            free(mp3);
            free(sent_text);
            cJSON_Delete(root);
            voice_gateway_free_reply(out);
            return ESP_ERR_INVALID_STATE;
          }
          ESP_LOGE(TAG, "audio_queue send timeout on legacy /ask");
          free(mp3);
          free(sent_text);
          out->tts_ok = false;
        }
      } else {
        out->mp3_data = mp3;
        out->mp3_len = dec_len;
        out->chunks = 1;
      }
    } else {
      out->tts_ok = false;
    }
  } else {
    out->tts_ok = false;
  }

  if (out->reply_text != NULL && out->reply_text[0] != '\0') {
    history_push("user", user_text);
    history_push("assistant", out->reply_text);
  }

  cJSON_Delete(root);
  return ESP_OK;
}

esp_err_t voice_gateway_ask(const char *user_text, QueueHandle_t audio_queue,
                            voice_ask_reply_t *out) {
  if (user_text == NULL || user_text[0] == '\0' || out == NULL) {
    return ESP_ERR_INVALID_ARG;
  }
  memset(out, 0, sizeof(*out));
  if (!voice_config_has_token()) {
    return ESP_ERR_INVALID_STATE;
  }
  if (s_ask_abort) {
    return ESP_ERR_INVALID_STATE;
  }

  history_clear_if_expired();

  if (audio_queue == NULL) {
    return voice_gateway_ask_legacy(user_text, NULL, out);
  }

  char *req_str = build_ask_request_json(user_text, true);
  if (req_str == NULL) return ESP_ERR_NO_MEM;

  char url[240];
  snprintf(url, sizeof(url), "%s/ask?stream=1", voice_config_get_url());

  stream_ask_ctx_t st = {
      .user_text = user_text,
      .audio_queue = audio_queue,
      .t0_ms = esp_timer_get_time() / 1000,
  };

  esp_http_client_config_t cfg = {
      .url = url,
      .method = HTTP_METHOD_POST,
      .timeout_ms = CONFIG_VOICE_GATEWAY_TIMEOUT_MS,
      .crt_bundle_attach = esp_crt_bundle_attach,
      .event_handler = http_stream_event_handler,
      .user_data = &st,
      .buffer_size = 4096,
      .buffer_size_tx = 4096,
  };
  esp_http_client_handle_t client = esp_http_client_init(&cfg);
  if (client == NULL) {
    free(req_str);
    return voice_gateway_ask_legacy(user_text, audio_queue, out);
  }

  esp_http_client_set_header(client, "Content-Type", "application/json");
  esp_http_client_set_header(client, "X-Voice-Token", voice_config_get_token());
  esp_http_client_set_post_field(client, req_str, (int)strlen(req_str));

  esp_err_t err = esp_http_client_perform(client);
  int status = esp_http_client_get_status_code(client);
  esp_http_client_cleanup(client);
  free(req_str);

  if (s_ask_abort) {
    voice_gateway_clear_audio_queue(audio_queue, NULL);
    stream_ctx_cleanup(&st);
    ESP_LOGI(TAG, "stream /ask aborted by user");
    return ESP_ERR_INVALID_STATE;
  }

  if (status == 200 && !st.not_ndjson && !st.parse_error && !st.stream_error &&
      !st.saw_done && st.line_len > 0 && st.line_buf != NULL) {
    stream_handle_ndjson_line(&st, st.line_buf);
  }

  bool stream_ok = (status == 200 && !st.not_ndjson && !st.parse_error &&
                    !st.stream_error && st.saw_done);
  if (stream_ok) {
    out->reply_text = st.reply_text;
    st.reply_text = NULL;
    out->mp3_data = NULL;
    out->mp3_len = st.total_mp3_bytes;
    out->chunks = st.enqueued_chunks;
    out->streamed = true;
    out->tts_ok = (st.enqueued_chunks > 0);
    out->filtered_noise = st.filtered_noise;
    out->skip_followup = st.skip_followup;
    stream_ctx_cleanup(&st);
    return ESP_OK;
  }

  voice_gateway_clear_audio_queue(audio_queue, NULL);
  ESP_LOGW(TAG,
           "stream /ask fallback -> legacy /ask (err=%s status=%d ndjson=%d "
           "parse_err=%d stream_err=%d done=%d)",
           esp_err_to_name(err), status, (int)!st.not_ndjson,
           (int)st.parse_error, (int)st.stream_error, (int)st.saw_done);
  stream_ctx_cleanup(&st);
  return voice_gateway_ask_legacy(user_text, audio_queue, out);
}

void voice_gateway_free_reply(voice_ask_reply_t *reply) {
  if (reply == NULL) return;
  free(reply->reply_text);
  free(reply->mp3_data);
  memset(reply, 0, sizeof(*reply));
}
