#include "ui_settings.h"

#include <stdio.h>
#include <string.h>

#include "audio_hal.h"
#include "box_prefs.h"
#include "box_sync.h"
#include "cloud_client.h"
#include "esp_system.h"
#include "ota_update.h"
#include "screen.h"
#include "ui_fonts.h"
#include "ui_manager.h"
#include "ui_theme.h"
#include "voice_app.h"
#include "wifi_ap.h"

// ============================================================================
// Quick Settings Drawer (top overlay on lv_layer_top)
// ============================================================================

static lv_obj_t *s_drawer_bg = NULL;
static lv_obj_t *s_drawer_bl_lbl = NULL;
static lv_obj_t *s_drawer_bl_slider = NULL;
static lv_obj_t *s_drawer_vol_lbl = NULL;
static lv_obj_t *s_drawer_vol_slider = NULL;
static lv_obj_t *s_drawer_night_btn = NULL;
static lv_obj_t *s_drawer_night_lbl = NULL;
static lv_obj_t *s_drawer_mic_btn = NULL;
static lv_obj_t *s_drawer_mic_lbl = NULL;

static void drawer_bl_cb(lv_event_t *e) {
  lv_obj_t *sl = lv_event_get_target(e);
  int val = (int)lv_slider_get_value(sl);
  if (val < 10) val = 10;
  if (ui_manager_is_night()) {
    box_prefs_set_night_brightness((uint8_t)val);
  } else {
    box_prefs_set_brightness((uint8_t)val);
  }
  screen_set_brightness(val);
  if (s_drawer_bl_lbl) {
    char buf[32];
    snprintf(buf, sizeof(buf), "亮度 %d%%", val);
    lv_label_set_text(s_drawer_bl_lbl, buf);
  }
}

static void drawer_vol_cb(lv_event_t *e) {
  lv_obj_t *sl = lv_event_get_target(e);
  int val = (int)lv_slider_get_value(sl);
  audio_hal_set_volume(val);
  box_prefs_set_volume((uint8_t)val);
  if (s_drawer_vol_lbl) {
    char buf[32];
    snprintf(buf, sizeof(buf), "音量 %d%%", val);
    lv_label_set_text(s_drawer_vol_lbl, buf);
  }
}

static void async_reopen_drawer_cb(void *ud) {
  (void)ud;
  ui_quick_drawer_close();
  ui_quick_drawer_open(ui_manager_is_night());
}

static void drawer_night_cb(lv_event_t *e) {
  (void)e;
  bool cur_night = box_prefs_is_night_now(NULL);
  box_prefs_set_night_mode(cur_night ? BOX_NIGHT_OFF : BOX_NIGHT_ON);
  ui_manager_apply_prefs();
  lv_async_call(async_reopen_drawer_cb, NULL);
}

static void drawer_mic_cb(lv_event_t *e) {
  (void)e;
  box_prefs_t p;
  box_prefs_get(&p);
  bool next_muted = !p.mic_muted;
  box_prefs_set_mic_muted(next_muted);
  audio_hal_set_mic_muted(next_muted);
  voice_app_set_mic_muted(next_muted);
  ui_manager_apply_prefs();
  const ui_theme_colors_t *th = ui_theme_get(ui_manager_is_night());
  if (s_drawer_mic_btn && s_drawer_mic_lbl) {
    ui_style_pill_btn(s_drawer_mic_btn, next_muted ? th->accent : th->card_alt,
                      next_muted ? lv_color_white() : th->text, 12);
    lv_obj_set_style_text_color(s_drawer_mic_lbl, next_muted ? lv_color_white() : th->text, 0);
    lv_label_set_text(s_drawer_mic_lbl, next_muted ? "麦克风已关" : "麦克风开启");
  }
}

static void drawer_full_cb(lv_event_t *e) {
  (void)e;
  ui_quick_drawer_close();
  ui_manager_goto(UI_PAGE_SETTINGS);
}

static void drawer_close_cb(lv_event_t *e) {
  (void)e;
  ui_quick_drawer_close();
}

void ui_quick_drawer_open(bool night) {
  if (s_drawer_bg) return;
  const ui_theme_colors_t *th = ui_theme_get(night);
  box_prefs_t prefs;
  box_prefs_get(&prefs);

  s_drawer_bg = lv_obj_create(lv_layer_top());
  ui_style_reset_box(s_drawer_bg);
  lv_obj_set_size(s_drawer_bg, 480, 320);
  lv_obj_set_style_bg_color(s_drawer_bg, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(s_drawer_bg, LV_OPA_50, 0);
  lv_obj_add_flag(s_drawer_bg, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(s_drawer_bg, drawer_close_cb, LV_EVENT_CLICKED, NULL);

  lv_obj_t *sheet = lv_obj_create(s_drawer_bg);
  ui_style_card(sheet, th, 16);
  lv_obj_set_size(sheet, 460, prefs.backlight_pwm_ok ? 210 : 162);
  lv_obj_align(sheet, LV_ALIGN_TOP_MID, 0, 8);
  lv_obj_set_style_pad_all(sheet, 14, 0);
  lv_obj_add_flag(sheet, LV_OBJ_FLAG_CLICKABLE);

  lv_obj_t *title = ui_create_cn_label(sheet, "快捷设置", th->text, true);
  lv_obj_set_pos(title, 2, 0);

  lv_coord_t y = 34;
  if (prefs.backlight_pwm_ok) {
    int bl = night ? prefs.night_brightness_pct : prefs.brightness_pct;
    char bb[32];
    snprintf(bb, sizeof(bb), "亮度 %d%%", bl);
    s_drawer_bl_lbl = ui_create_cn_label(sheet, bb, th->text_muted, false);
    lv_obj_set_pos(s_drawer_bl_lbl, 2, y);

    s_drawer_bl_slider = lv_slider_create(sheet);
    lv_obj_set_size(s_drawer_bl_slider, 320, 12);
    lv_obj_set_pos(s_drawer_bl_slider, 102, y + 6);
    lv_slider_set_range(s_drawer_bl_slider, 10, 100);
    lv_slider_set_value(s_drawer_bl_slider, bl, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_drawer_bl_slider, th->card_alt, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_drawer_bl_slider, th->primary, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_drawer_bl_slider, th->primary, LV_PART_KNOB);
    lv_obj_add_event_cb(s_drawer_bl_slider, drawer_bl_cb, LV_EVENT_VALUE_CHANGED, NULL);
    y += 42;
  } else {
    s_drawer_bl_lbl = NULL;
    s_drawer_bl_slider = NULL;
  }

  int vol = audio_hal_get_volume();
  char vb[32];
  snprintf(vb, sizeof(vb), "音量 %d%%", vol);
  s_drawer_vol_lbl = ui_create_cn_label(sheet, vb, th->text_muted, false);
  lv_obj_set_pos(s_drawer_vol_lbl, 2, y);

  s_drawer_vol_slider = lv_slider_create(sheet);
  lv_obj_set_size(s_drawer_vol_slider, 320, 12);
  lv_obj_set_pos(s_drawer_vol_slider, 102, y + 6);
  lv_slider_set_range(s_drawer_vol_slider, 0, 100);
  lv_slider_set_value(s_drawer_vol_slider, vol, LV_ANIM_OFF);
  lv_obj_set_style_bg_color(s_drawer_vol_slider, th->card_alt, LV_PART_MAIN);
  lv_obj_set_style_bg_color(s_drawer_vol_slider, th->primary, LV_PART_INDICATOR);
  lv_obj_set_style_bg_color(s_drawer_vol_slider, th->primary, LV_PART_KNOB);
  lv_obj_add_event_cb(s_drawer_vol_slider, drawer_vol_cb, LV_EVENT_VALUE_CHANGED, NULL);
  y += 42;

  // Toggle pills
  s_drawer_night_btn = lv_btn_create(sheet);
  ui_style_pill_btn(s_drawer_night_btn, night ? th->primary : th->card_alt,
                    night ? lv_color_white() : th->text, 12);
  lv_obj_set_size(s_drawer_night_btn, 130, 36);
  lv_obj_set_pos(s_drawer_night_btn, 2, y);
  lv_obj_add_event_cb(s_drawer_night_btn, drawer_night_cb, LV_EVENT_CLICKED, NULL);
  s_drawer_night_lbl = ui_create_cn_label(s_drawer_night_btn,
                                          night ? "夜间模式 开" : "夜间模式 关",
                                          night ? lv_color_white() : th->text, false);
  lv_obj_center(s_drawer_night_lbl);

  s_drawer_mic_btn = lv_btn_create(sheet);
  ui_style_pill_btn(s_drawer_mic_btn, prefs.mic_muted ? th->accent : th->card_alt,
                    prefs.mic_muted ? lv_color_white() : th->text, 12);
  lv_obj_set_size(s_drawer_mic_btn, 130, 36);
  lv_obj_set_pos(s_drawer_mic_btn, 144, y);
  lv_obj_add_event_cb(s_drawer_mic_btn, drawer_mic_cb, LV_EVENT_CLICKED, NULL);
  s_drawer_mic_lbl = ui_create_cn_label(s_drawer_mic_btn,
                                        prefs.mic_muted ? "麦克风已关" : "麦克风开启",
                                        prefs.mic_muted ? lv_color_white() : th->text, false);
  lv_obj_center(s_drawer_mic_lbl);

  lv_obj_t *btn_full = lv_btn_create(sheet);
  ui_style_pill_btn(btn_full, th->primary, lv_color_white(), 12);
  lv_obj_set_size(btn_full, 142, 36);
  lv_obj_set_pos(btn_full, 286, y);
  lv_obj_add_event_cb(btn_full, drawer_full_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *fl = ui_create_cn_label(btn_full, "完整设置", lv_color_white(), false);
  lv_obj_center(fl);

  lv_obj_t *btn_x = lv_btn_create(sheet);
  ui_style_pill_btn(btn_x, th->card_alt, th->text, 12);
  lv_obj_set_size(btn_x, 66, 28);
  lv_obj_align(btn_x, LV_ALIGN_TOP_RIGHT, 0, -2);
  lv_obj_add_event_cb(btn_x, drawer_close_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *xl = ui_create_cn_label(btn_x, "关闭", th->text, false);
  lv_obj_center(xl);
}

void ui_quick_drawer_close(void) {
  if (s_drawer_bg) {
    lv_obj_t *old = s_drawer_bg;
    s_drawer_bg = NULL;
    s_drawer_bl_lbl = NULL;
    s_drawer_bl_slider = NULL;
    s_drawer_vol_lbl = NULL;
    s_drawer_vol_slider = NULL;
    s_drawer_night_btn = NULL;
    s_drawer_night_lbl = NULL;
    s_drawer_mic_btn = NULL;
    s_drawer_mic_lbl = NULL;
    lv_obj_del_async(old);
  }
}

bool ui_quick_drawer_is_open(void) {
  return s_drawer_bg != NULL;
}

// ============================================================================
// Full Settings Page
// ============================================================================

static lv_obj_t *s_scr = NULL;
static lv_obj_t *s_scroll = NULL;
static lv_obj_t *s_confirm_modal = NULL;
static bool s_night = false;

static void back_home_cb(lv_event_t *e) {
  (void)e;
  ui_manager_note_touch();
  ui_manager_goto(UI_PAGE_HOME);
}

static void close_confirm_modal(lv_event_t *e) {
  (void)e;
  if (s_confirm_modal) {
    lv_obj_t *old = s_confirm_modal;
    s_confirm_modal = NULL;
    lv_obj_del_async(old);
  }
}

static void do_reboot_cb(lv_event_t *e) {
  (void)e;
  close_confirm_modal(NULL);
  esp_restart();
}

static void do_factory_reset_cb(lv_event_t *e) {
  (void)e;
  close_confirm_modal(NULL);
  ui_manager_show_toast("正在恢复出厂…", 3000);
  box_prefs_factory_reset();
}

static void show_confirm(const char *title, const char *body, const char *ok_txt,
                         lv_event_cb_t ok_cb, bool danger) {
  if (s_confirm_modal) {
    lv_obj_del(s_confirm_modal);
    s_confirm_modal = NULL;
  }
  const ui_theme_colors_t *th = ui_theme_get(s_night);
  s_confirm_modal = lv_obj_create(lv_layer_top());
  ui_style_reset_box(s_confirm_modal);
  lv_obj_set_size(s_confirm_modal, 480, 320);
  lv_obj_set_style_bg_color(s_confirm_modal, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(s_confirm_modal, LV_OPA_60, 0);
  lv_obj_add_flag(s_confirm_modal, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(s_confirm_modal, close_confirm_modal, LV_EVENT_CLICKED, NULL);

  lv_obj_t *card = lv_obj_create(s_confirm_modal);
  ui_style_card(card, th, 16);
  lv_obj_set_size(card, 340, 180);
  lv_obj_center(card);
  lv_obj_set_style_pad_all(card, 16, 0);
  lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);

  lv_obj_t *tl = ui_create_cn_label(card, title, th->text, true);
  lv_obj_align(tl, LV_ALIGN_TOP_MID, 0, 2);

  lv_obj_t *bl = ui_create_cn_label(card, body, th->text_muted, false);
  lv_obj_set_width(bl, 300);
  lv_label_set_long_mode(bl, LV_LABEL_LONG_WRAP);
  lv_obj_set_style_text_align(bl, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_align(bl, LV_ALIGN_CENTER, 0, -4);

  lv_obj_t *cbtn = lv_btn_create(card);
  ui_style_pill_btn(cbtn, th->card_alt, th->text, 12);
  lv_obj_set_size(cbtn, 124, 38);
  lv_obj_align(cbtn, LV_ALIGN_BOTTOM_LEFT, 4, 0);
  lv_obj_add_event_cb(cbtn, close_confirm_modal, LV_EVENT_CLICKED, NULL);
  lv_obj_t *cl = ui_create_cn_label(cbtn, "取消", th->text, false);
  lv_obj_center(cl);

  lv_obj_t *obtn = lv_btn_create(card);
  ui_style_pill_btn(obtn, danger ? th->danger : th->primary, lv_color_white(), 12);
  lv_obj_set_size(obtn, 124, 38);
  lv_obj_align(obtn, LV_ALIGN_BOTTOM_RIGHT, -4, 0);
  lv_obj_add_event_cb(obtn, ok_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *ol = ui_create_cn_label(obtn, ok_txt, lv_color_white(), false);
  lv_obj_center(ol);
}

static void saved_wifi_click_cb(lv_event_t *e) {
  const char *ssid = (const char *)lv_event_get_user_data(e);
  if (!ssid) return;
  ui_manager_note_touch();
  esp_err_t err = wifi_connect_saved(ssid);
  if (err == ESP_OK) {
    char buf[64];
    snprintf(buf, sizeof(buf), "正在切换至 %s", ssid);
    ui_manager_show_toast(buf, 2200);
  } else {
    ui_manager_show_toast("切换失败，请稍后重试", 2200);
  }
}

static lv_obj_t *s_scan_box = NULL;

static void scan_wifi_cb(lv_event_t *e) {
  (void)e;
  ui_manager_note_touch();
  if (!s_scan_box) return;
  const ui_theme_colors_t *th = ui_theme_get(s_night);
  lv_obj_clean(s_scan_box);

  wifi_scan_item_t items[8];
  size_t count = 0;
  esp_err_t err = wifi_scan_nearby(items, 8, &count);
  if (err != ESP_OK || count == 0) {
    lv_obj_t *lbl = ui_create_cn_label(s_scan_box,
                                       err == ESP_OK ? "未扫描到附近网络" : "正在连接中，暂无法扫描",
                                       th->text_muted, false);
    (void)lbl;
    return;
  }

  for (size_t i = 0; i < count; i++) {
    char line[96];
    snprintf(line, sizeof(line), "%.32s  (%ddBm)%s",
             items[i].ssid, (int)items[i].rssi, items[i].saved ? " · 已保存" : "");
    ui_create_cn_label(s_scan_box, line, items[i].saved ? th->primary : th->text, false);
  }
}

static void vol_slider_cb(lv_event_t *e) {
  int val = (int)lv_slider_get_value(lv_event_get_target(e));
  audio_hal_set_volume(val);
  box_prefs_set_volume((uint8_t)val);
  lv_obj_t *lbl = (lv_obj_t *)lv_event_get_user_data(e);
  if (lbl) {
    char b[32];
    snprintf(b, sizeof(b), "音量 %d%%", val);
    lv_label_set_text(lbl, b);
  }
}

static void day_bl_cb(lv_event_t *e) {
  int val = (int)lv_slider_get_value(lv_event_get_target(e));
  if (val < 10) val = 10;
  box_prefs_set_brightness((uint8_t)val);
  if (!ui_manager_is_night()) screen_set_brightness(val);
  lv_obj_t *lbl = (lv_obj_t *)lv_event_get_user_data(e);
  if (lbl) {
    char b[32];
    snprintf(b, sizeof(b), "日间亮度 %d%%", val);
    lv_label_set_text(lbl, b);
  }
}

static void night_bl_cb(lv_event_t *e) {
  int val = (int)lv_slider_get_value(lv_event_get_target(e));
  if (val < 10) val = 10;
  box_prefs_set_night_brightness((uint8_t)val);
  if (ui_manager_is_night()) screen_set_brightness(val);
  lv_obj_t *lbl = (lv_obj_t *)lv_event_get_user_data(e);
  if (lbl) {
    char b[32];
    snprintf(b, sizeof(b), "夜间亮度 %d%%", val);
    lv_label_set_text(lbl, b);
  }
}

static void sw_prompt_cb(lv_event_t *e) {
  bool on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
  box_prefs_set_prompt_tone(on);
  audio_hal_set_prompt_tone_en(on);
}

static void sw_msg_cb(lv_event_t *e) {
  bool on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
  box_prefs_set_msg_tone(on);
  audio_hal_set_msg_tone_en(on);
}

static void sw_mic_cb(lv_event_t *e) {
  bool on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
  bool muted = !on;
  box_prefs_set_mic_muted(muted);
  audio_hal_set_mic_muted(muted);
  voice_app_set_mic_muted(muted);
}

static void sw_bt_tx_cb(lv_event_t *e) {
  bool on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
  box_prefs_set_bt_tx_en(on);
  audio_hal_set_bt_tx_en(on);
  ui_manager_show_toast(on ? "已开启蓝牙出声" : "已关闭蓝牙，请接有线AUX", 2200);
}

static void sw_24h_cb(lv_event_t *e) {
  bool on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
  box_prefs_set_24h(on);
  ui_manager_apply_prefs();
}

static void async_settings_refresh_cb(void *ud) {
  (void)ud;
  ui_settings_refresh();
}

static void city_btn_cb(lv_event_t *e) {
  const char *city = lv_event_get_user_data(e);
  if (box_prefs_set_weather_city(city) != ESP_OK)
    ui_manager_show_toast("天气城市保存失败", 2000);
  box_sync_request_refresh();
  lv_async_call(async_settings_refresh_cb, NULL);
}

static void night_mode_btn_cb(lv_event_t *e) {
  int mode = (int)(uintptr_t)lv_event_get_user_data(e);
  box_prefs_set_night_mode((box_night_mode_t)mode);
  ui_manager_apply_prefs();
  lv_async_call(async_settings_refresh_cb, NULL);
}

static void adj_night_hour(bool is_start, int delta) {
  box_prefs_t p;
  box_prefs_get(&p);
  int sh = (int)(p.night_start_min / 60) % 24;
  int eh = (int)(p.night_end_min / 60) % 24;
  if (is_start) sh = (sh + delta + 24) % 24;
  else eh = (eh + delta + 24) % 24;
  box_prefs_set_night_window((uint16_t)(sh * 60), (uint16_t)(eh * 60));
  ui_manager_apply_prefs();
  lv_async_call(async_settings_refresh_cb, NULL);
}

static void start_minus_cb(lv_event_t *e) { (void)e; adj_night_hour(true, -1); }
static void start_plus_cb(lv_event_t *e)  { (void)e; adj_night_hour(true, +1); }
static void end_minus_cb(lv_event_t *e)   { (void)e; adj_night_hour(false, -1); }
static void end_plus_cb(lv_event_t *e)    { (void)e; adj_night_hour(false, +1); }

static void touch_test_btn_cb(lv_event_t *e) {
  (void)e;
  ui_manager_note_touch();
  ui_manager_goto(UI_PAGE_TOUCH_TEST);
}

static void check_ota_cb(lv_event_t *e) {
  (void)e;
  ui_manager_note_touch();
  if (cloud_request_update()) {
    ui_manager_show_toast("已发送检查更新请求", 2400);
  } else {
    ui_manager_show_toast("远程通道未连接，无法检查", 2400);
  }
}

static void reboot_btn_cb(lv_event_t *e) {
  (void)e;
  show_confirm("重启设备", "确定要立即重启设备吗？", "确定重启", do_reboot_cb, false);
}

static void factory_btn_cb(lv_event_t *e) {
  (void)e;
  show_confirm("恢复出厂", "将清除Wi-Fi与个人设置，保留云端配置", "确认清除", do_factory_reset_cb, true);
}

static lv_obj_t *make_card(lv_obj_t *parent, const ui_theme_colors_t *th, const char *title) {
  lv_obj_t *card = lv_obj_create(parent);
  ui_style_card(card, th, 14);
  lv_obj_set_width(card, 444);
  lv_obj_set_height(card, LV_SIZE_CONTENT);
  lv_obj_set_style_pad_all(card, 12, 0);
  lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(card, 8, 0);

  lv_obj_t *tl = ui_create_cn_label(card, title, th->primary, true);
  (void)tl;
  return card;
}

static lv_obj_t *make_switch_row(lv_obj_t *card, const ui_theme_colors_t *th,
                                 const char *label, bool checked, lv_event_cb_t cb) {
  lv_obj_t *row = lv_obj_create(card);
  ui_style_reset_box(row);
  lv_obj_set_size(row, 418, 32);

  lv_obj_t *lbl = ui_create_cn_label(row, label, th->text, false);
  lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);

  lv_obj_t *sw = lv_switch_create(row);
  lv_obj_align(sw, LV_ALIGN_RIGHT_MID, 0, 0);
  if (checked) lv_obj_add_state(sw, LV_STATE_CHECKED);
  lv_obj_set_style_bg_color(sw, th->card_alt, LV_PART_MAIN);
  lv_obj_set_style_bg_color(sw, th->primary, LV_PART_INDICATOR | LV_STATE_CHECKED);
  lv_obj_add_event_cb(sw, cb, LV_EVENT_VALUE_CHANGED, NULL);
  return sw;
}

static lv_obj_t *make_slider_row(lv_obj_t *card, const ui_theme_colors_t *th,
                                 const char *text, int min_v, int max_v, int val,
                                 lv_event_cb_t cb) {
  lv_obj_t *row = lv_obj_create(card);
  ui_style_reset_box(row);
  lv_obj_set_size(row, 418, 36);

  lv_obj_t *lbl = ui_create_cn_label(row, text, th->text, false);
  lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);

  lv_obj_t *sl = lv_slider_create(row);
  lv_obj_set_size(sl, 246, 12);
  lv_obj_align(sl, LV_ALIGN_RIGHT_MID, -6, 0);
  lv_slider_set_range(sl, min_v, max_v);
  lv_slider_set_value(sl, val, LV_ANIM_OFF);
  lv_obj_set_style_bg_color(sl, th->card_alt, LV_PART_MAIN);
  lv_obj_set_style_bg_color(sl, th->primary, LV_PART_INDICATOR);
  lv_obj_set_style_bg_color(sl, th->primary, LV_PART_KNOB);
  lv_obj_add_event_cb(sl, cb, LV_EVENT_VALUE_CHANGED, lbl);
  return sl;
}

static char s_saved_ssids[WIFI_MAX_SAVED][33];

static void rebuild_settings_content(void) {
  if (!s_scroll) return;
  lv_obj_clean(s_scroll);
  s_scan_box = NULL;

  const ui_theme_colors_t *th = ui_theme_get(s_night);
  box_prefs_t prefs;
  box_prefs_get(&prefs);

  lv_obj_t *cities = make_card(s_scroll, th, "天气城市");
  lv_obj_t *row = lv_obj_create(cities);
  ui_style_reset_box(row);
  lv_obj_set_size(row, 418, 42);
  const int city_width = (418 - 10 * (BOX_CITY_COUNT - 1)) / BOX_CITY_COUNT;
  for (unsigned i = 0; i < BOX_CITY_COUNT; ++i) {
    const char *name = box_weather_city_name(i);
    bool active = strcmp(prefs.weather_city, name) == 0;
    lv_obj_t *btn = lv_btn_create(row);
    lv_color_t fg = active ? lv_color_white() : th->text;
    ui_style_pill_btn(btn, active ? th->primary : th->card_alt, fg, 12);
    lv_obj_set_size(btn, city_width, 42);
    lv_obj_set_pos(btn, i * (city_width + 10), 0);
    lv_obj_add_event_cb(btn, city_btn_cb, LV_EVENT_CLICKED, (void *)name);
    lv_obj_center(ui_create_cn_label(btn, name, fg, false));
  }

  // --- 1. 网络 ---
  lv_obj_t *c_net = make_card(s_scroll, th, "网络");
  wifi_status_t wst;
  wifi_get_status(&wst);
  char nbuf[128];
  if (wst.sta_up) {
    snprintf(nbuf, sizeof(nbuf), "已连接：%s\nIP：%s  信号：%ddBm",
             wst.sta_ssid, wst.sta_ip, (int)wst.sta_rssi);
  } else if (wst.sta_connecting) {
    snprintf(nbuf, sizeof(nbuf), "状态：正在连接 Wi-Fi…");
  } else {
    snprintf(nbuf, sizeof(nbuf), "状态：未连接 Wi-Fi");
  }
  lv_obj_t *nl = ui_create_cn_label(c_net, nbuf, th->text, false);
  lv_obj_set_width(nl, 416);
  lv_label_set_long_mode(nl, LV_LABEL_LONG_WRAP);

  lv_obj_t *scan_btn = lv_btn_create(c_net);
  ui_style_pill_btn(scan_btn, th->card_alt, th->text, 10);
  lv_obj_set_size(scan_btn, 160, 32);
  lv_obj_add_event_cb(scan_btn, scan_wifi_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *sbl = ui_create_cn_label(scan_btn, "扫描附近网络", th->text, false);
  lv_obj_center(sbl);

  s_scan_box = lv_obj_create(c_net);
  ui_style_reset_box(s_scan_box);
  lv_obj_set_width(s_scan_box, 416);
  lv_obj_set_height(s_scan_box, LV_SIZE_CONTENT);
  lv_obj_set_flex_flow(s_scan_box, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(s_scan_box, 4, 0);

  // Saved networks
  size_t sn = wifi_get_saved_ssids(s_saved_ssids, WIFI_MAX_SAVED);
  if (sn > 0) {
    ui_create_cn_label(c_net, "已保存网络（点击切换）：", th->text_muted, false);
    for (size_t i = 0; i < sn; i++) {
      lv_obj_t *wb = lv_btn_create(c_net);
      bool is_cur = wst.sta_up && strcmp(wst.sta_ssid, s_saved_ssids[i]) == 0;
      ui_style_pill_btn(wb, is_cur ? th->primary_soft : th->card_alt,
                        is_cur ? th->primary : th->text, 10);
      lv_obj_set_size(wb, 300, 30);
      lv_obj_add_event_cb(wb, saved_wifi_click_cb, LV_EVENT_CLICKED, s_saved_ssids[i]);
      char wlbl[64];
      snprintf(wlbl, sizeof(wlbl), "%.32s%s", s_saved_ssids[i], is_cur ? "（当前）" : "");
      lv_obj_t *wl = ui_create_cn_label(wb, wlbl, is_cur ? th->primary : th->text, false);
      lv_obj_align(wl, LV_ALIGN_LEFT_MID, 10, 0);
    }
  }

  // Re-provisioning QR card
  lv_obj_t *qr_row = lv_obj_create(c_net);
  ui_style_reset_box(qr_row);
  lv_obj_set_size(qr_row, 418, 96);
  const char *ap_ssid = wifi_get_ap_ssid();
  char ap_info[128];
  snprintf(ap_info, sizeof(ap_info),
           "重新配网热点：\n%s\n手机打开：\nhttps://192.168.4.1/",
           (ap_ssid && ap_ssid[0]) ? ap_ssid : "XiaoLu-Setup");
  lv_obj_t *ail = ui_create_cn_label(qr_row, ap_info, th->text_muted, false);
  lv_obj_align(ail, LV_ALIGN_LEFT_MID, 0, 0);
#if defined(LV_USE_QRCODE) && LV_USE_QRCODE
  lv_obj_t *qr = lv_qrcode_create(qr_row, 84, lv_color_black(), lv_color_white());
  const char *qr_url = "https://192.168.4.1/";
  lv_qrcode_update(qr, qr_url, strlen(qr_url));
  lv_obj_align(qr, LV_ALIGN_RIGHT_MID, -4, 0);
#endif

  // --- 2. 声音与隐私 ---
  lv_obj_t *c_aud = make_card(s_scroll, th, "声音与隐私");
  char vb[32];
  snprintf(vb, sizeof(vb), "音量 %d%%", audio_hal_get_volume());
  make_slider_row(c_aud, th, vb, 0, 100, audio_hal_get_volume(), vol_slider_cb);
  make_switch_row(c_aud, th, "提示音（唤醒/结束/错误）", prefs.prompt_tone_en, sw_prompt_cb);
  make_switch_row(c_aud, th, "新留言提示音", prefs.msg_tone_en, sw_msg_cb);
  make_switch_row(c_aud, th, "麦克风开启", !prefs.mic_muted, sw_mic_cb);
  make_switch_row(c_aud, th, "蓝牙出声（关=有线）", prefs.bt_tx_en, sw_bt_tx_cb);

  // --- 3. 显示 ---
  lv_obj_t *c_disp = make_card(s_scroll, th, "显示");
  ui_create_cn_label(c_disp, "屏幕常亮（夜间自动切换深色低亮度）", th->text_muted, false);
  make_switch_row(c_disp, th, "24小时制时钟", prefs.use_24h, sw_24h_cb);
  if (prefs.backlight_pwm_ok) {
    char db[32], nb[32];
    snprintf(db, sizeof(db), "日间亮度 %d%%", prefs.brightness_pct);
    snprintf(nb, sizeof(nb), "夜间亮度 %d%%", prefs.night_brightness_pct);
    make_slider_row(c_disp, th, db, 10, 100, prefs.brightness_pct, day_bl_cb);
    make_slider_row(c_disp, th, nb, 10, 100, prefs.night_brightness_pct, night_bl_cb);
  }
  lv_obj_t *tt_btn = lv_btn_create(c_disp);
  ui_style_pill_btn(tt_btn, th->card_alt, th->text, 10);
  lv_obj_set_size(tt_btn, 160, 34);
  lv_obj_add_event_cb(tt_btn, touch_test_btn_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *ttl = ui_create_cn_label(tt_btn, "触摸校准测试", th->text, false);
  lv_obj_center(ttl);

  // --- 4. 夜间模式 ---
  lv_obj_t *c_night = make_card(s_scroll, th, "夜间模式");
  lv_obj_t *mrow = lv_obj_create(c_night);
  ui_style_reset_box(mrow);
  lv_obj_set_size(mrow, 418, 36);
  const char *mnames[3] = {"关", "开", "定时"};
  for (int i = 0; i < 3; i++) {
    bool act = (prefs.night_mode == (uint8_t)i);
    lv_obj_t *mb = lv_btn_create(mrow);
    ui_style_pill_btn(mb, act ? th->primary : th->card_alt,
                      act ? lv_color_white() : th->text, 12);
    lv_obj_set_size(mb, 110, 34);
    lv_obj_set_pos(mb, i * 124, 0);
    lv_obj_add_event_cb(mb, night_mode_btn_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
    lv_obj_t *ml = ui_create_cn_label(mb, mnames[i], act ? lv_color_white() : th->text, false);
    lv_obj_center(ml);
  }

  lv_obj_t *trow = lv_obj_create(c_night);
  ui_style_reset_box(trow);
  lv_obj_set_size(trow, 418, 36);
  int sh = (int)(prefs.night_start_min / 60) % 24;
  int eh = (int)(prefs.night_end_min / 60) % 24;
  char hb[32];

  lv_obj_t *sm = lv_btn_create(trow);
  ui_style_pill_btn(sm, th->card_alt, th->text, 8);
  lv_obj_set_size(sm, 34, 30);
  lv_obj_set_pos(sm, 0, 3);
  lv_obj_add_event_cb(sm, start_minus_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_center(ui_create_icon_label(sm, LV_SYMBOL_MINUS, th->text, true));

  snprintf(hb, sizeof(hb), "开始 %02d:00", sh);
  lv_obj_t *slbl = ui_create_cn_label(trow, hb, th->text, false);
  lv_obj_set_pos(slbl, 42, 7);

  lv_obj_t *sp = lv_btn_create(trow);
  ui_style_pill_btn(sp, th->card_alt, th->text, 8);
  lv_obj_set_size(sp, 34, 30);
  lv_obj_set_pos(sp, 134, 3);
  lv_obj_add_event_cb(sp, start_plus_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_center(ui_create_icon_label(sp, LV_SYMBOL_PLUS, th->text, true));

  lv_obj_t *em = lv_btn_create(trow);
  ui_style_pill_btn(em, th->card_alt, th->text, 8);
  lv_obj_set_size(em, 34, 30);
  lv_obj_set_pos(em, 212, 3);
  lv_obj_add_event_cb(em, end_minus_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_center(ui_create_icon_label(em, LV_SYMBOL_MINUS, th->text, true));

  snprintf(hb, sizeof(hb), "结束 %02d:00", eh);
  lv_obj_t *elbl = ui_create_cn_label(trow, hb, th->text, false);
  lv_obj_set_pos(elbl, 254, 7);

  lv_obj_t *ep = lv_btn_create(trow);
  ui_style_pill_btn(ep, th->card_alt, th->text, 8);
  lv_obj_set_size(ep, 34, 30);
  lv_obj_set_pos(ep, 346, 3);
  lv_obj_add_event_cb(ep, end_plus_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_center(ui_create_icon_label(ep, LV_SYMBOL_PLUS, th->text, true));

  // --- 5. 设备 ---
  lv_obj_t *c_dev = make_card(s_scroll, th, "设备");
  char fv[64];
  snprintf(fv, sizeof(fv), "固件版本：%s", ota_running_version());
  ui_create_cn_label(c_dev, fv, th->text, false);

  lv_obj_t *drow = lv_obj_create(c_dev);
  ui_style_reset_box(drow);
  lv_obj_set_size(drow, 418, 38);

  lv_obj_t *ota_btn = lv_btn_create(drow);
  ui_style_pill_btn(ota_btn, th->primary, lv_color_white(), 12);
  lv_obj_set_size(ota_btn, 126, 36);
  lv_obj_set_pos(ota_btn, 0, 0);
  lv_obj_add_event_cb(ota_btn, check_ota_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *ol = ui_create_cn_label(ota_btn, "检查更新", lv_color_white(), false);
  lv_obj_center(ol);

  lv_obj_t *rb_btn = lv_btn_create(drow);
  ui_style_pill_btn(rb_btn, th->card_alt, th->text, 12);
  lv_obj_set_size(rb_btn, 126, 36);
  lv_obj_set_pos(rb_btn, 142, 0);
  lv_obj_add_event_cb(rb_btn, reboot_btn_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *rbl = ui_create_cn_label(rb_btn, "重启设备", th->text, false);
  lv_obj_center(rbl);

  lv_obj_t *fr_btn = lv_btn_create(drow);
  ui_style_pill_btn(fr_btn, th->danger, lv_color_white(), 12);
  lv_obj_set_size(fr_btn, 126, 36);
  lv_obj_set_pos(fr_btn, 284, 0);
  lv_obj_add_event_cb(fr_btn, factory_btn_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *frl = ui_create_cn_label(fr_btn, "恢复出厂", lv_color_white(), false);
  lv_obj_center(frl);
}

static lv_obj_t *s_hdr_bar = NULL;
static lv_obj_t *s_hdr_back = NULL;
static lv_obj_t *s_hdr_back_icon = NULL;
static lv_obj_t *s_hdr_title = NULL;

lv_obj_t *ui_settings_create(void) {
  if (s_scr) return s_scr;
  const ui_theme_colors_t *th = ui_theme_get(false);

  s_scr = lv_obj_create(NULL);
  ui_style_screen(s_scr, th);

  s_hdr_bar = lv_obj_create(s_scr);
  ui_style_reset_box(s_hdr_bar);
  lv_obj_set_size(s_hdr_bar, 480, 44);
  lv_obj_set_pos(s_hdr_bar, 0, 0);
  lv_obj_set_style_bg_color(s_hdr_bar, th->bar_bg, 0);
  lv_obj_set_style_bg_opa(s_hdr_bar, LV_OPA_COVER, 0);

  s_hdr_back = lv_btn_create(s_hdr_bar);
  ui_style_pill_btn(s_hdr_back, th->card_alt, th->text, 12);
  lv_obj_set_size(s_hdr_back, 76, 30);
  lv_obj_align(s_hdr_back, LV_ALIGN_LEFT_MID, 10, 0);
  lv_obj_add_event_cb(s_hdr_back, back_home_cb, LV_EVENT_CLICKED, NULL);
  s_hdr_back_icon = ui_create_icon_label(s_hdr_back, LV_SYMBOL_LEFT, th->text, true);
  lv_obj_center(s_hdr_back_icon);

  s_hdr_title = ui_create_cn_label(s_hdr_bar, "设置", th->text, true);
  lv_obj_align(s_hdr_title, LV_ALIGN_CENTER, 0, 0);

  s_scroll = lv_obj_create(s_scr);
  ui_style_reset_box(s_scroll);
  lv_obj_set_size(s_scroll, 480, 276);
  lv_obj_set_pos(s_scroll, 0, 44);
  lv_obj_add_flag(s_scroll, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_scroll_dir(s_scroll, LV_DIR_VER);
  lv_obj_set_style_pad_all(s_scroll, 12, 0);
  lv_obj_set_style_pad_row(s_scroll, 10, 0);
  lv_obj_set_flex_flow(s_scroll, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(s_scroll, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

  rebuild_settings_content();
  return s_scr;
}

void ui_settings_apply_theme(bool night) {
  if (!s_scr) return;
  s_night = night;
  const ui_theme_colors_t *th = ui_theme_get(night);
  ui_style_screen(s_scr, th);
  lv_obj_set_style_bg_color(s_hdr_bar, th->bar_bg, 0);
  ui_style_pill_btn(s_hdr_back, th->card_alt, th->text, 12);
  lv_obj_set_style_text_color(s_hdr_back_icon, th->text, 0);
  lv_obj_set_style_text_color(s_hdr_title, th->text, 0);
  rebuild_settings_content();
}

void ui_settings_refresh(void) {
  if (!s_scr) return;
  rebuild_settings_content();
}

// ============================================================================
// Touch Calibration Test Screen
// ============================================================================

#define TT_COUNT 9
static lv_obj_t *s_tt_scr = NULL;
static lv_obj_t *s_tt_targets[TT_COUNT];
static lv_obj_t *s_tt_readout = NULL;
static bool s_tt_hit[TT_COUNT];
static bool s_tt_night = false;

static void tt_back_cb(lv_event_t *e) {
  (void)e;
  ui_manager_note_touch();
  ui_manager_goto(UI_PAGE_SETTINGS);
}

static void tt_target_cb(lv_event_t *e) {
  int idx = (int)(uintptr_t)lv_event_get_user_data(e);
  if (idx < 0 || idx >= TT_COUNT) return;
  s_tt_hit[idx] = true;
  const ui_theme_colors_t *th = ui_theme_get(s_tt_night);
  lv_obj_set_style_bg_color(s_tt_targets[idx], th->ok, 0);
  lv_obj_set_style_border_color(s_tt_targets[idx], th->ok, 0);
}

lv_obj_t *ui_touch_test_create(void) {
  if (s_tt_scr) return s_tt_scr;
  const ui_theme_colors_t *th = ui_theme_get(s_tt_night);
  memset(s_tt_hit, 0, sizeof(s_tt_hit));

  s_tt_scr = lv_obj_create(NULL);
  ui_style_screen(s_tt_scr, th);

  // 4 corner targets + center target
  static const struct { lv_coord_t x, y, w, h; const char *lbl; } pts[TT_COUNT] = {
      {8, 8, 46, 46, "左上"},
      {426, 8, 46, 46, "右上"},
      {8, 200, 46, 46, "左下"},
      {426, 200, 46, 46, "右下"},
      {210, 112, 60, 46, "中心"},
      // 4 bottom entry zones matching Home 120x64 action bar
      {2, 258, 116, 58, "信封区"},
      {122, 258, 116, 58, "想你区"},
      {242, 258, 116, 58, "语音区"},
      {362, 258, 116, 58, "音乐区"},
  };

  for (int i = 0; i < TT_COUNT; i++) {
    lv_obj_t *b = lv_btn_create(s_tt_scr);
    ui_style_pill_btn(b, th->card_alt, th->text, 10);
    lv_obj_set_style_border_color(b, th->primary, 0);
    lv_obj_set_style_border_width(b, 2, 0);
    lv_obj_set_size(b, pts[i].w, pts[i].h);
    lv_obj_set_pos(b, pts[i].x, pts[i].y);
    lv_obj_add_event_cb(b, tt_target_cb, LV_EVENT_PRESSED, (void *)(uintptr_t)i);
    lv_obj_t *lbl = ui_create_cn_label(b, pts[i].lbl, th->text, false);
    lv_obj_center(lbl);
    s_tt_targets[i] = b;
  }

  s_tt_readout = ui_create_cn_label(s_tt_scr, "点击各目标测试触摸\nx: -- y: --", th->text, false);
  lv_obj_set_style_text_align(s_tt_readout, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_align(s_tt_readout, LV_ALIGN_TOP_MID, 0, 22);

  lv_obj_t *back = lv_btn_create(s_tt_scr);
  ui_style_pill_btn(back, th->primary, lv_color_white(), 12);
  lv_obj_set_size(back, 96, 34);
  lv_obj_align(back, LV_ALIGN_TOP_MID, 0, 172);
  lv_obj_add_event_cb(back, tt_back_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *bl = ui_create_cn_label(back, "返回", lv_color_white(), false);
  lv_obj_center(bl);

  return s_tt_scr;
}

void ui_touch_test_destroy(void) {
  if (s_tt_scr) {
    lv_obj_t *old = s_tt_scr;
    s_tt_scr = NULL;
    s_tt_readout = NULL;
    memset(s_tt_targets, 0, sizeof(s_tt_targets));
    lv_obj_del_async(old);
  }
}

void ui_touch_test_apply_theme(bool night) {
  s_tt_night = night;
  if (!s_tt_scr) return;
  const ui_theme_colors_t *th = ui_theme_get(night);
  ui_style_screen(s_tt_scr, th);
  lv_obj_set_style_text_color(s_tt_readout, th->text, 0);
}

void ui_touch_test_tick(void) {
  if (!s_tt_scr || !s_tt_readout) return;
  int x = 0, y = 0, rx = 0, ry = 0;
  bool ok = screen_touch_read(&x, &y);
  bool rok = screen_touch_read_raw(&rx, &ry);
  if (ok || rok) {
    char buf[80];
    snprintf(buf, sizeof(buf), "触摸坐标  x:%d  y:%d\n原始坐标  rx:%d  ry:%d",
             x, y, rx, ry);
    lv_label_set_text(s_tt_readout, buf);
  }
}
