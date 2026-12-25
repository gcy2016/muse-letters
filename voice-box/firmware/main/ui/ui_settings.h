// Quick settings drawer, full settings page (no soft keyboard),
// and touch calibration diagnostic screen (480x320 landscape).
#pragma once

#include <stdbool.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

// Quick settings drawer overlay (top sheet on lv_layer_top).
void ui_quick_drawer_open(bool night);
void ui_quick_drawer_close(void);
bool ui_quick_drawer_is_open(void);

// Full settings screen.
lv_obj_t *ui_settings_create(void);
void ui_settings_apply_theme(bool night);
void ui_settings_refresh(void);

// Touch calibration diagnostic screen.
lv_obj_t *ui_touch_test_create(void);
void ui_touch_test_destroy(void);
void ui_touch_test_apply_theme(bool night);
void ui_touch_test_tick(void);

#ifdef __cplusplus
}
#endif
