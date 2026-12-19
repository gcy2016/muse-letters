// Streaming MP3 music player: HTTP(S) URL -> esp_mp3_dec -> speaker.
// Merged from the hk-music test firmware into the voice terminal so the
// assistant box can also play music on request.  Playback uses the shared
// audio_hal speaker path; voice turns preempt it via music_stop().
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t music_play_url(const char *url);
void music_stop(void);
bool music_is_playing(void);
uint32_t music_downloaded_bytes(void);
uint32_t music_total_bytes(void);
const char *music_last_error(void);
const char *music_current_url(void);
int music_volume(void);
void music_set_volume(int pct);

#ifdef __cplusplus
}
#endif
