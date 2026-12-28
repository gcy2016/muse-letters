// Streaming MP3 player: producer/consumer with a large PSRAM ring buffer.
// Producer downloads HTTP(S) into the ring; consumer decodes MP3 -> speaker
// via audio_hal.  A 2 MB ring + 256 KB prebuffer absorbs both LAN bursts
// and WAN jitter, and a transient read error no longer ends playback.
// (Ported from the hk-music test firmware's player.c; output calls retargeted
// from audio_out_* to the voice terminal's audio_hal_spk_*.)
#include "music_player.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "audio_hal.h"
#include "decoder/impl/esp_mp3_dec.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include <stdarg.h>
#include "lwip/netdb.h"
#include "lwip/inet.h"

static const char *TAG = "music";

#define RING_CAP (2 * 1024 * 1024)
#define PREBUF_BYTES (512 * 1024)
#define IN_CAP (48 * 1024)
#define OUT_INIT_CAP (16 * 1024)

typedef struct {
  char url[MUSIC_URL_CAP];
  char title[MUSIC_TITLE_CAP];
  char artist[MUSIC_ARTIST_CAP];
  uint32_t duration_sec;
} music_track_t;

static SemaphoreHandle_t s_mutex = NULL;
static char s_url[MUSIC_URL_CAP];
static char s_title[MUSIC_TITLE_CAP];
static char s_artist[MUSIC_ARTIST_CAP];
static uint32_t s_duration_sec = 0;
static volatile uint32_t s_elapsed_sec = 0;
static volatile bool s_stop = false;
static volatile bool s_paused = false;
static volatile bool s_playing = false;
static StreamBufferHandle_t s_ring = NULL;
static volatile bool s_prod_done = false;
static volatile uint32_t s_downloaded = 0;
static volatile uint32_t s_total_bytes = 0;
static char s_last_err[128] = "";

static EXT_RAM_BSS_ATTR music_track_t s_history[MUSIC_HISTORY_MAX];
static int s_hist_count = 0;
static int s_hist_idx = -1;

static void ensure_mutex(void) {
  if (s_mutex == NULL) {
    s_mutex = xSemaphoreCreateMutex();
  }
}

static void m_lock(void) {
  ensure_mutex();
  if (s_mutex != NULL) xSemaphoreTake(s_mutex, portMAX_DELAY);
}

static void m_unlock(void) {
  if (s_mutex != NULL) xSemaphoreGive(s_mutex);
}

static void set_err(const char *fmt, ...) {
  char buf[sizeof(s_last_err)];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  m_lock();
  strlcpy(s_last_err, buf, sizeof(s_last_err));
  m_unlock();
}

static int hex_val(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static void parse_title_from_url(const char *url, char *out, size_t out_cap) {
  if (out_cap == 0) return;
  out[0] = '\0';
  if (url == NULL || url[0] == '\0') {
    strlcpy(out, "未知曲目", out_cap);
    return;
  }
  const char *path = strstr(url, "://");
  path = path ? strchr(path + 3, '/') : url;
  if (path == NULL) {
    strlcpy(out, "未知曲目", out_cap);
    return;
  }
  const char *end = path + strlen(path);
  const char *q = strchr(path, '?');
  const char *h = strchr(path, '#');
  if (q && q < end) end = q;
  if (h && h < end) end = h;

  const char *last_slash = path;
  for (const char *p = path; p < end; p++) {
    if (*p == '/') last_slash = p + 1;
  }
  size_t len = (size_t)(end - last_slash);
  if (len == 0) {
    strlcpy(out, "未知曲目", out_cap);
    return;
  }
  size_t o = 0;
  for (size_t i = 0; i < len && o + 1 < out_cap; i++) {
    if (last_slash[i] == '%' && i + 2 < len) {
      int hi = hex_val(last_slash[i + 1]);
      int lo = hex_val(last_slash[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out[o++] = (char)(hi * 16 + lo);
        i += 2;
        continue;
      }
    }
    out[o++] = last_slash[i];
  }
  out[o] = '\0';
  // Strip trailing ".mp3" extension for display readability.
  if (o > 4 && strcasecmp(out + o - 4, ".mp3") == 0) {
    out[o - 4] = '\0';
  }
  if (out[0] == '\0') {
    strlcpy(out, "未知曲目", out_cap);
  }
}

const char *music_last_error(void) { return s_last_err; }
uint32_t music_total_bytes(void) { return s_total_bytes; }
uint32_t music_downloaded_bytes(void) { return s_downloaded; }
uint32_t music_elapsed_sec(void) { return s_elapsed_sec; }

// Note: legacy 0.5 s pink-noise wake pad removed in 1.4.8-voice because
// fixed 44.1 kHz I2S clock keeps DAC/amp awake and pink noise caused an
// audible static burst before voice-requested songs (AI_Corp #260).
static int64_t s_last_end_ms = 0;

int music_volume(void) { return audio_hal_get_volume(); }

void music_set_volume(int pct) { audio_hal_set_volume(pct); }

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
              if (s_paused) {
                // Consumer is intentionally paused; keep the ring full without tripping stall timeout.
                send_stall = 0;
                last_progress_ms = esp_timer_get_time() / 1000;
              } else if (++send_stall > 30) {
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
          // Once prebuffer is healthy, pace Wi-Fi downloads slightly so Core 0
          // lwIP/Wi-Fi bursts don't starve LVGL touch responsiveness.
          if (xStreamBufferBytesAvailable(s_ring) >= PREBUF_BYTES) {
            vTaskDelay(pdMS_TO_TICKS(10));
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
  if (xTaskCreatePinnedToCore(producer_task, "prod", 8192, NULL, 3, NULL, 1) !=
      pdPASS) {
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
    size_t in_pos = 0;
    size_t in_len = 0;
    bool src_done = false;
    bool format_set = false;
    bool pad_done = false;
    bool id3_checked = false;
    size_t id3_skip_rem = 0;
    bool pause_flushed = false;
    uint32_t cur_rate = 0;
    uint8_t cur_ch = 0;
    uint64_t decoded_frames = 0;

    while (!s_stop) {
      if (s_paused) {
        if (!pause_flushed) {
          audio_hal_spk_flush_silence();
          pause_flushed = true;
        }
        vTaskDelay(pdMS_TO_TICKS(40));
        continue;
      }
      pause_flushed = false;

      // Compact input buffer only when remaining unread bytes are low,
      // avoiding a 48 KB PSRAM memmove on every decoded MP3 frame.
      size_t avail = in_len - in_pos;
      if (avail < 8192) {
        if (in_pos > 0) {
          if (avail > 0) {
            memmove(inbuf, inbuf + in_pos, avail);
          }
          in_len = avail;
          in_pos = 0;
        }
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
      }
      avail = in_len - in_pos;
      if (avail == 0) {
        if (src_done) break;
        continue;
      }

      // Skip any leading ID3v2 metadata tag cleanly so decoder never emits
      // first-frame resync noise on tracks with embedded cover art.
      if (!id3_checked && avail >= 10) {
        id3_checked = true;
        const uint8_t *h = inbuf + in_pos;
        if (h[0] == 'I' && h[1] == 'D' && h[2] == '3' &&
            (h[6] & 0x80) == 0 && (h[7] & 0x80) == 0 &&
            (h[8] & 0x80) == 0 && (h[9] & 0x80) == 0) {
          size_t tag_sz = ((size_t)h[6] << 21) | ((size_t)h[7] << 14) |
                          ((size_t)h[8] << 7) | (size_t)h[9];
          id3_skip_rem = 10 + tag_sz + ((h[5] & 0x10) ? 10 : 0);
          ESP_LOGI(TAG, "skipping ID3v2 tag (%u bytes)", (unsigned)id3_skip_rem);
        }
      }
      if (id3_skip_rem > 0) {
        size_t take = avail < id3_skip_rem ? avail : id3_skip_rem;
        in_pos += take;
        id3_skip_rem -= take;
        continue;
      }

      // Decode frames directly from inbuf + in_pos with zero per-frame memmove.
      bool progress = false;
      while ((in_len - in_pos) > 0 && !s_stop && !s_paused) {
        size_t rem = in_len - in_pos;
        if (rem < 4096 && !src_done && xStreamBufferBytesAvailable(s_ring) > 0) {
          break;  // refill before hitting end of buffer
        }
        esp_audio_dec_in_raw_t raw = {
            .buffer = inbuf + in_pos,
            .len = (uint32_t)rem,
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
        if (raw.consumed > rem) raw.consumed = (uint32_t)rem;
        if (raw.consumed > 0) {
          in_pos += raw.consumed;
          progress = true;
        }
        if (derr != ESP_AUDIO_ERR_OK) {
          if (raw.consumed == 0) {
            if (rem > 16 && !src_done && rem < IN_CAP) {
              break;  // need more data to resync
            }
            if (rem > 1) {  // skip a byte to resync
              in_pos += 1;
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
              audio_hal_spk_flush_silence();
            }
            // Output goes straight to audio_hal_spk_write(), which applies the
            // unified system volume (no duplicate scaling here).
            size_t samples = frame.decoded_size / sizeof(int16_t);
            audio_hal_spk_write((const int16_t *)out_buf, samples, 1000);
            if (cur_rate > 0 && cur_ch > 0) {
              decoded_frames += samples / cur_ch;
              s_elapsed_sec = (uint32_t)(decoded_frames / cur_rate);
            }
          }
        }
        if (raw.consumed == 0 && frame.decoded_size == 0) {
          break;
        }
      }
      if (!progress) {
        if (src_done) break;
        if ((in_len - in_pos) >= IN_CAP) {  // full of undecodable data: drop a byte
          in_pos += 1;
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
  s_paused = false;
  s_playing = false;
  vTaskDelete(NULL);
}

static esp_err_t start_track_internal(const music_track_t *track,
                                      bool push_history) {
  if (track == NULL || track->url[0] == '\0' ||
      strlen(track->url) >= MUSIC_URL_CAP) {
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

  m_lock();
  strlcpy(s_url, track->url, sizeof(s_url));
  strlcpy(s_title, track->title, sizeof(s_title));
  strlcpy(s_artist, track->artist, sizeof(s_artist));
  s_duration_sec = track->duration_sec;
  s_last_err[0] = '\0';
  if (push_history) {
    if (s_hist_idx >= 0 && s_hist_idx < s_hist_count &&
        strcmp(s_history[s_hist_idx].url, track->url) == 0) {
      s_history[s_hist_idx] = *track;
    } else {
      // Truncate forward entries if playing a new track after stepping back.
      if (s_hist_idx >= 0 && s_hist_idx < s_hist_count - 1) {
        s_hist_count = s_hist_idx + 1;
      }
      if (s_hist_count >= MUSIC_HISTORY_MAX) {
        memmove(&s_history[0], &s_history[1],
                (MUSIC_HISTORY_MAX - 1) * sizeof(music_track_t));
        s_hist_count = MUSIC_HISTORY_MAX - 1;
      }
      s_history[s_hist_count] = *track;
      s_hist_idx = s_hist_count;
      s_hist_count++;
    }
  }
  m_unlock();

  s_total_bytes = 0;
  s_downloaded = 0;
  s_elapsed_sec = 0;
  s_paused = false;
  s_stop = false;
  if (xTaskCreatePinnedToCore(player_task, "music", 16384, NULL, 4, NULL, 1) !=
      pdPASS) {
    return ESP_ERR_NO_MEM;
  }
  return ESP_OK;
}

esp_err_t music_play_track(const char *url, const char *title,
                           const char *artist, uint32_t duration_sec) {
  if (url == NULL || url[0] == '\0' || strlen(url) >= MUSIC_URL_CAP) {
    return ESP_ERR_INVALID_ARG;
  }
  music_track_t *t = calloc(1, sizeof(*t));
  if (t == NULL) return ESP_ERR_NO_MEM;
  strlcpy(t->url, url, sizeof(t->url));
  if (title != NULL && title[0] != '\0') {
    strlcpy(t->title, title, sizeof(t->title));
  } else {
    parse_title_from_url(url, t->title, sizeof(t->title));
  }
  if (artist != NULL) {
    strlcpy(t->artist, artist, sizeof(t->artist));
  }
  t->duration_sec = duration_sec;
  esp_err_t err = start_track_internal(t, true);
  free(t);
  return err;
}

esp_err_t music_play_url(const char *url) {
  return music_play_track(url, NULL, NULL, 0);
}

void music_stop(void) {
  s_stop = true;
  s_paused = false;
}

void music_pause(void) {
  if (s_playing) s_paused = true;
}

void music_resume(void) { s_paused = false; }

bool music_is_playing(void) { return s_playing; }

bool music_is_paused(void) { return s_playing && s_paused; }

bool music_can_prev(void) {
  m_lock();
  bool can = (s_hist_count > 1 && s_hist_idx > 0);
  m_unlock();
  return can;
}

bool music_can_next(void) {
  m_lock();
  bool can = (s_hist_count > 1 && s_hist_idx >= 0 &&
              s_hist_idx < s_hist_count - 1);
  m_unlock();
  return can;
}

esp_err_t music_prev(void) {
  music_track_t target;
  m_lock();
  if (s_hist_count <= 1 || s_hist_idx <= 0) {
    m_unlock();
    return ESP_ERR_NOT_FOUND;
  }
  s_hist_idx--;
  target = s_history[s_hist_idx];
  m_unlock();
  return start_track_internal(&target, false);
}

esp_err_t music_next(void) {
  music_track_t target;
  m_lock();
  if (s_hist_count <= 1 || s_hist_idx < 0 || s_hist_idx >= s_hist_count - 1) {
    m_unlock();
    return ESP_ERR_NOT_FOUND;
  }
  s_hist_idx++;
  target = s_history[s_hist_idx];
  m_unlock();
  return start_track_internal(&target, false);
}

void music_get_info(music_info_t *out) {
  if (out == NULL) return;
  memset(out, 0, sizeof(*out));
  m_lock();
  out->playing = s_playing;
  out->paused = s_playing && s_paused;
  out->can_prev = (s_hist_count > 1 && s_hist_idx > 0);
  out->can_next = (s_hist_count > 1 && s_hist_idx >= 0 &&
                   s_hist_idx < s_hist_count - 1);
  out->elapsed_sec = s_elapsed_sec;
  out->duration_sec = s_duration_sec;
  out->downloaded_bytes = s_downloaded;
  out->total_bytes = s_total_bytes;
  strlcpy(out->title, s_title, sizeof(out->title));
  strlcpy(out->artist, s_artist, sizeof(out->artist));
  strlcpy(out->err, s_last_err, sizeof(out->err));
  m_unlock();
}
