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

// Unified speaker volume (0..100%) applied to voice, music, and earcons.
void audio_hal_set_volume(int pct);
int audio_hal_get_volume(void);

// Hardware + software mic mute (writes ES7210 ADC mute register when ready).
void audio_hal_set_mic_muted(bool muted);
bool audio_hal_is_mic_muted(void);

// Enable/disable earcon tones (does not suppress voice/music).
void audio_hal_set_prompt_tone_en(bool en);
void audio_hal_set_msg_tone_en(bool en);

// External ESP-WROOM-32E / MINI D1 Bluetooth A2DP transmitter control (GPIO4 -> GPIO32).
// true = wireless Bluetooth active; false = disconnect Bluetooth for wired AUX mode.
// audio_hal_trigger_bt_pair() sends a double short LOW pulse (~120 ms x 2) on GPIO4
// to clear the transmitter's cached MAC and start universal Bluetooth speaker auto-pairing.
void audio_hal_set_bt_tx_en(bool en);
bool audio_hal_get_bt_tx_en(void);
void audio_hal_trigger_bt_pair(void);

// Read 16-bit signed mono PCM samples from mic (16 kHz).
esp_err_t audio_hal_mic_read(int16_t *dst, size_t max_samples,
                             size_t *out_samples, uint32_t timeout_ms);

esp_err_t audio_hal_mic_read_ex(int16_t *dst, int32_t *raw_dst,
                                size_t max_samples, size_t *out_samples,
                                uint32_t timeout_ms);

esp_err_t audio_hal_spk_set_format(uint32_t sample_rate, uint8_t channels);

esp_err_t audio_hal_spk_write(const int16_t *pcm, size_t sample_count,
                              uint32_t timeout_ms);

void audio_hal_spk_flush_silence(void);

// Local synthesized earcons (wake chime / end tone / error beep / WoL ok / msg / boot test).
void audio_hal_play_wake_chime(void);
void audio_hal_play_end_tone(void);
void audio_hal_play_error_tone(void);
void audio_hal_play_wol_ok_tone(void);
void audio_hal_play_msg_tone(void);
void audio_hal_play_boot_test_tone(void);

#ifdef __cplusplus
}
#endif
