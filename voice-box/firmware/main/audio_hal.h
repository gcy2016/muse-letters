// I2S/I2C audio HAL for ES7210 dual-mic (or legacy INMP441) on I2S0 RX
// and PCM5102A DAC / MAX98357A amp on I2S1 TX.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AUDIO_MIC_SAMPLE_RATE 16000

typedef struct {
  esp_err_t mic_init_err;
  esp_err_t spk_init_err;
  uint32_t mic_ok_cnt;
  uint32_t mic_err_cnt;
  esp_err_t mic_last_err;
  int32_t mic_peak_abs;
  uint32_t spk_ok_cnt;
  uint32_t spk_err_cnt;
  esp_err_t spk_last_err;
} audio_diag_t;

esp_err_t audio_hal_init(void);
bool audio_hal_mic_ready(void);
bool audio_hal_spk_ready(void);
void audio_hal_get_diag(audio_diag_t *out);

// Read 16-bit signed mono PCM samples from INMP441 (16 kHz).
// Returns ESP_OK when at least 1 sample is read; *out_samples receives count.
esp_err_t audio_hal_mic_read(int16_t *dst, size_t max_samples,
                             size_t *out_samples, uint32_t timeout_ms);

// Extended mic read that optionally copies the pre-shift raw 32-bit I2S slot
// samples into `raw_dst` (may be NULL) alongside the converted 16-bit PCM.
esp_err_t audio_hal_mic_read_ex(int16_t *dst, int32_t *raw_dst,
                                size_t max_samples, size_t *out_samples,
                                uint32_t timeout_ms);

// Configure speaker output (MAX98357A amp or PCM5102A DAC) sample rate
// and channel count (1=mono, 2=stereo).
esp_err_t audio_hal_spk_set_format(uint32_t sample_rate, uint8_t channels);

// Write signed 16-bit PCM samples to the speaker output (applies volume).
// `sample_count` is total int16_t elements (frames * channels).
esp_err_t audio_hal_spk_write(const int16_t *pcm, size_t sample_count,
                              uint32_t timeout_ms);

// Flush trailing silence to avoid pop/repeat when stopping playback.
void audio_hal_spk_flush_silence(void);

// Local synthesized earcons (wake chime / end tone / error beep / WoL ok / boot test).
void audio_hal_play_wake_chime(void);
void audio_hal_play_end_tone(void);
void audio_hal_play_error_tone(void);
void audio_hal_play_wol_ok_tone(void);
void audio_hal_play_boot_test_tone(void);

#ifdef __cplusplus
}
#endif
