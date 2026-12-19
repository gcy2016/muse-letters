// MP3 decoder and I2S playback helper using espressif/esp_audio_codec.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Decode an in-memory MP3 buffer and play it through MAX98357A via audio_hal.
esp_err_t mp3_player_play_buffer(const uint8_t *mp3_data, size_t mp3_len);

#ifdef __cplusplus
}
#endif
