// Headless voice terminal state machine:
// Wake detection ("你好噜噜" via ESP-SR AFE + MultiNet) -> Record (VAD) ->
// voice-gateway (/stt -> /ask) -> MP3 playback -> return to IDLE.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  VOICE_STATE_INIT = 0,
  VOICE_STATE_IDLE,
  VOICE_STATE_LISTENING,
  VOICE_STATE_THINKING,
  VOICE_STATE_SPEAKING,
  VOICE_STATE_ERROR,
} voice_state_t;

typedef struct {
  voice_state_t state;
  bool sr_ready;
  bool token_set;
  uint32_t wake_count;
  uint32_t turn_count;
  uint32_t history_count;
  const char *init_step;
  esp_err_t init_err;
} voice_status_t;

esp_err_t voice_app_start(void);
void voice_app_get_status(voice_status_t *out);
const char *voice_state_name(voice_state_t st);

// Request a local speaker confirmation tone after a remote WoL trigger.
// Safe to call from any task; played by voice_task when IDLE with mic paused.
void voice_app_notify_wol_tone(bool ok);

// Forensic mic capture statistics across the captured window.
typedef struct {
  uint32_t sample_count;
  int32_t gain_shift;
  int16_t i16_min;
  int16_t i16_max;
  uint32_t i16_zero_cnt;
  uint32_t i16_clip_cnt;
  int32_t raw_min;
  int32_t raw_max;
  uint32_t raw_zero_cnt;
} mic_dump_stats_t;

// Tap the live int16 PCM stream that feed_task feeds into AFE (without opening
// a separate I2S read or pausing/interrupting the voice pipeline) and capture
// `target_samples` into `pcm_out`, along with pre-shift raw int32 & int16 stats.
esp_err_t voice_app_capture_mic_dump(int16_t *pcm_out, size_t target_samples,
                                     mic_dump_stats_t *stats_out,
                                     uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
