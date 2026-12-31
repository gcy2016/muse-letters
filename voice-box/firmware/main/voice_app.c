// Headless voice terminal state machine:
// ESP-SR AFE (WebRTC NS + WebRTC VAD) + MultiNet7 CN ("ni hao lu lu")
// -> VAD-gated recording -> /voice-api/stt -> /voice-api/ask -> MP3 playback
// -> return to IDLE.
#include "voice_app.h"

#include <stdlib.h>
#include <string.h>

#include "audio_hal.h"
#include "box_prefs.h"
#include "esp_afe_config.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mn_iface.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "model_path.h"
#include "mp3_player.h"
#include "music_player.h"
#include "sdkconfig.h"
#include "voice_config.h"
#include "voice_gateway.h"
#include "wifi_ap.h"
#include "wol.h"
#include "gw_watch.h"

static const char *TAG = "voice_app";

#define WAKE_CMD_ID 1
#define WOL_CMD_ID 2
#define MIN_RECORD_MS 400
#define POST_SPEAK_COOLDOWN_AUX_MS 150  // 1.5.1: wired AUX near-seamless handoff
#define POST_SPEAK_COOLDOWN_BT_MS 280   // 1.5.1: BT A2DP ~200ms tail anti-echo guard
#define FOLLOWUP_MIN_SPEECH_MS 250      // 1.5.1: faster follow-up speech gate (was 600ms)

static inline uint32_t post_speak_cooldown_ms(void) {
  return audio_hal_get_bt_tx_en() ? POST_SPEAK_COOLDOWN_BT_MS
                                  : POST_SPEAK_COOLDOWN_AUX_MS;
}
#define PLAY_PREROLL_BYTES 4096     // 1.3.14: pre-buffer before playback
#define PLAY_PREROLL_WAIT_MS 500
#define UI_LEVEL_EMIT_INTERVAL_MS 100

static volatile voice_state_t s_state = VOICE_STATE_INIT;
static volatile bool s_sr_ready;
static volatile bool s_voice_task_running;
static volatile bool s_feed_task_running;
static volatile bool s_feed_paused;
static volatile bool s_mic_muted;
static volatile bool s_temp_unmute;
static volatile bool s_manual_listen_req;
static volatile bool s_stop_req;
static voice_ui_cb_t s_ui_cb = NULL;
static volatile uint32_t s_wake_count;
static volatile uint32_t s_turn_count;
static volatile int s_pending_wol_tone;  // 0=none, 1=ok, -1=err
static const char *s_init_step = "init";
static esp_err_t s_init_err = ESP_OK;

static void emit_ui(voice_ui_evt_t evt, voice_err_t err, int level,
                    const char *text) {
  voice_ui_cb_t cb = s_ui_cb;
  if (cb != NULL) {
    cb(evt, err, level, text);
  }
}

static int compute_audio_level(const int16_t *samples, int n_samples) {
  if (samples == NULL || n_samples <= 0) return 0;
  int32_t peak = 0;
  for (int i = 0; i < n_samples; i++) {
    int32_t v = samples[i];
    if (v < 0) v = -v;
    if (v > peak) peak = v;
  }
  int level = (int)((peak * 100) / 16000);
  if (level > 100) level = 100;
  if (level < 0) level = 0;
  return level;
}

// Streaming audio chunk queue & consumer playback synchronization.
static QueueHandle_t s_audio_queue;
static SemaphoreHandle_t s_play_done_sem;
static volatile uint32_t s_last_turn_played_ok;

// Bypass mic dump state (tapped inside feed_task right before afe->feed).
static SemaphoreHandle_t s_dump_mutex;
static volatile bool s_dump_active;
static int16_t *s_dump_buf;
static size_t s_dump_target;
static size_t s_dump_count;
static mic_dump_stats_t s_dump_stats;
static TaskHandle_t s_dump_waiter;

static srmodel_list_t *s_models;
static const esp_afe_sr_iface_t *s_afe_handle;
static esp_afe_sr_data_t *s_afe_data;
static esp_mn_iface_t *s_multinet;
static model_iface_data_t *s_mn_data;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

const char *voice_state_name(voice_state_t st) {
  switch (st) {
    case VOICE_STATE_INIT:
      return "init";
    case VOICE_STATE_IDLE:
      return "idle";
    case VOICE_STATE_LISTENING:
      return "listening";
    case VOICE_STATE_THINKING:
      return "thinking";
    case VOICE_STATE_SPEAKING:
      return "speaking";
    case VOICE_STATE_ERROR:
      return "error";
    default:
      return "unknown";
  }
}

void voice_app_get_status(voice_status_t *out) {
  if (out == NULL) return;
  out->state = s_state;
  out->sr_ready = s_sr_ready;
  out->token_set = voice_config_has_token();
  out->wake_count = s_wake_count;
  out->turn_count = s_turn_count;
  out->history_count = voice_gateway_history_count();
  out->init_step = s_init_step ? s_init_step : "unknown";
  out->init_err = s_init_err;
}

void voice_app_set_ui_cb(voice_ui_cb_t cb) { s_ui_cb = cb; }

void voice_app_trigger_listen(void) {
  if (!s_sr_ready || !s_voice_task_running || !s_feed_task_running) {
    voice_err_t err = s_init_err == ESP_ERR_NO_MEM ? VOICE_ERR_NO_MEM :
                      !audio_hal_mic_ready() ? VOICE_ERR_MIC_FAIL : VOICE_ERR_NOT_READY;
    emit_ui(VOICE_UI_EVT_ERROR, err, 0, NULL);
    return;
  }
  if (s_mic_muted) {
    s_temp_unmute = true;
  }
  s_manual_listen_req = true;
}

void voice_app_stop_turn(void) {
  s_stop_req = true;
  s_manual_listen_req = false;
  voice_gateway_abort_ask();
  mp3_player_request_stop();
  voice_gateway_stt_stream_abort();
  // The player discards stopped audio. Draining here could steal its EOF.
}

void voice_app_set_mic_muted(bool muted) {
  s_mic_muted = muted;
  if (!s_temp_unmute) {
    audio_hal_set_mic_muted(muted);
    if (s_state == VOICE_STATE_IDLE) {
      s_feed_paused = muted;
    }
  }
}

void voice_app_notify_wol_tone(bool ok) {
  if (s_voice_task_running) {
    s_pending_wol_tone = ok ? 1 : -1;
    return;
  }
  // Fallback when voice_task is not running (e.g. SR pipeline failed to init):
  // play directly from the caller task (wol_worker_task) if speaker I2S is up.
  if (audio_hal_spk_ready()) {
    if (ok) {
      audio_hal_play_wol_ok_tone();
    } else {
      audio_hal_play_error_tone();
    }
  }
}

static esp_err_t init_sr_pipeline(void) {
  s_init_step = "srmodel";
  s_models = esp_srmodel_init("model");
  if (s_models == NULL) {
    ESP_LOGE(TAG, "esp_srmodel_init(\"model\") failed - check model partition");
    return ESP_FAIL;
  }

  s_init_step = "mn_filter";
  char *mn_name = esp_srmodel_filter(s_models, ESP_MN_PREFIX, ESP_MN_CHINESE);
  if (mn_name == NULL) {
    ESP_LOGE(TAG, "no Chinese MultiNet model found in model partition");
    return ESP_FAIL;
  }
  ESP_LOGI(TAG, "loading MultiNet model: %s", mn_name);

  s_init_step = "mn_handle";
  s_multinet = esp_mn_handle_from_name(mn_name);
  if (s_multinet == NULL) {
    ESP_LOGE(TAG, "esp_mn_handle_from_name failed for %s", mn_name);
    return ESP_FAIL;
  }
  s_init_step = "mn_create";
  s_mn_data = s_multinet->create(mn_name, 6000);
  if (s_mn_data == NULL) {
    ESP_LOGE(TAG, "multinet->create failed");
    return ESP_FAIL;
  }

  float thresh = (float)CONFIG_VOICE_WAKE_THRESHOLD_PCT / 100.0f;
  s_multinet->set_det_threshold(s_mn_data, thresh);

  s_init_step = "mn_cmd";
  esp_mn_commands_alloc(s_multinet, s_mn_data);
  esp_mn_commands_clear();
  if (esp_mn_commands_add(WAKE_CMD_ID, CONFIG_VOICE_WAKE_PINYIN) != ESP_OK) {
    ESP_LOGE(TAG, "wake phrase rejected");
    return ESP_FAIL;
  }
#if CONFIG_VOICE_WOL_ENABLE
  if (CONFIG_VOICE_WOL_PINYIN[0] != '\0') {
    esp_mn_commands_add(WOL_CMD_ID, CONFIG_VOICE_WOL_PINYIN);
  }
  if (CONFIG_VOICE_WOL_PINYIN_ALT[0] != '\0') {
    esp_mn_commands_add(WOL_CMD_ID, CONFIG_VOICE_WOL_PINYIN_ALT);
  }
#endif
  esp_mn_error_t *mn_err = esp_mn_commands_update();
  if (mn_err != NULL && mn_err->num > 0) {
    ESP_LOGE(TAG, "MultiNet rejected command phrase(s) (%d errors)",
             mn_err->num);
    return ESP_FAIL;
  }
  s_multinet->print_active_speech_commands(s_mn_data);

  // Single-mic AFE ("M") with WebRTC NS + WebRTC VAD; WakeNet disabled because
  // "你好噜噜" is detected via MultiNet custom pinyin.
  s_init_step = "afe_cfg";
  afe_config_t *afe_cfg =
      afe_config_init("M", s_models, AFE_TYPE_SR, AFE_MODE_LOW_COST);
  if (afe_cfg == NULL) {
    ESP_LOGE(TAG, "afe_config_init failed");
    return ESP_FAIL;
  }
  afe_cfg->aec_init = false;
  afe_cfg->se_init = false;
  afe_cfg->ns_init = true;
  afe_cfg->vad_init = true;
  afe_cfg->vad_mode = VAD_MODE_3;
  afe_cfg->vad_min_speech_ms = 128;
  afe_cfg->vad_min_noise_ms = 250;
  afe_cfg->wakenet_init = false;
  afe_cfg->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;
  afe_cfg->afe_perferred_core = 1;
  afe_cfg->afe_perferred_priority = 5;

  s_init_step = "afe_create";
  s_afe_handle = esp_afe_handle_from_config(afe_cfg);
  s_afe_data = s_afe_handle->create_from_config(afe_cfg);
  afe_config_free(afe_cfg);

  if (s_afe_data == NULL) {
    ESP_LOGE(TAG, "afe create_from_config failed");
    return ESP_FAIL;
  }

  s_sr_ready = true;
  ESP_LOGI(TAG,
           "SR pipeline ready: wake=\"%s\" threshold=%.2f feed=%d fetch=%d "
           "mn_chunk=%d",
           CONFIG_VOICE_WAKE_PINYIN, thresh,
           s_afe_handle->get_feed_chunksize(s_afe_data),
           s_afe_handle->get_fetch_chunksize(s_afe_data),
           s_multinet->get_samp_chunksize(s_mn_data));
  return ESP_OK;
}

esp_err_t voice_app_capture_mic_dump(int16_t *pcm_out, size_t target_samples,
                                     mic_dump_stats_t *stats_out,
                                     uint32_t timeout_ms) {
  if (pcm_out == NULL || target_samples == 0 || stats_out == NULL) {
    return ESP_ERR_INVALID_ARG;
  }
  if (!s_sr_ready || !s_feed_task_running || s_dump_mutex == NULL) {
    return ESP_ERR_INVALID_STATE;
  }

  xSemaphoreTake(s_dump_mutex, portMAX_DELAY);
  if (s_dump_active) {
    xSemaphoreGive(s_dump_mutex);
    return ESP_ERR_INVALID_STATE;
  }
  memset(&s_dump_stats, 0, sizeof(s_dump_stats));
  s_dump_stats.gain_shift = CONFIG_VOICE_MIC_GAIN_SHIFT;
  s_dump_stats.i16_min = INT16_MAX;
  s_dump_stats.i16_max = INT16_MIN;
  s_dump_stats.raw_min = INT32_MAX;
  s_dump_stats.raw_max = INT32_MIN;

  s_dump_buf = pcm_out;
  s_dump_target = target_samples;
  s_dump_count = 0;
  s_dump_waiter = xTaskGetCurrentTaskHandle();
  // Clear any stale notification before arming capture.
  ulTaskNotifyTake(pdTRUE, 0);
  s_dump_active = true;
  xSemaphoreGive(s_dump_mutex);

  ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(timeout_ms));

  xSemaphoreTake(s_dump_mutex, portMAX_DELAY);
  bool complete = (!s_dump_active && s_dump_count >= s_dump_target);
  s_dump_active = false;
  s_dump_waiter = NULL;
  s_dump_buf = NULL;
  s_dump_stats.sample_count = (uint32_t)s_dump_count;
  *stats_out = s_dump_stats;
  xSemaphoreGive(s_dump_mutex);

  return complete ? ESP_OK : ESP_ERR_TIMEOUT;
}

static void feed_task(void *arg) {
  (void)arg;
  int feed_chunk = s_afe_handle->get_feed_chunksize(s_afe_data);
  int feed_ch = s_afe_handle->get_feed_channel_num(s_afe_data);
  size_t total_samples = (size_t)(feed_chunk * feed_ch);
  int16_t *buf = malloc(total_samples * sizeof(int16_t));
  int32_t *raw_buf = malloc(total_samples * sizeof(int32_t));
  if (buf == NULL || raw_buf == NULL) {
    ESP_LOGE(TAG, "feed_task OOM");
    s_state = VOICE_STATE_ERROR;
    free(buf);
    free(raw_buf);
    vTaskDelete(NULL);
    return;
  }
  s_feed_task_running = true;

  for (;;) {
    if (s_feed_paused) {
      vTaskDelay(pdMS_TO_TICKS(20));
      continue;
    }
    size_t got = 0;
    size_t collected = 0;
    while (collected < total_samples && !s_feed_paused) {
      esp_err_t err = audio_hal_mic_read_ex(
          buf + collected, raw_buf + collected, total_samples - collected, &got,
          200);
      if (err == ESP_OK && got > 0) {
        collected += got;
      }
    }
    if (!s_feed_paused && collected == total_samples) {
      if (s_dump_active && s_dump_mutex != NULL) {
        TaskHandle_t waiter = NULL;
        xSemaphoreTake(s_dump_mutex, portMAX_DELAY);
        if (s_dump_active && s_dump_buf != NULL && s_dump_count < s_dump_target) {
          size_t remain = s_dump_target - s_dump_count;
          size_t take = total_samples < remain ? total_samples : remain;
          memcpy(s_dump_buf + s_dump_count, buf, take * sizeof(int16_t));
          for (size_t i = 0; i < take; i++) {
            int16_t s = buf[i];
            if (s < s_dump_stats.i16_min) s_dump_stats.i16_min = s;
            if (s > s_dump_stats.i16_max) s_dump_stats.i16_max = s;
            if (s == 0) s_dump_stats.i16_zero_cnt++;
            if (s >= 32767 || s <= -32768) s_dump_stats.i16_clip_cnt++;

            int32_t r = raw_buf[i];
            if (r < s_dump_stats.raw_min) s_dump_stats.raw_min = r;
            if (r > s_dump_stats.raw_max) s_dump_stats.raw_max = r;
            if (r == 0) s_dump_stats.raw_zero_cnt++;
          }
          s_dump_count += take;
          if (s_dump_count >= s_dump_target) {
            s_dump_stats.sample_count = (uint32_t)s_dump_count;
            s_dump_active = false;
            waiter = s_dump_waiter;
            s_dump_waiter = NULL;
          }
        }
        xSemaphoreGive(s_dump_mutex);
        if (waiter != NULL) {
          xTaskNotifyGive(waiter);
        }
      }
      s_afe_handle->feed(s_afe_data, buf);
    }
  }
}

// 1.3.14/1.3.15 playback: accumulate chunks of the same sentence (cur_seq)
// until PLAY_PREROLL_BYTES or PLAY_PREROLL_WAIT_MS, then play as one buffer;
// same-sentence continuation chunks never restart the decoder mid-sentence.
static void voice_play_task(void *arg) {
  (void)arg;
  bool in_turn_speaking = false;
  uint32_t turn_played_ok = 0;
  uint8_t *pending = NULL;
  size_t pending_len = 0;
  int cur_seq = -1;
  int last_emitted_seq = -1;

  for (;;) {
    voice_audio_chunk_t item;
    TickType_t wait = pending_len ? pdMS_TO_TICKS(PLAY_PREROLL_WAIT_MS)
                                  : portMAX_DELAY;
    if (xQueueReceive(s_audio_queue, &item, wait) != pdTRUE) {
      if (pending_len) {  // preroll wait expired: play what we have
        if (!s_stop_req && mp3_player_play_buffer(pending, pending_len) == ESP_OK)
          turn_played_ok++;
        free(pending);
        pending = NULL;
        pending_len = 0;
      }
      continue;
    }

    if (item.is_eof) {
      if (pending_len) {
        if (!s_stop_req && mp3_player_play_buffer(pending, pending_len) == ESP_OK)
          turn_played_ok++;
        free(pending);
        pending = NULL;
        pending_len = 0;
      }
      free(item.sentence_text);
      s_last_turn_played_ok = turn_played_ok;
      in_turn_speaking = false;
      turn_played_ok = 0;
      cur_seq = -1;
      last_emitted_seq = -1;
      xSemaphoreGive(s_play_done_sem);
      continue;
    }

    if (s_stop_req) {
      free(pending);
      pending = NULL;
      pending_len = 0;
      free(item.mp3_data);
      free(item.sentence_text);
      continue;
    }

    if (item.mp3_data != NULL && item.mp3_len > 0) {
      // Every part of the first sentence has seq 0, only part 0 carries text.
      bool entering_speaking = !in_turn_speaking;
      if (pending_len && item.seq != cur_seq) {  // new sentence: flush first
        if (!s_stop_req && mp3_player_play_buffer(pending, pending_len) == ESP_OK)
          turn_played_ok++;
        free(pending);
        pending = NULL;
        pending_len = 0;
      }
      if (s_stop_req) {
        free(item.mp3_data);
        free(item.sentence_text);
        continue;
      }
      if (entering_speaking) {
        in_turn_speaking = true;
        s_state = VOICE_STATE_SPEAKING;
        music_stop();
        if (item.sentence_text == NULL || item.sentence_text[0] == '\0') {
          emit_ui(VOICE_UI_EVT_SPEAKING, VOICE_ERR_NONE, 0, "");
        }
      }
      if (item.sentence_text != NULL && item.sentence_text[0] != '\0' &&
          item.seq != last_emitted_seq) {
        emit_ui(VOICE_UI_EVT_SPEAKING, VOICE_ERR_NONE, 0, item.sentence_text);
        last_emitted_seq = item.seq;
      }
      cur_seq = item.seq;
      uint8_t *grown = realloc(pending, pending_len + item.mp3_len);
      if (grown) {
        pending = grown;
        memcpy(pending + pending_len, item.mp3_data, item.mp3_len);
        pending_len += item.mp3_len;
      } else {
        // Flush pending first so chunks never play out of order on OOM.
        if (pending_len > 0) {
          if (!s_stop_req &&
              mp3_player_play_buffer(pending, pending_len) == ESP_OK)
            turn_played_ok++;
          free(pending);
          pending = NULL;
          pending_len = 0;
        }
        if (!s_stop_req &&
            mp3_player_play_buffer(item.mp3_data, item.mp3_len) == ESP_OK) {
          turn_played_ok++;
        }
      }
      if (!s_stop_req && pending_len >= PLAY_PREROLL_BYTES) {
        if (mp3_player_play_buffer(pending, pending_len) == ESP_OK)
          turn_played_ok++;
        else
          ESP_LOGW(TAG, "MP3 playback failed (seq=%d, len=%u)", cur_seq,
                   (unsigned)pending_len);
        free(pending);
        pending = NULL;
        pending_len = 0;
      }
    }
    free(item.mp3_data);
    free(item.sentence_text);
  }
}

static bool s_last_turn_skip_followup = false;

static bool handle_voice_turn(const int16_t *pcm, size_t sample_count) {
  s_last_turn_skip_followup = false;
  s_state = VOICE_STATE_THINKING;
  emit_ui(VOICE_UI_EVT_THINKING, VOICE_ERR_NONE, 0, "");

  if (!wifi_sta_up()) {
    voice_gateway_stt_stream_abort();
    ESP_LOGW(TAG, "Wi-Fi STA offline; cannot reach voice-gateway");
    emit_ui(VOICE_UI_EVT_ERROR, VOICE_ERR_WIFI_OFF, 0, NULL);
    audio_hal_play_error_tone();
    return false;
  }
  if (!voice_config_has_token()) {
    voice_gateway_stt_stream_abort();
    ESP_LOGW(TAG, "voice token not configured; set via AP setup page");
    emit_ui(VOICE_UI_EVT_ERROR, VOICE_ERR_GW_OFFLINE, 0, NULL);
    audio_hal_play_error_tone();
    return false;
  }

  char user_text[512];
  esp_err_t err = voice_gateway_stt(pcm, sample_count, AUDIO_MIC_SAMPLE_RATE,
                                    user_text, sizeof(user_text));
  if (s_stop_req) {
    return false;
  }
  if (err != ESP_OK) {
    if (err == ESP_ERR_TIMEOUT) {
      emit_ui(VOICE_UI_EVT_ERROR, VOICE_ERR_TIMEOUT, 0, NULL);
    } else if (err == ESP_ERR_INVALID_STATE) {
      if (!voice_config_has_token()) {
        emit_ui(VOICE_UI_EVT_ERROR, VOICE_ERR_GW_OFFLINE, 0, NULL);
      } else {
        return false;
      }
    } else {
      gw_watch_notify_unreachable();
      emit_ui(VOICE_UI_EVT_ERROR, VOICE_ERR_GW_OFFLINE, 0, NULL);
    }
    audio_hal_play_error_tone();
    return false;
  }
  if (user_text[0] == '\0') {
    ESP_LOGI(TAG, "STT returned empty text");
    emit_ui(VOICE_UI_EVT_ERROR, VOICE_ERR_NO_HEAR, 0, NULL);
    audio_hal_play_end_tone();
    return false;  // 1.3.22: empty turn must not reopen follow-up window
  }
  emit_ui(VOICE_UI_EVT_THINKING, VOICE_ERR_NONE, 0, user_text);
  ESP_LOGI(TAG, "STT user_text: %s", user_text);

  voice_gateway_clear_audio_queue(s_audio_queue, NULL);
  xSemaphoreTake(s_play_done_sem, 0);
  s_last_turn_played_ok = 0;

  voice_ask_reply_t reply = {0};
  err = voice_gateway_ask(user_text, s_audio_queue, &reply);

  voice_audio_chunk_t eof_chunk = {
      .mp3_data = NULL,
      .mp3_len = 0,
      .sentence_text = NULL,
      .seq = -1,
      .is_eof = true,
  };
  // A full queue is normal while the player is decoding. Deliver EOF once,
  // even on stop, before waiting for the player to acknowledge this turn.
  xQueueSend(s_audio_queue, &eof_chunk, portMAX_DELAY);
  xSemaphoreTake(s_play_done_sem, portMAX_DELAY);
  voice_gateway_clear_audio_queue(s_audio_queue, NULL);

  if (s_stop_req || err == ESP_ERR_INVALID_STATE) {
    voice_gateway_free_reply(&reply);
    return false;
  }

  if (err != ESP_OK) {
    if (err == ESP_ERR_TIMEOUT) {
      emit_ui(VOICE_UI_EVT_ERROR, VOICE_ERR_TIMEOUT, 0, NULL);
    } else {
      gw_watch_notify_unreachable();
      emit_ui(VOICE_UI_EVT_ERROR, VOICE_ERR_GW_OFFLINE, 0, NULL);
    }
    voice_gateway_free_reply(&reply);
    audio_hal_play_error_tone();
    return false;
  }

  s_turn_count++;
  ESP_LOGI(TAG,
           "reply_text: %s (streamed=%d, chunks=%u, tts_ok=%d, mp3=%u bytes, "
           "played=%u, filtered=%d)",
           reply.reply_text ? reply.reply_text : "", (int)reply.streamed,
           (unsigned)reply.chunks, (int)reply.tts_ok, (unsigned)reply.mp3_len,
           (unsigned)s_last_turn_played_ok, (int)reply.filtered_noise);

  if (reply.filtered_noise) {
    ESP_LOGI(TAG, "gateway filtered echo/noise; returning to IDLE");
    emit_ui(VOICE_UI_EVT_ERROR, VOICE_ERR_NO_HEAR, 0, NULL);
    audio_hal_play_end_tone();
    voice_gateway_free_reply(&reply);
    return false;
  }

  if (!reply.tts_ok || reply.chunks == 0 || s_last_turn_played_ok == 0) {
    ESP_LOGW(TAG, "TTS/playback failed (tts_ok=%d chunks=%u played=%u)",
             (int)reply.tts_ok, (unsigned)reply.chunks,
             (unsigned)s_last_turn_played_ok);
    emit_ui(VOICE_UI_EVT_ERROR, VOICE_ERR_TTS_FAIL, 0, NULL);
    audio_hal_play_error_tone();
    voice_gateway_free_reply(&reply);
    return false;
  }

  s_last_turn_skip_followup = reply.skip_followup;
  if (s_last_turn_skip_followup) {
    ESP_LOGI(TAG, "song turn done; skipping 5s follow-up window for instant playback");
  }
  voice_gateway_free_reply(&reply);
  return true;
}

static void return_to_idle(int *mn_fill, bool *followup_round,
                           int *level_window_max, int64_t *last_level_ms,
                           int *last_followup_sec) {
  *followup_round = false;
  *level_window_max = 0;
  *last_level_ms = 0;
  *last_followup_sec = 0;
  s_stop_req = false;
  voice_gateway_clear_abort();
  mp3_player_clear_stop();
  voice_gateway_clear_audio_queue(s_audio_queue, NULL);
  s_afe_handle->reset_buffer(s_afe_data);
  s_afe_handle->reset_vad(s_afe_data);
  s_multinet->clean(s_mn_data);
  *mn_fill = 0;
  if (s_temp_unmute) {
    s_temp_unmute = false;
    audio_hal_set_mic_muted(s_mic_muted);
  }
  s_feed_paused = s_mic_muted;
  s_state = VOICE_STATE_IDLE;
  emit_ui(VOICE_UI_EVT_IDLE, VOICE_ERR_NONE, 0, NULL);
}

static void voice_task(void *arg) {
  (void)arg;
  const size_t max_rec_samples =
      (size_t)AUDIO_MIC_SAMPLE_RATE * CONFIG_VOICE_MAX_RECORD_MS / 1000;
  int16_t *rec_buf = heap_caps_malloc(max_rec_samples * sizeof(int16_t),
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (rec_buf == NULL) {
    ESP_LOGE(TAG, "OOM allocating PSRAM record buffer");
    s_state = VOICE_STATE_ERROR;
    vTaskDelete(NULL);
    return;
  }

  const int mn_chunk = s_multinet->get_samp_chunksize(s_mn_data);
  int16_t *mn_buf = malloc((size_t)mn_chunk * sizeof(int16_t));
  if (mn_buf == NULL) {
    ESP_LOGE(TAG, "OOM allocating MultiNet input");
    free(rec_buf);
    s_state = VOICE_STATE_ERROR;
    vTaskDelete(NULL);
    return;
  }
  int mn_fill = 0;

  size_t rec_samples = 0;
  bool heard_speech = false;
  bool followup_round = false;   // 1.3.17-1.3.22 continuous conversation
  int64_t speech_accum_ms = 0;   // follow-up gate: cumulative VAD speech
  int64_t listen_start_ms = 0;
  int64_t last_speech_ms = 0;
  int64_t last_level_ms = 0;
  int level_window_max = 0;
  int last_followup_sec = 0;
  int wake_frames = 0, wake_peak = 0, wake_speech = 0;
  ESP_LOGI(TAG, "wake monitor muted=%d", (int)s_mic_muted);

  s_feed_paused = s_mic_muted;
  s_state = VOICE_STATE_IDLE;
  s_voice_task_running = true;
  emit_ui(VOICE_UI_EVT_IDLE, VOICE_ERR_NONE, 0, NULL);
  ESP_LOGI(TAG, "voice terminal ready; listening for \"%s\" (你好小噜)",
           CONFIG_VOICE_WAKE_PINYIN);

  for (;;) {
    // Handle stop requests and manual listen triggers before gating on AFE
    // fetch, so UI controls stay responsive even while mic is muted/paused.
    if (s_state == VOICE_STATE_IDLE) {
      if (s_stop_req) {
        return_to_idle(&mn_fill, &followup_round, &level_window_max,
                       &last_level_ms, &last_followup_sec);
        continue;
      }

      if (s_manual_listen_req) {
        s_manual_listen_req = false;
        s_stop_req = false;
        voice_gateway_clear_abort();
        mp3_player_clear_stop();
        if (s_temp_unmute) {
          audio_hal_set_mic_muted(false);
        }
        ESP_LOGI(TAG, "MANUAL LISTEN TRIGGERED (temp_unmute=%d)",
                 (int)s_temp_unmute);
        s_wake_count++;
        music_stop();
        emit_ui(VOICE_UI_EVT_WAKE, VOICE_ERR_NONE, 0, "我在～");

        s_feed_paused = true;
        audio_hal_play_wake_chime();
        vTaskDelay(pdMS_TO_TICKS(120));
        if (s_stop_req) {
          return_to_idle(&mn_fill, &followup_round, &level_window_max,
                         &last_level_ms, &last_followup_sec);
          continue;
        }
        s_afe_handle->reset_buffer(s_afe_data);
        s_afe_handle->reset_vad(s_afe_data);
        s_feed_paused = false;

        rec_samples = 0;
        heard_speech = false;
        followup_round = false;
        speech_accum_ms = 0;
        level_window_max = 0;
        last_level_ms = now_ms();
        last_followup_sec = 0;
        listen_start_ms = last_level_ms;
        last_speech_ms = listen_start_ms;
        s_state = VOICE_STATE_LISTENING;
        if (wifi_sta_up() && voice_config_has_token()) {
          voice_gateway_stt_stream_begin(rec_buf, max_rec_samples,
                                         AUDIO_MIC_SAMPLE_RATE);
        }
        continue;
      }

      int pending_tone = s_pending_wol_tone;
      if (pending_tone != 0) {
        s_pending_wol_tone = 0;
        s_feed_paused = true;
        if (pending_tone > 0) {
          audio_hal_play_wol_ok_tone();
        } else {
          audio_hal_play_error_tone();
        }
        vTaskDelay(pdMS_TO_TICKS(post_speak_cooldown_ms()));
        s_afe_handle->reset_buffer(s_afe_data);
        s_afe_handle->reset_vad(s_afe_data);
        s_multinet->clean(s_mn_data);
        mn_fill = 0;
        s_feed_paused = s_mic_muted;
        continue;
      }

      if (s_mic_muted && !s_temp_unmute) {
        vTaskDelay(pdMS_TO_TICKS(50));
        continue;
      }
    } else if (s_state == VOICE_STATE_LISTENING && s_stop_req) {
      ESP_LOGI(TAG, "stop requested while listening; returning to IDLE");
      s_feed_paused = true;
      voice_gateway_stt_stream_abort();
      return_to_idle(&mn_fill, &followup_round, &level_window_max,
                     &last_level_ms, &last_followup_sec);
      continue;
    }

    afe_fetch_result_t *res =
        s_afe_handle->fetch_with_delay(s_afe_data, pdMS_TO_TICKS(500));
    if (res == NULL || res->ret_value == ESP_FAIL || res->data == NULL ||
        res->data_size <= 0) {
      continue;
    }

    int n_samples = res->data_size / (int)sizeof(int16_t);

    if (s_state == VOICE_STATE_IDLE) {
      int off = 0;
      while (off < n_samples) {
        int copy = mn_chunk - mn_fill;
        if (copy > n_samples - off) copy = n_samples - off;
        memcpy(mn_buf + mn_fill, res->data + off, (size_t)copy * sizeof(int16_t));
        mn_fill += copy;
        off += copy;

        if (mn_fill == mn_chunk) {
          for (int i = 0; i < mn_chunk; ++i) {
            int a = abs((int)mn_buf[i]);
            if (a > wake_peak) wake_peak = a;
          }
          wake_frames++;
          wake_speech += res->vad_state == VAD_SPEECH;
          esp_mn_state_t mn_st = s_multinet->detect(s_mn_data, mn_buf);
          mn_fill = 0;

          if (mn_st != ESP_MN_STATE_DETECTING) {
            if (wake_speech > 0 || mn_st == ESP_MN_STATE_DETECTED) {
              ESP_LOGI(TAG, "wake frames=%d speech=%d peak=%d", wake_frames, wake_speech, wake_peak);
            }
            wake_frames = wake_peak = wake_speech = 0;
          }
          if (mn_st == ESP_MN_STATE_DETECTED) {
            esp_mn_results_t *r = s_multinet->get_results(s_mn_data);
            int cmd_id = (r && r->num > 0) ? r->command_id[0] : -1;
            float prob = (r && r->num > 0) ? r->prob[0] : 0.0f;
            s_multinet->clean(s_mn_data);

            if (cmd_id == WOL_CMD_ID) {
              ESP_LOGI(TAG, "LOCAL WOL CMD DETECTED (cmd=%d prob=%.2f string=%s)",
                       cmd_id, prob, r ? r->string : "");
              s_feed_paused = true;
              wol_result_t wres;
              esp_err_t werr = wol_send(NULL, "voice", &wres);
              if (werr == ESP_OK && wres.ok) {
                audio_hal_play_wol_ok_tone();
              } else {
                audio_hal_play_error_tone();
              }
              vTaskDelay(pdMS_TO_TICKS(post_speak_cooldown_ms()));
              s_afe_handle->reset_buffer(s_afe_data);
              s_afe_handle->reset_vad(s_afe_data);
              s_multinet->clean(s_mn_data);
              mn_fill = 0;
              s_feed_paused = s_mic_muted;
              break;
            }

            ESP_LOGI(TAG, "WAKE DETECTED (cmd=%d prob=%.2f string=%s)",
                     cmd_id, prob, r ? r->string : "");
            s_stop_req = false;
            voice_gateway_clear_abort();
            mp3_player_clear_stop();
            s_wake_count++;
            music_stop();  // music yields the speaker to the voice turn
            emit_ui(VOICE_UI_EVT_WAKE, VOICE_ERR_NONE, 0, "我在～");

            // Pause mic while playing wake chime to prevent echo entering recording.
            s_feed_paused = true;
            audio_hal_play_wake_chime();
            vTaskDelay(pdMS_TO_TICKS(120));
            if (s_stop_req) {
              return_to_idle(&mn_fill, &followup_round, &level_window_max,
                             &last_level_ms, &last_followup_sec);
              break;
            }
            s_afe_handle->reset_buffer(s_afe_data);
            s_afe_handle->reset_vad(s_afe_data);
            s_feed_paused = false;

            rec_samples = 0;
            heard_speech = false;
            followup_round = false;
            speech_accum_ms = 0;
            level_window_max = 0;
            last_level_ms = now_ms();
            last_followup_sec = 0;
            listen_start_ms = last_level_ms;
            last_speech_ms = listen_start_ms;
            s_state = VOICE_STATE_LISTENING;
            if (wifi_sta_up() && voice_config_has_token()) {
              voice_gateway_stt_stream_begin(rec_buf, max_rec_samples,
                                             AUDIO_MIC_SAMPLE_RATE);
            }
            break;
          } else if (mn_st == ESP_MN_STATE_TIMEOUT) {
            s_multinet->clean(s_mn_data);
          }
        }
      }
      continue;
    }

    if (s_state == VOICE_STATE_LISTENING) {
      int64_t t = now_ms();
      if (s_manual_listen_req) {
        s_manual_listen_req = false;
        if (followup_round) {
          followup_round = false;
          listen_start_ms = t;
          last_speech_ms = t;
          last_followup_sec = 0;
          emit_ui(VOICE_UI_EVT_WAKE, VOICE_ERR_NONE, 0, "我在～");
        }
      }

      size_t prev_samples = rec_samples;
      if (res->vad_state == VAD_SPEECH) {
        speech_accum_ms += (int64_t)n_samples * 1000 / AUDIO_MIC_SAMPLE_RATE;
        if (!heard_speech && rec_samples == 0 && res->vad_cache != NULL &&
            res->vad_cache_size > 0) {
          size_t cache_samples = (size_t)res->vad_cache_size / sizeof(int16_t);
          if (rec_samples + cache_samples > max_rec_samples) {
            cache_samples = max_rec_samples - rec_samples;
          }
          if (cache_samples > 0) {
            memcpy(rec_buf + rec_samples, res->vad_cache,
                   cache_samples * sizeof(int16_t));
            rec_samples += cache_samples;
          }
        }
        if (!followup_round || speech_accum_ms >= FOLLOWUP_MIN_SPEECH_MS) {
          heard_speech = true;
        }
        last_speech_ms = t;
      }

      // Buffer audio during confirmed speech, or tentatively during follow-up
      // speech gate so the opening 600 ms is never clipped once gate passes.
      if (heard_speech || (followup_round && speech_accum_ms > 0)) {
        size_t to_copy = (size_t)n_samples;
        if (rec_samples + to_copy > max_rec_samples) {
          to_copy = max_rec_samples - rec_samples;
        }
        if (to_copy > 0) {
          memcpy(rec_buf + rec_samples, res->data, to_copy * sizeof(int16_t));
          rec_samples += to_copy;
        }
      }

      if (heard_speech && rec_samples > prev_samples) {
        voice_gateway_stt_stream_feed(rec_samples);
      }

      // Track peak level across ~100ms window and emit waveform updates.
      int lvl = compute_audio_level(res->data, n_samples);
      if (lvl > level_window_max) level_window_max = lvl;
      if ((!followup_round || heard_speech) &&
          (t - last_level_ms) >= UI_LEVEL_EMIT_INTERVAL_MS) {
        emit_ui(VOICE_UI_EVT_LISTENING, VOICE_ERR_NONE, level_window_max, NULL);
        level_window_max = 0;
        last_level_ms = t;
      }

      int64_t elapsed = t - listen_start_ms;
      int64_t no_speech_limit = followup_round
          ? CONFIG_VOICE_FOLLOWUP_WINDOW_MS
          : CONFIG_VOICE_LISTEN_NO_SPEECH_MS;
      if (followup_round && !heard_speech) {
        int64_t rem_ms = no_speech_limit - elapsed;
        int rem_sec = (rem_ms > 0) ? (int)((rem_ms + 999) / 1000) : 0;
        if (rem_sec >= 1 && rem_sec < last_followup_sec) {
          last_followup_sec = rem_sec;
          emit_ui(VOICE_UI_EVT_FOLLOWUP, VOICE_ERR_NONE, rem_sec, NULL);
        }
      }
      bool no_speech_timeout =
          (!heard_speech && elapsed >= no_speech_limit);
      bool silence_done =
          (heard_speech && (t - last_speech_ms) >= CONFIG_VOICE_VAD_SILENCE_MS);
      bool max_reached =
          (rec_samples >= max_rec_samples || elapsed >= CONFIG_VOICE_MAX_RECORD_MS);

      if (no_speech_timeout) {
        ESP_LOGI(TAG, "no speech detected after wake; returning to IDLE");
        s_feed_paused = true;
        voice_gateway_stt_stream_abort();
        if (!s_stop_req) {
          audio_hal_play_end_tone();
          vTaskDelay(pdMS_TO_TICKS(post_speak_cooldown_ms()));
        }
        return_to_idle(&mn_fill, &followup_round, &level_window_max,
                       &last_level_ms, &last_followup_sec);
      } else if (silence_done || max_reached) {
        uint32_t rec_ms =
            (uint32_t)((rec_samples * 1000ULL) / AUDIO_MIC_SAMPLE_RATE);
        ESP_LOGI(TAG, "recording finished: %u samples (%u ms)",
                 (unsigned)rec_samples, (unsigned)rec_ms);

        // Half-duplex: pause mic during network roundtrip + playback.
        s_feed_paused = true;
        bool turn_ok = false;
        if (rec_ms >= MIN_RECORD_MS && !s_stop_req) {
          turn_ok = handle_voice_turn(rec_buf, rec_samples);
        } else {
          voice_gateway_stt_stream_abort();
          if (!s_stop_req) {
            ESP_LOGI(TAG, "recording too short (<%dms), discarded", MIN_RECORD_MS);
          }
        }

        if (!s_stop_req) {
          vTaskDelay(pdMS_TO_TICKS(s_last_turn_skip_followup ? 150 : post_speak_cooldown_ms()));
        }
        if (turn_ok && !s_stop_req && !s_last_turn_skip_followup &&
            CONFIG_VOICE_FOLLOWUP_WINDOW_MS > 0 &&
            wifi_sta_up() && voice_config_has_token()) {
          // 1.3.17/1.3.18: reopen listening without wake word (5 s window)
          voice_gateway_clear_abort();
          mp3_player_clear_stop();
          s_afe_handle->reset_buffer(s_afe_data);
          s_afe_handle->reset_vad(s_afe_data);
          s_multinet->clean(s_mn_data);
          mn_fill = 0;
          s_feed_paused = false;

          rec_samples = 0;
          heard_speech = false;
          speech_accum_ms = 0;
          followup_round = true;
          level_window_max = 0;
          last_level_ms = now_ms();
          listen_start_ms = last_level_ms;
          last_speech_ms = listen_start_ms;
          int total_sec = (CONFIG_VOICE_FOLLOWUP_WINDOW_MS + 999) / 1000;
          if (total_sec < 1) total_sec = 1;
          last_followup_sec = total_sec;
          ESP_LOGI(TAG, "followup open %ds", total_sec);
          emit_ui(VOICE_UI_EVT_FOLLOWUP, VOICE_ERR_NONE, total_sec, NULL);
          voice_gateway_stt_stream_begin(rec_buf, max_rec_samples,
                                         AUDIO_MIC_SAMPLE_RATE);
          s_state = VOICE_STATE_LISTENING;
        } else {
          return_to_idle(&mn_fill, &followup_round, &level_window_max,
                         &last_level_ms, &last_followup_sec);
        }
      }
    }
  }
}

esp_err_t voice_app_start(void) {
  box_prefs_t prefs;
  box_prefs_get(&prefs);
  s_mic_muted = prefs.mic_muted;

  s_init_step = "audio_hal";
  esp_err_t err = audio_hal_init();

  // Diagnostic boot test tone: play unconditionally whenever speaker I2S
  // initialized, completely bypassing SR pipeline and voice state machine.
  if (audio_hal_spk_ready()) {
    audio_hal_play_boot_test_tone();
  }

  if (err != ESP_OK) {
    ESP_LOGE(TAG, "audio_hal_init failed: %s", esp_err_to_name(err));
    s_init_step = audio_hal_mic_ready() ? "spk_i2s" : "mic_i2s";
    s_init_err = err;
    s_state = VOICE_STATE_ERROR;
    return err;
  }

  audio_hal_set_mic_muted(s_mic_muted);
  s_feed_paused = s_mic_muted;

  err = init_sr_pipeline();
  if (err != ESP_OK) {
    s_init_err = err;
    s_state = VOICE_STATE_ERROR;
    return err;
  }

  if (s_dump_mutex == NULL) {
    s_dump_mutex = xSemaphoreCreateMutex();
  }

  s_init_step = "audio_queue";
  if (s_audio_queue == NULL) {
    s_audio_queue =
        xQueueCreate(VOICE_AUDIO_QUEUE_DEPTH, sizeof(voice_audio_chunk_t));
  }
  if (s_play_done_sem == NULL) {
    s_play_done_sem = xSemaphoreCreateBinary();
  }
  if (s_audio_queue == NULL || s_play_done_sem == NULL) {
    s_init_err = ESP_ERR_NO_MEM;
    s_state = VOICE_STATE_ERROR;
    return ESP_ERR_NO_MEM;
  }

  s_init_step = "play_task";
  if (xTaskCreatePinnedToCore(voice_play_task, "voice_play", 8192, NULL, 5,
                              NULL, 0) != pdPASS) {
    s_init_err = ESP_ERR_NO_MEM;
    s_state = VOICE_STATE_ERROR;
    return ESP_ERR_NO_MEM;
  }

  // Pre-start background streaming STT worker (falls back to legacy /stt on OOM).
  (void)voice_gateway_stt_init();

  s_init_step = "feed_task";
  if (xTaskCreatePinnedToCore(feed_task, "afe_feed", 4096, NULL, 6, NULL, 0) !=
      pdPASS) {
    s_init_err = ESP_ERR_NO_MEM;
    s_state = VOICE_STATE_ERROR;
    return ESP_ERR_NO_MEM;
  }

  s_init_step = "voice_task";
  if (xTaskCreatePinnedToCore(voice_task, "voice_loop", 16384, NULL, 5, NULL,
                              1) != pdPASS) {
    s_init_err = ESP_ERR_NO_MEM;
    s_state = VOICE_STATE_ERROR;
    return ESP_ERR_NO_MEM;
  }

  s_init_step = "ok";
  s_init_err = ESP_OK;
  return ESP_OK;
}
