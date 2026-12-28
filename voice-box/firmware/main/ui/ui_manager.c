#include "ui_manager.h"

#include <stdlib.h>
#include <string.h>

#include "audio_hal.h"
#include "box_prefs.h"
#include "box_sync.h"
#include "cloud_client.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "lvgl.h"
#include "music_player.h"
#include "screen.h"
#include "ui_home.h"
#include "ui_interact.h"
#include "ui_music.h"
#include "ui_settings.h"
#include "ui_theme.h"
#include "ui_voice.h"
#include "voice_app.h"

static const char *TAG = "ui_mgr";

#define UI_BUF_LINES 12
#define UI_EVT_QUEUE_LEN 8

typedef enum {
  UI_EVT_GOTO = 0,
  UI_EVT_OPEN_QUICK,
  UI_EVT_APPLY_PREFS,
  UI_EVT_VOICE,
  UI_EVT_DATA_REFRESH,
  UI_EVT_NEW_MSG,
  UI_EVT_TOAST,
  UI_EVT_OTA_OFFER,
} ui_evt_type_t;

typedef struct {
  ui_evt_type_t type;
  ui_page_t page;
  voice_ui_evt_t voice_evt;
  voice_err_t voice_err;
  int level;
  bool flag;
  uint32_t ms;
  ui_toast_cb_t toast_cb;
  void *toast_user;
  char text[256];
  char ota_ver[32];
  box_message_t msg;
} ui_evt_t;

static TaskHandle_t s_lvgl_task = NULL;
static QueueHandle_t s_evt_q = NULL;
static esp_timer_handle_t s_lv_tick_timer = NULL;

static void lv_tick_timer_cb(void *arg) {
  (void)arg;
  lv_tick_inc(5);
}

static lv_disp_draw_buf_t s_draw_buf;
static lv_disp_drv_t s_disp_drv;
static lv_indev_drv_t s_indev_drv;
static lv_color_t *s_buf1 = NULL;
static lv_color_t *s_buf2 = NULL;

static lv_obj_t *s_scr_home = NULL;
static lv_obj_t *s_scr_voice = NULL;
static lv_obj_t *s_scr_music = NULL;
static lv_obj_t *s_scr_interact = NULL;
static lv_obj_t *s_scr_settings = NULL;
static lv_obj_t *s_scr_touch_test = NULL;

static ui_page_t s_page = UI_PAGE_HOME;
static bool s_night = false;
static bool s_voice_active = false;
static bool s_ota_active = false;
static uint32_t s_last_touch_ms = 0;

// Gesture tracking
static bool s_ptr_down = false;
static int s_sx = 0;
static int s_sy = 0;
static int s_lx = 0;
static int s_ly = 0;
static uint32_t s_swipe_suppress_until = 0;
static volatile bool s_pending_swipe_left = false;
static volatile bool s_pending_swipe_right = false;
static volatile bool s_pending_swipe_down = false;

// Toast overlay (on lv_layer_top)
static lv_obj_t *s_toast_obj = NULL;
static lv_obj_t *s_toast_lbl = NULL;
static lv_timer_t *s_toast_timer = NULL;
static ui_toast_cb_t s_toast_cb = NULL;
static void *s_toast_user = NULL;

// OTA standby offer modal (only invoked if CONFIG_VOICE_OTA_CONFIRM_DIALOG enabled)
static lv_obj_t *s_ota_modal = NULL;

// --- Flush / Input drivers --------------------------------------------------

static void flush_done_cb(void *user_data) {
  lv_disp_drv_t *drv = (lv_disp_drv_t *)user_data;
  lv_disp_flush_ready(drv);
}

static void disp_flush_cb(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *color_p) {
  screen_flush_area(area->x1, area->y1, area->x2, area->y2,
                    (const uint16_t *)color_p, flush_done_cb, drv);
}

static void indev_read_cb(lv_indev_drv_t *drv, lv_indev_data_t *data) {
  (void)drv;
  int x = 0, y = 0;
  data->continue_reading = screen_touch_poll();
  bool pressed = screen_touch_read(&x, &y);
  if (pressed) {
    if (x < 0) x = 0;
    if (x >= SCREEN_W) x = SCREEN_W - 1;
    if (y < 0) y = 0;
    if (y >= SCREEN_H) y = SCREEN_H - 1;

    if (!s_ptr_down) {
      s_ptr_down = true;
      s_sx = x;
      s_sy = y;
      ESP_LOGI(TAG, "touch DOWN: mapped=(%d,%d) page=%d", x, y, (int)s_page);
    }
    s_lx = x;
    s_ly = y;
    s_last_touch_ms = lv_tick_get();

    data->state = LV_INDEV_STATE_PR;
    data->point.x = (lv_coord_t)x;
    data->point.y = (lv_coord_t)y;
  } else {
    if (s_ptr_down) {
      s_ptr_down = false;
      int dx = s_lx - s_sx;
      int dy = s_ly - s_sy;
      int adx = dx < 0 ? -dx : dx;
      int ady = dy < 0 ? -dy : dy;
      ESP_LOGI(TAG, "touch UP: mapped=(%d,%d) dx=%d dy=%d", s_lx, s_ly, dx, dy);

      if (s_page == UI_PAGE_HOME && !ui_quick_drawer_is_open()) {
        if (adx >= 40 && adx > 2 * ady) {
          s_swipe_suppress_until = lv_tick_get() + 260;
          if (dx < 0) s_pending_swipe_left = true;
          else s_pending_swipe_right = true;
        } else if (dy >= 40 && dy > 2 * adx && s_sy <= 60) {
          s_swipe_suppress_until = lv_tick_get() + 260;
          s_pending_swipe_down = true;
        }
      } else if (dy >= 40 && dy > 2 * adx && s_sy <= 60 &&
                 s_page != UI_PAGE_TOUCH_TEST && !ui_quick_drawer_is_open()) {
        s_swipe_suppress_until = lv_tick_get() + 260;
        s_pending_swipe_down = true;
      }
    }
    data->state = LV_INDEV_STATE_REL;
    data->point.x = (lv_coord_t)s_lx;
    data->point.y = (lv_coord_t)s_ly;
  }
}

// --- Toast ------------------------------------------------------------------

static void hide_toast(void) {
  if (s_toast_timer) {
    lv_timer_del(s_toast_timer);
    s_toast_timer = NULL;
  }
  if (s_toast_obj) {
    lv_obj_add_flag(s_toast_obj, LV_OBJ_FLAG_HIDDEN);
  }
  s_toast_cb = NULL;
  s_toast_user = NULL;
}

static void toast_timer_cb(lv_timer_t *t) {
  (void)t;
  hide_toast();
}

static void toast_click_cb(lv_event_t *e) {
  (void)e;
  ui_toast_cb_t cb = s_toast_cb;
  void *ud = s_toast_user;
  hide_toast();
  if (cb) cb(ud);
}

static void ensure_toast_obj(void) {
  if (s_toast_obj) return;
  const ui_theme_colors_t *th = ui_theme_get(s_night);
  s_toast_obj = lv_obj_create(lv_layer_top());
  ui_style_reset_box(s_toast_obj);
  lv_obj_set_size(s_toast_obj, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
  lv_obj_set_style_max_width(s_toast_obj, 420, 0);
  lv_obj_set_style_pad_hor(s_toast_obj, 18, 0);
  lv_obj_set_style_pad_ver(s_toast_obj, 8, 0);
  lv_obj_set_style_bg_color(s_toast_obj, th->overlay, 0);
  lv_obj_set_style_bg_opa(s_toast_obj, LV_OPA_90, 0);
  lv_obj_set_style_radius(s_toast_obj, 18, 0);
  lv_obj_align(s_toast_obj, LV_ALIGN_TOP_MID, 0, 38);
  lv_obj_add_flag(s_toast_obj, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(s_toast_obj, toast_click_cb, LV_EVENT_CLICKED, NULL);

  s_toast_lbl = ui_create_cn_label(s_toast_obj, "", lv_color_white(), false);
  lv_label_set_long_mode(s_toast_lbl, LV_LABEL_LONG_WRAP);
  lv_obj_set_style_max_width(s_toast_lbl, 384, 0);
  lv_obj_set_style_text_align(s_toast_lbl, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_add_flag(s_toast_obj, LV_OBJ_FLAG_HIDDEN);
}

static void show_toast_internal(const char *msg, uint32_t ms, ui_toast_cb_t cb, void *ud) {
  if (!msg || !msg[0]) return;
  ensure_toast_obj();
  s_toast_cb = cb;
  s_toast_user = ud;
  lv_label_set_text(s_toast_lbl, msg);
  lv_obj_clear_flag(s_toast_obj, LV_OBJ_FLAG_HIDDEN);
  lv_obj_move_foreground(s_toast_obj);
  if (s_toast_timer) {
    lv_timer_del(s_toast_timer);
    s_toast_timer = NULL;
  }
  s_toast_timer = lv_timer_create(toast_timer_cb, ms > 0 ? ms : 2200, NULL);
  lv_timer_set_repeat_count(s_toast_timer, 1);
}

// --- OTA standby confirm dialog ---------------------------------------------

static void ota_cancel_btn_cb(lv_event_t *e) {
  (void)e;
  s_ota_active = false;
  if (s_ota_modal) {
    lv_obj_t *old = s_ota_modal;
    s_ota_modal = NULL;
    lv_obj_del_async(old);
  }
  cloud_cancel_pending_ota();
}

static void ota_confirm_btn_cb(lv_event_t *e) {
  (void)e;
  if (s_ota_modal) {
    lv_obj_t *old = s_ota_modal;
    s_ota_modal = NULL;
    lv_obj_del_async(old);
  }
  show_toast_internal("正在下载更新…", 4000, NULL, NULL);
  esp_err_t err = cloud_confirm_pending_ota();
  if (err != ESP_OK) {
    s_ota_active = false;
    show_toast_internal("更新启动失败", 2500, NULL, NULL);
  }
}

static void show_ota_modal(const char *version, bool force) {
  s_ota_active = true;
  if (s_ota_modal) {
    lv_obj_del(s_ota_modal);
    s_ota_modal = NULL;
  }
  const ui_theme_colors_t *th = ui_theme_get(s_night);
  s_ota_modal = lv_obj_create(lv_layer_top());
  ui_style_reset_box(s_ota_modal);
  lv_obj_set_size(s_ota_modal, 480, 320);
  lv_obj_set_style_bg_color(s_ota_modal, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(s_ota_modal, LV_OPA_60, 0);
  lv_obj_add_flag(s_ota_modal, LV_OBJ_FLAG_CLICKABLE);

  lv_obj_t *card = lv_obj_create(s_ota_modal);
  ui_style_card(card, th, 16);
  lv_obj_set_size(card, 320, 170);
  lv_obj_center(card);
  lv_obj_set_style_pad_all(card, 16, 0);

  lv_obj_t *title = ui_create_cn_label(card, "发现新版本", th->text, true);
  lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 2);

  char buf[96];
  snprintf(buf, sizeof(buf), "版本 %s%s\n是否立即更新设备？",
           (version && version[0]) ? version : "新版本",
           force ? "（强制）" : "");
  lv_obj_t *body = ui_create_cn_label(card, buf, th->text_muted, false);
  lv_obj_set_style_text_align(body, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_align(body, LV_ALIGN_CENTER, 0, -4);

  lv_obj_t *btn_cancel = lv_btn_create(card);
  ui_style_pill_btn(btn_cancel, th->card_alt, th->text, 12);
  lv_obj_set_size(btn_cancel, 120, 38);
  lv_obj_align(btn_cancel, LV_ALIGN_BOTTOM_LEFT, 6, 0);
  lv_obj_add_event_cb(btn_cancel, ota_cancel_btn_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *cl = ui_create_cn_label(btn_cancel, "稍后再说", th->text, false);
  lv_obj_center(cl);

  lv_obj_t *btn_ok = lv_btn_create(card);
  ui_style_pill_btn(btn_ok, th->primary, lv_color_white(), 12);
  lv_obj_set_size(btn_ok, 120, 38);
  lv_obj_align(btn_ok, LV_ALIGN_BOTTOM_RIGHT, -6, 0);
  lv_obj_add_event_cb(btn_ok, ota_confirm_btn_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *ol = ui_create_cn_label(btn_ok, "立即更新", lv_color_white(), false);
  lv_obj_center(ol);
}

// --- Theme & Brightness -----------------------------------------------------

static void apply_theme_all(bool night) {
  s_night = night;
  if (s_scr_home) ui_home_apply_theme(night);
  if (s_scr_voice) ui_voice_apply_theme(night);
  if (s_scr_music) ui_music_apply_theme(night);
  if (s_scr_interact) ui_interact_apply_theme(night);
  if (s_scr_settings) ui_settings_apply_theme(night);
  if (s_scr_touch_test) ui_touch_test_apply_theme(night);
}

static void apply_prefs_internal(void) {
  box_prefs_t prefs;
  box_prefs_get(&prefs);
  bool night = box_prefs_is_night_now(NULL);
  if (night != s_night) {
    apply_theme_all(night);
  }
  int pct = night ? prefs.night_brightness_pct : prefs.brightness_pct;
  if (pct < 10) pct = 10;
  if (pct > 100) pct = 100;
  screen_set_brightness(pct);

  if (s_scr_home) ui_home_refresh();
  if (s_scr_settings && s_page == UI_PAGE_SETTINGS) ui_settings_refresh();
}

// --- Page navigation --------------------------------------------------------

static void goto_internal(ui_page_t page) {
  if (s_page == UI_PAGE_VOICE && page != UI_PAGE_VOICE) {
    ui_voice_on_leave();
  }
  if (s_page == UI_PAGE_TOUCH_TEST && page != UI_PAGE_TOUCH_TEST) {
    ui_touch_test_destroy();
    s_scr_touch_test = NULL;
  }

  lv_obj_t *target = NULL;
  switch (page) {
    case UI_PAGE_HOME:
      if (!s_scr_home) s_scr_home = ui_home_create();
      ui_home_apply_theme(s_night);
      ui_home_refresh();
      target = s_scr_home;
      break;
    case UI_PAGE_VOICE:
      if (!s_scr_voice) s_scr_voice = ui_voice_create();
      ui_voice_apply_theme(s_night);
      target = s_scr_voice;
      break;
    case UI_PAGE_MUSIC:
      if (!s_scr_music) s_scr_music = ui_music_create();
      ui_music_apply_theme(s_night);
      ui_music_refresh();
      target = s_scr_music;
      break;
    case UI_PAGE_INTERACT:
      if (!s_scr_interact) s_scr_interact = ui_interact_create();
      ui_interact_apply_theme(s_night);
      ui_interact_refresh();
      target = s_scr_interact;
      break;
    case UI_PAGE_SETTINGS:
      if (!s_scr_settings) s_scr_settings = ui_settings_create();
      ui_settings_apply_theme(s_night);
      ui_settings_refresh();
      target = s_scr_settings;
      break;
    case UI_PAGE_TOUCH_TEST:
      if (!s_scr_touch_test) s_scr_touch_test = ui_touch_test_create();
      ui_touch_test_apply_theme(s_night);
      target = s_scr_touch_test;
      break;
  }

  if (target) {
    s_page = page;
    lv_scr_load(target);
  }
}

// --- Event processing -------------------------------------------------------

static void handle_voice_evt(const ui_evt_t *ev) {
  if (s_ota_active) return; // Priority 1: OTA dialog wins.

  switch (ev->voice_evt) {
    case VOICE_UI_EVT_IDLE:
      s_voice_active = false;
      if (s_page == UI_PAGE_VOICE) {
        goto_internal(UI_PAGE_HOME);
      }
      break;
    case VOICE_UI_EVT_WAKE:
    case VOICE_UI_EVT_LISTENING:
    case VOICE_UI_EVT_THINKING:
    case VOICE_UI_EVT_SPEAKING:
    case VOICE_UI_EVT_FOLLOWUP:
      s_voice_active = true;
      if (s_page != UI_PAGE_VOICE) {
        ui_quick_drawer_close();
        goto_internal(UI_PAGE_VOICE);
      }
      ui_voice_handle_event(ev->voice_evt, ev->voice_err, ev->level, ev->text);
      break;
    case VOICE_UI_EVT_ERROR:
      s_voice_active = true;
      if (s_page != UI_PAGE_VOICE) {
        ui_quick_drawer_close();
        goto_internal(UI_PAGE_VOICE);
      }
      ui_voice_handle_event(ev->voice_evt, ev->voice_err, ev->level, ev->text);
      break;
  }
}

static void process_events(void) {
  if (s_pending_swipe_left) {
    s_pending_swipe_left = false;
    goto_internal(UI_PAGE_MUSIC);
  }
  if (s_pending_swipe_right) {
    s_pending_swipe_right = false;
    goto_internal(UI_PAGE_INTERACT);
  }
  if (s_pending_swipe_down) {
    s_pending_swipe_down = false;
    ui_quick_drawer_open(s_night);
  }

  ui_evt_t ev;
  while (s_evt_q && xQueueReceive(s_evt_q, &ev, 0) == pdTRUE) {
    switch (ev.type) {
      case UI_EVT_GOTO:
        goto_internal(ev.page);
        break;
      case UI_EVT_OPEN_QUICK:
        ui_quick_drawer_open(s_night);
        break;
      case UI_EVT_APPLY_PREFS:
        apply_prefs_internal();
        break;
      case UI_EVT_VOICE:
        handle_voice_evt(&ev);
        break;
      case UI_EVT_DATA_REFRESH:
        if (s_scr_home) ui_home_refresh();
        if (s_scr_interact && s_page == UI_PAGE_INTERACT) ui_interact_refresh();
        break;
      case UI_EVT_NEW_MSG: {
        // Priority arbitration: update badges everywhere; only show surprise mood if idle.
        if (s_scr_home) ui_home_on_new_msg(&ev.msg);
        if (s_scr_interact && s_page == UI_PAGE_INTERACT) ui_interact_refresh();
        if (!ev.flag && !s_ota_active && !s_voice_active &&
            (uint32_t)(lv_tick_get() - s_last_touch_ms) > 1500) {
          char tbuf[96];
          snprintf(tbuf, sizeof(tbuf), "收到来自%s的新留言",
                   ev.msg.sender[0] ? ev.msg.sender : "对方");
          show_toast_internal(tbuf, 2800, NULL, NULL);
        }
        break;
      }
      case UI_EVT_TOAST:
        show_toast_internal(ev.text, ev.ms, ev.toast_cb, ev.toast_user);
        break;
      case UI_EVT_OTA_OFFER:
        show_ota_modal(ev.ota_ver, ev.flag);
        break;
    }
  }
}

// --- Periodic 1s/250ms UI housekeeping timer --------------------------------

static void sec_timer_cb(lv_timer_t *t) {
  (void)t;
  box_prefs_t prefs;
  box_prefs_get(&prefs);
  bool night_now = box_prefs_is_night_now(NULL);
  if (night_now != s_night) {
    apply_theme_all(night_now);
    int pct = night_now ? prefs.night_brightness_pct : prefs.brightness_pct;
    screen_set_brightness(pct);
    ESP_LOGI(TAG, "auto theme switch -> %s (BL=%d%%)", night_now ? "night" : "day", pct);
  }

  if (s_page == UI_PAGE_HOME && s_scr_home) {
    ui_home_refresh();
  } else if (s_page == UI_PAGE_MUSIC && s_scr_music) {
    ui_music_refresh();
  }
}

static void fast_timer_cb(lv_timer_t *t) {
  (void)t;
  if (s_page == UI_PAGE_TOUCH_TEST && s_scr_touch_test) {
    ui_touch_test_tick();
  } else if (s_page == UI_PAGE_MUSIC && s_scr_music) {
    ui_music_refresh();
  }
}

// --- External non-blocking callbacks (called from other FreeRTOS tasks) -----

static void on_voice_ui(voice_ui_evt_t evt, voice_err_t err, int level, const char *text) {
  if (!s_evt_q) return;
  ui_evt_t ev;
  memset(&ev, 0, sizeof(ev));
  ev.type = UI_EVT_VOICE;
  ev.voice_evt = evt;
  ev.voice_err = err;
  ev.level = level;
  if (text) snprintf(ev.text, sizeof(ev.text), "%s", text);
  xQueueSend(s_evt_q, &ev, 0);
}

static void on_sync_data(void) {
  if (!s_evt_q) return;
  ui_evt_t ev;
  memset(&ev, 0, sizeof(ev));
  ev.type = UI_EVT_DATA_REFRESH;
  xQueueSend(s_evt_q, &ev, 0);
}

static void on_new_msg(const box_message_t *msg, bool silent) {
  if (!s_evt_q || !msg) return;
  ui_evt_t ev;
  memset(&ev, 0, sizeof(ev));
  ev.type = UI_EVT_NEW_MSG;
  ev.flag = silent;
  ev.msg = *msg;
  xQueueSend(s_evt_q, &ev, 0);
}

static void on_ota_offer(const char *url, const char *version, bool force) {
  (void)url;
  if (!s_evt_q) return;
  ui_evt_t ev;
  memset(&ev, 0, sizeof(ev));
  ev.type = UI_EVT_OTA_OFFER;
  ev.flag = force;
  if (version) snprintf(ev.ota_ver, sizeof(ev.ota_ver), "%s", version);
  xQueueSend(s_evt_q, &ev, 0);
}

static void on_update_status(bool up_to_date, const char *version) {
  (void)version;
  if (up_to_date) {
    ui_manager_show_toast("已是最新版本", 2200);
  }
}

// --- LVGL Task --------------------------------------------------------------

static void lvgl_task(void *arg) {
  (void)arg;
  lv_init();
  const esp_timer_create_args_t tick_args = {
      .callback = lv_tick_timer_cb,
      .name = "lv_tick",
  };
  if (esp_timer_create(&tick_args, &s_lv_tick_timer) == ESP_OK) {
    esp_timer_start_periodic(s_lv_tick_timer, 5000);
  } else {
    ESP_LOGE(TAG, "lv_tick timer create failed");
  }

  const size_t buf_px = (size_t)SCREEN_W * UI_BUF_LINES;
  const size_t buf_bytes = buf_px * sizeof(lv_color_t);
  // Single DMA buffer: screen_flush_area is synchronous polling, so a 2nd DMA
  // buffer wastes 22.5 KiB internal DMA RAM with zero overlap benefit.
  s_buf1 = (lv_color_t *)heap_caps_malloc(buf_bytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  s_buf2 = NULL;
  if (!s_buf1) s_buf1 = (lv_color_t *)malloc(buf_bytes);
  if (!s_buf1) {
    ESP_LOGE(TAG, "draw buf alloc failed");
    vTaskDelete(NULL);
    return;
  }

  lv_disp_draw_buf_init(&s_draw_buf, s_buf1, NULL, buf_px);

  lv_disp_drv_init(&s_disp_drv);
  s_disp_drv.hor_res = SCREEN_W;
  s_disp_drv.ver_res = SCREEN_H;
  s_disp_drv.flush_cb = disp_flush_cb;
  s_disp_drv.draw_buf = &s_draw_buf;
  lv_disp_drv_register(&s_disp_drv);

  lv_indev_drv_init(&s_indev_drv);
  s_indev_drv.type = LV_INDEV_TYPE_POINTER;
  s_indev_drv.read_cb = indev_read_cb;
  lv_indev_drv_register(&s_indev_drv);

  // Initial theme & home screen before enabling backlight (#257).
  box_prefs_t prefs;
  box_prefs_get(&prefs);
  s_night = box_prefs_is_night_now(NULL);
  s_scr_home = ui_home_create();
  ui_home_apply_theme(s_night);
  ui_home_refresh();
  lv_scr_load(s_scr_home);
  s_page = UI_PAGE_HOME;

  // Render first full frame synchronously while backlight is still off, then enable BL.
  lv_refr_now(NULL);
  int init_pct = s_night ? prefs.night_brightness_pct : prefs.brightness_pct;
  if (init_pct < 10) init_pct = 10;
  if (init_pct > 100) init_pct = 100;
  screen_backlight_enable(init_pct);

  lv_timer_create(sec_timer_cb, 1000, NULL);
  lv_timer_create(fast_timer_cb, 250, NULL);

  ESP_LOGI(TAG, "LVGL UI started (%dx%d, night=%d, BL=%d%%)",
           SCREEN_W, SCREEN_H, s_night ? 1 : 0, init_pct);

  while (1) {
    process_events();
    uint32_t delay_ms = lv_timer_handler();
    if (delay_ms < 5) delay_ms = 5;
    if (delay_ms > 20) delay_ms = 20;
    vTaskDelay(pdMS_TO_TICKS(delay_ms));
  }
}

// --- Public API -------------------------------------------------------------

esp_err_t ui_manager_start(void) {
  if (s_lvgl_task) return ESP_OK;

  s_evt_q = xQueueCreateWithCaps(UI_EVT_QUEUE_LEN, sizeof(ui_evt_t),
                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!s_evt_q) return ESP_ERR_NO_MEM;

  voice_app_set_ui_cb(on_voice_ui);
  box_sync_set_data_cb(on_sync_data);
  box_sync_set_new_msg_cb(on_new_msg);
  cloud_set_ota_offer_cb(on_ota_offer);
  cloud_set_update_status_cb(on_update_status);

  BaseType_t ok = xTaskCreatePinnedToCore(lvgl_task, "lvgl_ui", 8192, NULL, 3, &s_lvgl_task, 0);
  if (ok != pdPASS) {
    vQueueDeleteWithCaps(s_evt_q);
    s_evt_q = NULL;
    return ESP_ERR_NO_MEM;
  }
  return ESP_OK;
}

void ui_manager_goto(ui_page_t page) {
  if (xTaskGetCurrentTaskHandle() == s_lvgl_task) {
    goto_internal(page);
    return;
  }
  if (!s_evt_q) return;
  ui_evt_t ev;
  memset(&ev, 0, sizeof(ev));
  ev.type = UI_EVT_GOTO;
  ev.page = page;
  xQueueSend(s_evt_q, &ev, 0);
}

ui_page_t ui_manager_get_page(void) {
  return s_page;
}

void ui_manager_open_quick_settings(void) {
  if (xTaskGetCurrentTaskHandle() == s_lvgl_task) {
    ui_quick_drawer_open(s_night);
    return;
  }
  if (!s_evt_q) return;
  ui_evt_t ev;
  memset(&ev, 0, sizeof(ev));
  ev.type = UI_EVT_OPEN_QUICK;
  xQueueSend(s_evt_q, &ev, 0);
}

bool ui_manager_is_night(void) {
  return s_night;
}

void ui_manager_apply_prefs(void) {
  if (xTaskGetCurrentTaskHandle() == s_lvgl_task) {
    apply_prefs_internal();
    return;
  }
  if (!s_evt_q) return;
  ui_evt_t ev;
  memset(&ev, 0, sizeof(ev));
  ev.type = UI_EVT_APPLY_PREFS;
  xQueueSend(s_evt_q, &ev, 0);
}

void ui_manager_show_toast(const char *msg, uint32_t ms) {
  ui_manager_show_toast_cb(msg, ms, NULL, NULL);
}

void ui_manager_show_toast_cb(const char *msg, uint32_t ms, ui_toast_cb_t on_click, void *user_data) {
  if (!msg || !msg[0]) return;
  if (xTaskGetCurrentTaskHandle() == s_lvgl_task) {
    show_toast_internal(msg, ms, on_click, user_data);
    return;
  }
  if (!s_evt_q) return;
  ui_evt_t ev;
  memset(&ev, 0, sizeof(ev));
  ev.type = UI_EVT_TOAST;
  ev.ms = ms;
  ev.toast_cb = on_click;
  ev.toast_user = user_data;
  snprintf(ev.text, sizeof(ev.text), "%s", msg);
  xQueueSend(s_evt_q, &ev, 0);
}

bool ui_manager_swipe_consumed(void) {
  if (s_swipe_suppress_until == 0) return false;
  return (int32_t)(s_swipe_suppress_until - lv_tick_get()) > 0;
}

void ui_manager_note_touch(void) {
  s_last_touch_ms = lv_tick_get();
}

bool ui_manager_voice_active(void) {
  return s_voice_active || s_ota_active;
}
