// HTTPS client for /voice-api/stt and /voice-api/ask (three-lane gateway).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VOICE_AUDIO_QUEUE_DEPTH 6

typedef struct {
  uint8_t *mp3_data;  // decoded MP3 bytes in PSRAM/heap (consumer frees)
  size_t mp3_len;
  char *sentence_text; // optional heap-allocated UTF-8 sentence subtitle (consumer frees)
  int seq;
  bool is_eof;        // true = end-of-turn sentinel (mp3_data is NULL)
} voice_audio_chunk_t;

typedef struct {
  char *reply_text;   // heap-allocated, caller frees via voice_gateway_free_reply
  uint8_t *mp3_data;  // decoded MP3 bytes in PSRAM (only used if audio_queue == NULL)
  size_t mp3_len;     // total decoded MP3 bytes across the turn
  uint32_t chunks;    // number of playable MP3 chunks produced
  bool streamed;      // true if NDJSON stream succeeded, false if legacy fallback
  bool tts_ok;
  bool filtered_noise; // true when gateway classified input as echo/noise ("filtered")
  bool skip_followup;  // true when gateway starts a song ("song"), skip 5s follow-up
} voice_ask_reply_t;

esp_err_t voice_gateway_stt_init(void);

esp_err_t voice_gateway_stt_stream_begin(const int16_t *pcm_base,
                                         size_t max_samples,
                                         uint32_t sample_rate);

void voice_gateway_stt_stream_feed(size_t recorded_samples);
void voice_gateway_stt_stream_abort(void);

esp_err_t voice_gateway_stt(const int16_t *pcm, size_t sample_count,
                            uint32_t sample_rate, char *out_text,
                            size_t out_text_len);

esp_err_t voice_gateway_ask(const char *user_text, QueueHandle_t audio_queue,
                            voice_ask_reply_t *out);

// Abort an in-flight /ask stream immediately (used when user taps Stop).
void voice_gateway_abort_ask(void);
void voice_gateway_clear_abort(void);

uint32_t voice_gateway_clear_audio_queue(QueueHandle_t audio_queue,
                                         size_t *out_drained_bytes);

void voice_gateway_free_reply(voice_ask_reply_t *reply);
uint32_t voice_gateway_history_count(void);

#ifdef __cplusplus
}
#endif
