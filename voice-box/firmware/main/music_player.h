// Streaming MP3 music player: HTTP(S) URL -> esp_mp3_dec -> speaker.
// Supports pause/resume (in-PSRAM ring buffer), recent track history (prev/next),
// elapsed seconds, and metadata (title/artist/duration).
// Uses unified audio_hal_get_volume()/audio_hal_set_volume() (no double scaling).
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MUSIC_URL_CAP 640
#define MUSIC_TITLE_CAP 96
#define MUSIC_ARTIST_CAP 64
#define MUSIC_HISTORY_MAX 10

typedef struct {
  bool playing;
  bool paused;
  bool can_prev;
  bool can_next;
  uint32_t elapsed_sec;
  uint32_t duration_sec;      // 0 if unknown
  uint32_t downloaded_bytes;
  uint32_t total_bytes;
  char title[MUSIC_TITLE_CAP];
  char artist[MUSIC_ARTIST_CAP];
  char err[128];
} music_info_t;

esp_err_t music_play_url(const char *url);
esp_err_t music_play_track(const char *url, const char *title,
                           const char *artist, uint32_t duration_sec);
void music_stop(void);
void music_pause(void);
void music_resume(void);
bool music_is_playing(void);
bool music_is_paused(void);
esp_err_t music_prev(void);
esp_err_t music_next(void);
bool music_can_prev(void);
bool music_can_next(void);
void music_get_info(music_info_t *out);

uint32_t music_downloaded_bytes(void);
uint32_t music_total_bytes(void);
uint32_t music_elapsed_sec(void);
const char *music_last_error(void);
const char *music_current_url(void);

// Compatibility wrappers forwarding to unified audio_hal volume.
int music_volume(void);
void music_set_volume(int pct);

#ifdef __cplusplus
}
#endif
