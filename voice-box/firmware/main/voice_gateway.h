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
} voice_ask_reply_t;

// Optional one-time startup init for the background streaming STT worker.
// (Also initialized lazily if omitted.)
esp_err_t voice_gateway_stt_init(void);

// Begin an overlapped chunked POST {voice_url}/stt?stream=1 session reading
// progressively from PSRAM `pcm_base` (capacity `max_samples`) while recording.
// Non-blocking; network connect/write runs on a dedicated worker task.
esp_err_t voice_gateway_stt_stream_begin(const int16_t *pcm_base,
                                         size_t max_samples,
                                         uint32_t sample_rate);

// Notify the active streaming STT session that `recorded_samples` (total from
// index 0 in `pcm_base`) are now available in PSRAM. Non-blocking.
void voice_gateway_stt_stream_feed(size_t recorded_samples);

// Abort and close any active streaming STT session (e.g. no-speech timeout
// or discarded short recording).
void voice_gateway_stt_stream_abort(void);

// Step 1: Streaming-first STT over POST /stt?stream=1 (chunked raw PCM ->
// NDJSON {"type":"final","user_text":...}), with immediate fallback to legacy
// whole-package multipart/form-data WAV POST /stt using PSRAM-cached `pcm` on
// any error, timeout, bad response format, or empty final text.
// Writes recognized UTF-8 text into `out_text` (empty string if nothing recognized).
esp_err_t voice_gateway_stt(const int16_t *pcm, size_t sample_count,
                            uint32_t sample_rate, char *out_text,
                            size_t out_text_len);

// Step 2: POST /ask?stream=1 with JSON {"text": ..., "history": [...], "stream": 1},
// incrementally parsing NDJSON chunks into `audio_queue`, with automatic fallback
// to legacy whole-package POST /ask on failure, timeout, or non-NDJSON response.
// Maintains recent conversation history internally (up to 10 messages, 10 min idle TTL).
esp_err_t voice_gateway_ask(const char *user_text, QueueHandle_t audio_queue,
                            voice_ask_reply_t *out);

// Drain and free any unplayed MP3 chunks currently waiting in `audio_queue`.
// Returns the number of drained audio chunks.
uint32_t voice_gateway_clear_audio_queue(QueueHandle_t audio_queue,
                                         size_t *out_drained_bytes);

void voice_gateway_free_reply(voice_ask_reply_t *reply);

// Returns current number of stored history entries (user + assistant).
uint32_t voice_gateway_history_count(void);

#ifdef __cplusplus
}
#endif
