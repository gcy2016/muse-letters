// Streaming MP3 player: producer/consumer with a large PSRAM ring buffer.
// Producer downloads HTTP(S) into the ring; consumer decodes MP3 -> speaker
// via audio_hal.  A 2 MB ring + 256 KB prebuffer absorbs both LAN bursts
// and WAN jitter, and a transient read error no longer ends playback.
// (Ported from the hk-music test firmware's player.c; output calls retargeted
// from audio_out_* to the voice terminal's audio_hal_spk_*.)
#include "music_player.h"

#include <stdlib.h>
#include <string.h>

#include "audio_hal.h"
#include "decoder/impl/esp_mp3_dec.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "nvs.h"
#include <stdarg.h>
#include "lwip/netdb.h"
#include "lwip/inet.h"

static const char *TAG = "music";

#define RING_CAP (2 * 1024 * 1024)
#define PREBUF_BYTES (512 * 1024)
#define IN_CAP (48 * 1024)
#define OUT_INIT_CAP (16 * 1024)
#define URL_CAP 640

static char s_url[URL_CAP];
static volatile bool s_stop = false;
static volatile bool s_playing = false;
static StreamBufferHandle_t s_ring = NULL;
static volatile bool s_prod_done = false;
static volatile uint32_t s_downloaded = 0;
static volatile uint32_t s_total_bytes = 0;
static char s_last_err[128] = "";

static void set_err(const char *fmt, ...) {
  char buf[sizeof(s_last_err)];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  strlcpy(s_last_err, buf, sizeof(s_last_err));
}

const char *music_last_error(void) { return s_last_err; }
uint32_t music_total_bytes(void) { return s_total_bytes; }

uint32_t music_downloaded_bytes(void) { return s_downloaded; }

static volatile int s_vol = 100;

// Wake pad (parameters ear-tuned by the user 2026-12-02): 0.5 s of pink
// noise at ~0.05 FS before content whenever the speaker has been idle for
// >= 15 s. The pad itself is largely swallowed by the amp waking up, which
// is exactly its job; content then starts intact at full volume.
#define WAKE_PAD_MS 500
#define WAKE_PAD_AMP 0.05f
#define WAKE_PAD_IDLE_MS 15000
static int64_t s_last_end_ms = -WAKE_PAD_IDLE_MS;

static uint32_t s_rng_state = 0x2545F491u;
static float s_pink_b0 = 0, s_pink_b1 = 0, s_pink_b2 = 0;
static float pink_noise_sample(void) {
  // Paul Kellett's pink filter over LCG white noise.
  s_rng_state = s_rng_state * 1664525u + 1013904223u;
  float white = (float)(int32_t)s_rng_state / 2147483648.0f;
  s_pink_b0 = 0.99765f * s_pink_b0 + white * 0.0990460f;
  s_pink_b1 = 0.96300f * s_pink_b1 + white * 0.2965164f;
  s_pink_b2 = 0.57000f * s_pink_b2 + white * 1.0526913f;
  return (s_pink_b0 + s_pink_b1 + s_pink_b2 + white * 0.1848f) * 0.5f;
}

static void play_wake_pad(int rate, int ch, int vol) {
  if (rate <= 0) return;
  if (ch <= 0) ch = 1;
  size_t total = (size_t)rate * WAKE_PAD_MS / 1000;
  size_t edge = (size_t)rate / 100;  // 10 ms fades against clicks
  static int16_t buf[2048];
  size_t done = 0;
  while (done < total && !s_stop) {
    size_t chunk = total - done;
    if (chunk > 1024) chunk = 1024;
    for (size_t f = 0; f < chunk; f++) {
      size_t pos = done + f;
      float g = 1.0f;
      if (pos < edge) g = (float)pos / (float)edge;
      else if (pos >= total - edge) g = (float)(total - pos) / (float)edge;
      float v = pink_noise_sample() * WAKE_PAD_AMP * g * 32767.0f;
      if (vol != 100) v *= (float)vol / 100.0f;
      if (v > 32767.0f) v = 32767.0f;
      if (v < -32768.0f) v = -32768.0f;
      for (int c = 0; c < ch; c++) buf[f * ch + c] = (int16_t)v;
    }
    audio_hal_spk_write(buf, chunk * (size_t)ch, 1000);
    done += chunk;
  }
}
static bool s_vol_loaded = false;

static void vol_load(void) {
  nvs_handle_t h;
  if (nvs_open("musiccfg", NVS_READONLY, &h) == ESP_OK) {
    uint8_t v = 0;
    if (nvs_get_u8(h, "vol", &v) == ESP_OK && v <= 100) s_vol = v;
    nvs_close(h);
  }
  s_vol_loaded = true;
}

int music_volume(void) { return s_vol; }

void music_set_volume(int pct) {
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  s_vol = pct;
  nvs_handle_t h;
  if (nvs_open("musiccfg", NVS_READWRITE, &h) == ESP_OK) {
    nvs_set_u8(h, "vol", (uint8_t)pct);
    nvs_commit(h);
    nvs_close(h);
  }
}

const char *music_current_url(void) { return s_url; }

static void producer_task(void *arg) {
  (void)arg;
  int64_t total = -1;
  int reconnects = 0;
  uint8_t tmp[4096];
  // Pre-resolve the host so a DNS failure is visible by name in the
  // status report instead of a silent no-start (the box only ever used
  // IP-literal URLs before cloud playback).
  {
    const char *p = strstr(s_url, "://");
    p = p ? p + 3 : s_url;
    char host[128];
    size_t hi = 0;
    while (p[hi] && p[hi] != '/' && p[hi] != ':' && hi < sizeof(host) - 1) {
      host[hi] = p[hi];
      hi++;
    }
    host[hi] = 0;
    struct addrinfo hints = {0};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = NULL;
    int gai = getaddrinfo(host, NULL, &hints, &res);
    if (gai != 0 || res == NULL) {
      set_err("dns fail %s (%d)", host, gai);
      ESP_LOGW(TAG, "dns resolve failed for %s: %d", host, gai);
    } else {
      struct sockaddr_in *sin = (struct sockaddr_in *)res->ai_addr;
      ESP_LOGI(TAG, "dns %s -> %s", host, inet_ntoa(sin->sin_addr));
      freeaddrinfo(res);
    }
  }
  while (!s_stop) {
    esp_http_client_config_t cfg = {
        .url = s_url,
        .timeout_ms = 10000,
        .buffer_size = 8192,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
      ESP_LOGE(TAG, "http init failed");
      break;
    }
    if (s_downloaded > 0) {
      char range[48];
      snprintf(range, sizeof(range), "bytes=%u-", (unsigned)s_downloaded);
      esp_http_client_set_header(client, "Range", range);
    }
    bool session_ok = false;
    bool finished = false;
    esp_err_t err = esp_http_client_open(client, 0);
    if (err == ESP_OK) {
      esp_http_client_fetch_headers(client);
      int status = esp_http_client_get_status_code(client);
      int64_t clen = esp_http_client_get_content_length(client);
      if (s_downloaded == 0) {
        if (status == 200) {
          session_ok = true;
          if (clen > 0) total = clen;
        }
      } else if (status == 206) {
        session_ok = true;
      }
      if (!session_ok) {
        if (s_downloaded > 0 && status == 200) {
          set_err("server ignored Range at %u", (unsigned)s_downloaded);
          ESP_LOGW(TAG, "server ignored Range at %u bytes, giving up",
                   (unsigned)s_downloaded);
          esp_http_client_close(client);
          esp_http_client_cleanup(client);
          s_prod_done = true;
          vTaskDelete(NULL);
        }
        set_err("http %d at %u", status, (unsigned)s_downloaded);
        ESP_LOGW(TAG, "http status %d at %u bytes", status,
                 (unsigned)s_downloaded);
      } else if (total > 0) {
        s_total_bytes = (uint32_t)total;
      }
    } else {
      set_err("open %s at %u", esp_err_to_name(err), (unsigned)s_downloaded);
      ESP_LOGW(TAG, "http open failed: %s", esp_err_to_name(err));
    }
    if (session_ok) {
      int err_streak = 0;
      int64_t last_progress_ms = esp_timer_get_time() / 1000;
      while (!s_stop) {
        if (esp_timer_get_time() / 1000 - last_progress_ms > 15000) {
          // No new bytes for 15 s: the old code waited here forever
          // when a server held the socket open without sending, which
          // wedged the whole player until an explicit stop.
          set_err("stall at %u", (unsigned)s_downloaded);
          ESP_LOGW(TAG, "download stalled at %u bytes", (unsigned)s_downloaded);
          break;
        }
        int r = esp_http_client_read(client, (char *)tmp, sizeof(tmp));
        if (r > 0) {
          err_streak = 0;
          reconnects = 0;
          last_progress_ms = esp_timer_get_time() / 1000;
          size_t off = 0;
          int send_stall = 0;
          while (off < (size_t)r && !s_stop) {
            size_t sent = xStreamBufferSend(s_ring, tmp + off, (size_t)r - off,
                                            pdMS_TO_TICKS(500));
            off += sent;
            if (sent == 0) {
              if (++send_stall > 30) {
                set_err("ring blocked at %u", (unsigned)s_downloaded);
                ESP_LOGW(TAG, "ring buffer blocked, aborting session");
                s_stop = true;
                break;
              }
            } else {
              send_stall = 0;
              last_progress_ms = esp_timer_get_time() / 1000;
            }
          }
          s_downloaded += (uint32_t)r;
          if (total > 0 && (int64_t)s_downloaded >= total) {
            finished = true;
            break;
          }
        } else if (r == 0) {
          if (esp_http_client_is_complete_data_received(client)) {
            finished = true;
            break;
          }
          vTaskDelay(pdMS_TO_TICKS(20));
        } else {
          if (++err_streak > 25) {
            ESP_LOGW(TAG, "connection lost at %u bytes",
                     (unsigned)s_downloaded);
            break;
          }
          vTaskDelay(pdMS_TO_TICKS(200));
        }
      }
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    if (finished || s_stop) break;
    if (total > 0 && (int64_t)s_downloaded >= total) break;
    if (++reconnects > 40) {
      set_err("reconnects exhausted at %u", (unsigned)s_downloaded);
      ESP_LOGW(TAG, "too many reconnects, ending download at %u bytes",
               (unsigned)s_downloaded);
      break;
    }
    ESP_LOGI(TAG, "reconnecting at %u bytes (attempt %d)",
             (unsigned)s_downloaded, reconnects);
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
  ESP_LOGI(TAG, "download finished: %u bytes", (unsigned)s_downloaded);
  if (total > 0 && (int64_t)s_downloaded >= total) set_err("");
  s_prod_done = true;
  vTaskDelete(NULL);
}

static void player_task(void *arg) {
  (void)arg;
  s_playing = true;
  ESP_LOGI(TAG, "play: %s", s_url);

  s_ring = xStreamBufferCreateWithCaps(RING_CAP, 1,
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (s_ring == NULL) {
    ESP_LOGE(TAG, "no mem for ring buffer");
    s_playing = false;
    vTaskDelete(NULL);
  }
  s_prod_done = false;
  s_downloaded = 0;
  if (xTaskCreate(producer_task, "prod", 8192, NULL, 4, NULL) != pdPASS) {
    ESP_LOGE(TAG, "producer start failed");
    vStreamBufferDeleteWithCaps(s_ring);
    s_ring = NULL;
    s_playing = false;
    vTaskDelete(NULL);
  }

  // Prebuffer: let the ring fill a bit before the first frame is decoded.
  while (!s_stop && !s_prod_done &&
         xStreamBufferBytesAvailable(s_ring) < PREBUF_BYTES) {
    vTaskDelay(pdMS_TO_TICKS(20));
  }

  void *dec = NULL;
  uint8_t *inbuf = NULL;
  uint8_t *out_buf = NULL;
  if (esp_mp3_dec_open(NULL, 0, &dec) != ESP_AUDIO_ERR_OK || dec == NULL) {
    ESP_LOGE(TAG, "mp3 dec open failed");
    goto cleanup_all;
  }
  inbuf = heap_caps_malloc(IN_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  out_buf = heap_caps_malloc(OUT_INIT_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (inbuf == NULL || out_buf == NULL) {
    ESP_LOGE(TAG, "no mem for buffers");
    goto cleanup_all;
  }
  {
    size_t out_cap = OUT_INIT_CAP;
    size_t in_len = 0;
    bool src_done = false;
    bool format_set = false;
    bool pad_done = false;
    uint32_t cur_rate = 0;
    uint8_t cur_ch = 0;

    while (!s_stop) {
      // Refill the decode input from the ring.
      if (in_len < IN_CAP) {
        size_t got = xStreamBufferReceive(s_ring, inbuf + in_len,
                                          IN_CAP - in_len, pdMS_TO_TICKS(200));
        if (got > 0) {
          in_len += got;
        } else if (s_prod_done &&
                   xStreamBufferBytesAvailable(s_ring) == 0) {
          src_done = true;
        }
      }
      if (in_len == 0) {
        if (src_done) break;
        continue;
      }

      // Decode as much as possible from the buffer.
      bool progress = false;
      while (in_len > 0 && !s_stop) {
        esp_audio_dec_in_raw_t raw = {
            .buffer = inbuf,
            .len = (uint32_t)in_len,
            .consumed = 0,
            .frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE,
        };
        esp_audio_dec_out_frame_t frame = {
            .buffer = out_buf,
            .len = (uint32_t)out_cap,
            .needed_size = 0,
            .decoded_size = 0,
        };
        esp_audio_dec_info_t info = {0};
        esp_audio_err_t derr = esp_mp3_dec_decode(dec, &raw, &frame, &info);
        if (derr == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH &&
            frame.needed_size > out_cap) {
          uint8_t *nbuf = heap_caps_realloc(
              out_buf, frame.needed_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
          if (nbuf == NULL) {
            ESP_LOGE(TAG, "no mem for decode buffer");
            goto cleanup_all;
          }
          out_buf = nbuf;
          out_cap = frame.needed_size;
          continue;
        }
        if (raw.consumed > in_len) raw.consumed = (uint32_t)in_len;
        if (raw.consumed > 0) {
          in_len -= raw.consumed;
          if (in_len > 0) memmove(inbuf, inbuf + raw.consumed, in_len);
          progress = true;
        }
        if (derr != ESP_AUDIO_ERR_OK) {
          if (raw.consumed == 0) {
            if (in_len > 16 && !src_done && in_len < IN_CAP) {
              break;  // need more data to resync
            }
            if (in_len > 1) {  // skip a byte to resync
              in_len -= 1;
              memmove(inbuf, inbuf + 1, in_len);
              progress = true;
              continue;
            }
            break;
          }
          continue;
        }
        if (frame.decoded_size > 0) {
          progress = true;
          if (info.sample_rate > 0 &&
              (!format_set || info.sample_rate != cur_rate ||
               info.channel != cur_ch)) {
            if (audio_hal_spk_set_format(info.sample_rate, info.channel) ==
                ESP_OK) {
              format_set = true;
              cur_rate = info.sample_rate;
              cur_ch = info.channel;
            }
          }
          if (format_set) {
            if (!pad_done) {
              pad_done = true;
              if (esp_timer_get_time() / 1000 - s_last_end_ms >=
                  WAKE_PAD_IDLE_MS) {
                play_wake_pad(cur_rate, cur_ch ? cur_ch : 1, s_vol);
              }
            }
            // Content itself is plain direct output (user decision
            // 2026-12-02): no tone, no silence, no fade-in in the content;
            // only the short pink-noise wake pad above precedes it.
            int vol = s_vol;
            if (vol != 100) {
              int16_t *pcm = (int16_t *)out_buf;
              size_t n = frame.decoded_size / sizeof(int16_t);
              for (size_t i = 0; i < n; i++) {
                pcm[i] = (int16_t)(((int32_t)pcm[i] * vol) / 100);
              }
            }
            audio_hal_spk_write((const int16_t *)out_buf,
                                frame.decoded_size / sizeof(int16_t), 1000);
          }
        }
        if (raw.consumed == 0 && frame.decoded_size == 0) {
          break;
        }
      }
      if (!progress) {
        if (src_done) break;
        if (in_len >= IN_CAP) {  // full of undecodable data: drop a byte
          in_len -= 1;
          memmove(inbuf, inbuf + 1, in_len);
        }
      }
    }
  }

cleanup_all:
  s_stop = true;  // make sure the producer exits too
  // Wait for producer_task to exit before freeing s_ring (covers 10s HTTP open timeout).
  for (int i = 0; i < 300 && !s_prod_done; i++) {
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  audio_hal_spk_flush_silence();
  if (inbuf) free(inbuf);
  if (out_buf) free(out_buf);
  if (dec) esp_mp3_dec_close(dec);
  if (s_ring && s_prod_done) {
    vStreamBufferDeleteWithCaps(s_ring);
    s_ring = NULL;
  } else if (s_ring) {
    ESP_LOGW(TAG, "producer still alive on exit; keeping ring buffer intact");
  }
  ESP_LOGI(TAG, "playback stopped");
  s_last_end_ms = esp_timer_get_time() / 1000;
  s_playing = false;
  vTaskDelete(NULL);
}

esp_err_t music_play_url(const char *url) {
  if (!s_vol_loaded) vol_load();
  if (url == NULL || url[0] == 0 || strlen(url) >= URL_CAP) {
    return ESP_ERR_INVALID_ARG;
  }
  if (s_playing) {
    music_stop();
    for (int i = 0; i < 100 && s_playing; i++) {
      vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (s_playing) {
      ESP_LOGW(TAG, "previous player still stopping; refusing concurrent start");
      return ESP_ERR_INVALID_STATE;
    }
  }
  strlcpy(s_url, url, sizeof(s_url));
  s_total_bytes = 0;
  set_err("");
  s_stop = false;
  if (xTaskCreate(player_task, "music", 16384, NULL, 5, NULL) != pdPASS) {
    return ESP_ERR_NO_MEM;
  }
  return ESP_OK;
}

void music_stop(void) { s_stop = true; }

bool music_is_playing(void) { return s_playing; }
