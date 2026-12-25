// MP3 decoder and I2S playback helper using espressif/esp_audio_codec.
#include "mp3_player.h"

#include <stdlib.h>
#include <string.h>

#include "audio_hal.h"
#include "decoder/impl/esp_mp3_dec.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "mp3_play";
static volatile bool s_abort = false;

void mp3_player_request_stop(void) { s_abort = true; }
void mp3_player_clear_stop(void) { s_abort = false; }

esp_err_t mp3_player_play_buffer(const uint8_t *mp3_data, size_t mp3_len) {
  if (mp3_data == NULL || mp3_len == 0) {
    return ESP_ERR_INVALID_ARG;
  }
  if (s_abort) {
    return ESP_OK;
  }

  void *dec = NULL;
  if (esp_mp3_dec_open(NULL, 0, &dec) != ESP_AUDIO_ERR_OK || dec == NULL) {
    ESP_LOGE(TAG, "esp_mp3_dec_open failed");
    return ESP_FAIL;
  }

  uint32_t out_cap = 8192;
  uint8_t *out_buf =
      heap_caps_malloc(out_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (out_buf == NULL) {
    out_buf = malloc(out_cap);
  }
  if (out_buf == NULL) {
    esp_mp3_dec_close(dec);
    return ESP_ERR_NO_MEM;
  }

  esp_audio_dec_in_raw_t raw = {
      .buffer = (uint8_t *)mp3_data,
      .len = (uint32_t)mp3_len,
      .consumed = 0,
      .frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE,
  };
  esp_audio_dec_info_t info = {0};
  bool format_set = false;
  size_t total_pcm_bytes = 0;
  esp_err_t result = ESP_OK;

  while (raw.len > 0 && !s_abort) {
    esp_audio_dec_out_frame_t frame = {
        .buffer = out_buf,
        .len = out_cap,
        .needed_size = 0,
        .decoded_size = 0,
    };
    raw.consumed = 0;

    esp_audio_err_t err = esp_mp3_dec_decode(dec, &raw, &frame, &info);
    if (err == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH && frame.needed_size > out_cap) {
      uint8_t *nbuf = heap_caps_realloc(out_buf, frame.needed_size,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      if (nbuf == NULL) {
        result = ESP_ERR_NO_MEM;
        break;
      }
      out_buf = nbuf;
      out_cap = frame.needed_size;
      continue;
    }

    if (raw.consumed > raw.len) {
      raw.consumed = raw.len;
    }
    raw.buffer += raw.consumed;
    raw.len -= raw.consumed;

    if (err != ESP_AUDIO_ERR_OK) {
      if (raw.consumed == 0) {
        if (raw.len <= 16) {
          break;
        }
        raw.buffer += 1;
        raw.len -= 1;
      }
      continue;
    }

    if (frame.decoded_size > 0 && !s_abort) {
      if (!format_set && info.sample_rate > 0 &&
          (info.channel == 1 || info.channel == 2)) {
        esp_err_t ferr =
            audio_hal_spk_set_format(info.sample_rate, info.channel);
        if (ferr != ESP_OK) {
          ESP_LOGE(TAG, "set speaker format failed: %s", esp_err_to_name(ferr));
          result = ferr;
          break;
        }
        format_set = true;
      }
      if (format_set && !s_abort) {
        esp_err_t werr = audio_hal_spk_write(
            (const int16_t *)out_buf, frame.decoded_size / sizeof(int16_t), 500);
        if (werr != ESP_OK) {
          ESP_LOGE(TAG, "spk write failed: %s", esp_err_to_name(werr));
          result = werr;
          break;
        }
        total_pcm_bytes += frame.decoded_size;
      }
    }

    if (raw.consumed == 0 && frame.decoded_size == 0) {
      break;
    }
  }

  audio_hal_spk_flush_silence();
  free(out_buf);
  esp_mp3_dec_close(dec);

  ESP_LOGI(TAG, "played MP3 (%u bytes -> %u PCM bytes, %lu Hz %u ch, abort=%d)",
           (unsigned)mp3_len, (unsigned)total_pcm_bytes,
           (unsigned long)info.sample_rate, (unsigned)info.channel, (int)s_abort);
  return (total_pcm_bytes > 0 || s_abort) ? result : ESP_FAIL;
}
