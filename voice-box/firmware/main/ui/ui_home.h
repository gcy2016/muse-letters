// Home screen (480x320 landscape, PRD V1.2 layout).
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "box_sync.h"
#include "lvgl.h"
#include "ui_lulu.h"

#ifdef __cplusplus
extern "C" {
#endif

lv_obj_t *ui_home_create(void);
void ui_home_apply_theme(bool night);
void ui_home_refresh(void);
void ui_home_on_new_msg(const box_message_t *msg);
void ui_home_set_lulu_mood(ui_lulu_mood_t mood, uint32_t revert_ms);

#ifdef __cplusplus
}
#endif
