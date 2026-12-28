// Voice terminal state machine:
// Wake detection ("你好小噜" via ESP-SR AFE + MultiNet) -> Record (VAD) ->
// voice-gateway (/stt -> /ask) -> MP3 playback -> 5s follow-up -> return to IDLE.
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

typedef enum {
  VOICE_ERR_NONE = 0,
  VOICE_ERR_WIFI_OFF,
  VOICE_ERR_GW_OFFLINE,
  VOICE_ERR_MIC_FAIL,
  VOICE_ERR_NO_HEAR,
  VOICE_ERR_TIMEOUT,
  VOICE_ERR_TTS_FAIL,
  VOICE_ERR_NO_MEM,
  VOICE_ERR_NOT_READY,
} voice_err_t;

typedef enum {
  VOICE_UI_EVT_IDLE = 0,
  VOICE_UI_EVT_WAKE,        // "我在～"
  VOICE_UI_EVT_LISTENING,   // level 0..100 for wave animation
  VOICE_UI_EVT_THINKING,    // text = STT transcript
  VOICE_UI_EVT_SPEAKING,    // text = current sentence subtitle
  VOICE_UI_EVT_FOLLOWUP,    // level = countdown seconds remaining (5..1)
  VOICE_UI_EVT_ERROR,       // err = VOICE_ERR_*
} voice_ui_evt_t;

typedef void (*voice_ui_cb_t)(voice_ui_evt_t evt, voice_err_t err, int level,
                              const char *text);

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

// Register UI callback (called from voice tasks; implementation must be non-blocking).
void voice_app_set_ui_cb(voice_ui_cb_t cb);

// UI-triggered manual listen (screen mic button).
// When persistent mic mute is enabled, grants a single-turn temporary unmute.
void voice_app_trigger_listen(void);

// UI-triggered immediate stop/exit (cancels recording, HTTP stream, and MP3 playback).
void voice_app_stop_turn(void);

// Apply persistent mic mute flag immediately (called when user toggles settings).
void voice_app_set_mic_muted(bool muted);

void voice_app_notify_wol_tone(bool ok);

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

esp_err_t voice_app_capture_mic_dump(int16_t *pcm_out, size_t target_samples,
                                     mic_dump_stats_t *stats_out,
                                     uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
