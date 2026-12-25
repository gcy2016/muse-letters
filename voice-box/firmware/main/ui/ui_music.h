// Music player screen (480x320 landscape).
#pragma once

#include <stdbool.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

lv_obj_t *ui_music_create(void);
void ui_music_apply_theme(bool night);
void ui_music_refresh(void);

#ifdef __cplusplus
}
#endif
