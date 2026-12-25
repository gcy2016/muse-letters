// Central LVGL coordinator, thread-safe event queue, gesture filter,
// theme/brightness automation, and toast manager for voice-box UI V1.2.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  UI_PAGE_HOME = 0,
  UI_PAGE_VOICE,
  UI_PAGE_MUSIC,
  UI_PAGE_INTERACT,
  UI_PAGE_SETTINGS,
  UI_PAGE_TOUCH_TEST,
} ui_page_t;

typedef void (*ui_toast_cb_t)(void *user_data);

esp_err_t ui_manager_start(void);

// Safe to call from either LVGL task or other FreeRTOS tasks.
void ui_manager_goto(ui_page_t page);
ui_page_t ui_manager_get_page(void);
void ui_manager_open_quick_settings(void);
bool ui_manager_is_night(void);
void ui_manager_apply_prefs(void);

// Toast banner at top/bottom center. If on_click != NULL, toast becomes tappable.
void ui_manager_show_toast(const char *msg, uint32_t ms);
void ui_manager_show_toast_cb(const char *msg, uint32_t ms, ui_toast_cb_t on_click, void *user_data);

// Called inside LV_EVENT_CLICKED handlers to skip clicks produced by a swipe gesture.
bool ui_manager_swipe_consumed(void);

// Called by UI controls when user interacts so idle animations yield to active touch.
void ui_manager_note_touch(void);

// Helper used by subpages to query whether global priority allows idle/surprise FX.
bool ui_manager_voice_active(void);

#ifdef __cplusplus
}
#endif
