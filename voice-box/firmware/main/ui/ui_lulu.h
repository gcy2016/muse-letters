// Reusable animated Lulu sprite widget wrapping lulu_sprites.h (180x180).
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  LULU_MOOD_IDLE = 0,
  LULU_MOOD_SMILE,
  LULU_MOOD_SHY,
  LULU_MOOD_LISTEN,
  LULU_MOOD_THINK,
  LULU_MOOD_SPEAK,
  LULU_MOOD_MUSIC,
  LULU_MOOD_SLEEP,
  LULU_MOOD_CONFUSED,
  LULU_MOOD_SAD,
  LULU_MOOD_SURPRISE,
} ui_lulu_mood_t;

typedef struct ui_lulu_s ui_lulu_t;

// triple_tap is true when user tapped >=3 times within 3 s.
typedef void (*ui_lulu_tap_cb_t)(ui_lulu_t *lulu, bool triple_tap, void *user_data);

ui_lulu_t *ui_lulu_create(lv_obj_t *parent);
void ui_lulu_destroy(ui_lulu_t *lulu);

lv_obj_t *ui_lulu_obj(ui_lulu_t *lulu);

// Set mood immediately (auto_revert_ms > 0 reverts to base_mood after delay).
void ui_lulu_set_mood(ui_lulu_t *lulu, ui_lulu_mood_t mood, uint32_t auto_revert_ms);
void ui_lulu_set_base_mood(ui_lulu_t *lulu, ui_lulu_mood_t mood);
ui_lulu_mood_t ui_lulu_get_mood(const ui_lulu_t *lulu);

void ui_lulu_set_night(ui_lulu_t *lulu, bool night);
void ui_lulu_set_audio_level(ui_lulu_t *lulu, int level_0_100);
void ui_lulu_set_tap_cb(ui_lulu_t *lulu, ui_lulu_tap_cb_t cb, void *user_data);

#ifdef __cplusplus
}
#endif
