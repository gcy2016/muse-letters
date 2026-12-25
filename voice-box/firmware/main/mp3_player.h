// MP3 decoder and I2S playback helper using espressif/esp_audio_codec.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Decodes a complete in-memory MP3 buffer and writes PCM to audio_hal speaker.
// Supports immediate cancellation via mp3_player_request_stop().
esp_err_t mp3_player_play_buffer(const uint8_t *mp3_data, size_t mp3_len);

void mp3_player_request_stop(void);
void mp3_player_clear_stop(void);

#ifdef __cplusplus
}
#endif
