// Voice dialogue screen (480x320 landscape).
#pragma once

#include <stdbool.h>

#include "lvgl.h"
#include "voice_app.h"

#ifdef __cplusplus
extern "C" {
#endif

lv_obj_t *ui_voice_create(void);
void ui_voice_apply_theme(bool night);
void ui_voice_handle_event(voice_ui_evt_t evt, voice_err_t err, int level, const char *text);
void ui_voice_on_leave(void);

#ifdef __cplusplus
}
#endif
