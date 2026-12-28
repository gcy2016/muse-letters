#include "ui_home.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "audio_hal.h"
#include "box_prefs.h"
#include "box_sync.h"
#include "music_player.h"
#include "ui_fonts.h"
#include "ui_lulu.h"
#include "ui_manager.h"
#include "ui_theme.h"
#include "ui_voice.h"
#include "voice_app.h"
#include "wifi_ap.h"

static lv_obj_t *s_scr = NULL;

// Top status bar (0,0) 480x32
static lv_obj_t *s_top_bar = NULL;
static lv_obj_t *s_wifi_icon = NULL;
static lv_obj_t *s_wifi_txt = NULL;
static lv_obj_t *s_mic_mute_pill = NULL;
static lv_obj_t *s_mic_mute_icon = NULL;
static lv_obj_t *s_unread_pill = NULL;
static lv_obj_t *s_unread_icon = NULL;
static lv_obj_t *s_unread_lbl = NULL;
static lv_obj_t *s_music_pill = NULL;
static lv_obj_t *s_music_icon = NULL;

// Left info panel (0,32) 120x224
static lv_obj_t *s_left_card = NULL;
static lv_obj_t *s_time_lbl = NULL;
static lv_obj_t *s_range_lbl = NULL;
static lv_obj_t *s_date_lbl = NULL;
static lv_obj_t *s_wday_lbl = NULL;
static lv_obj_t *s_weather_lbl = NULL;
static lv_obj_t *s_temp_lbl = NULL;
static lv_obj_t *s_stale_lbl = NULL;

// Center lulu panel (120,32) 240x224
static lv_obj_t *s_center_panel = NULL;
static ui_lulu_t *s_lulu = NULL;

// Right interact panel (360,32) 120x224
static lv_obj_t *s_right_card = NULL;
static lv_obj_t *s_tag_pill = NULL;
static lv_obj_t *s_tag_lbl = NULL;
static lv_obj_t *s_love_lbl = NULL;
static lv_obj_t *s_quote_lbl = NULL;

// Bottom action bar (0,256) 480x64
static lv_obj_t *s_bot_bar = NULL;
static lv_obj_t *s_btn_msg = NULL;
static lv_obj_t *s_btn_msg_icon = NULL;
static lv_obj_t *s_btn_msg_lbl = NULL;
static lv_obj_t *s_btn_msg_badge = NULL;
static lv_obj_t *s_btn_msg_badge_lbl = NULL;

static lv_obj_t *s_btn_heart = NULL;
static lv_obj_t *s_heart_icon_parts[3];
static lv_obj_t *s_btn_heart_lbl = NULL;

static lv_obj_t *s_btn_mic = NULL;
static lv_obj_t *s_mic_cap = NULL;
static lv_obj_t *s_mic_arc = NULL;
static lv_obj_t *s_mic_stem = NULL;
static lv_obj_t *s_btn_mic_lbl = NULL;

static lv_obj_t *s_btn_music = NULL;
static lv_obj_t *s_btn_music_icon = NULL;
static lv_obj_t *s_btn_music_lbl = NULL;

// Modals
static lv_obj_t *s_clock_modal = NULL;
static lv_obj_t *s_clock_modal_time = NULL;
static lv_obj_t *s_clock_modal_date = NULL;
static lv_obj_t *s_forecast = NULL;
static lv_obj_t *s_quote_modal = NULL;
static lv_obj_t *s_quote_body_lbl = NULL;
static lv_obj_t *s_quote_prev = NULL;
static lv_obj_t *s_quote_next = NULL;
static lv_obj_t *s_quote_pg_lbl = NULL;
static char s_quote_full[BOX_QUOTE_LONG_LEN + 4];
static size_t s_quote_offsets[16];
static size_t s_quote_pages = 1;
static size_t s_quote_page = 0;

static bool s_night = false;

static const char *weekday_cn(int wday) {
  static const char *names[7] = {
      "星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六"};
  if (wday < 0 || wday > 6) return "星期?";
  return names[wday];
}

static const char *weather_icon_cn(box_weather_icon_t icon) {
  switch (icon) {
    case BOX_WEATHER_SUNNY: return "晴";
    case BOX_WEATHER_CLOUDY: return "多云";
    case BOX_WEATHER_OVERCAST: return "阴";
    case BOX_WEATHER_RAIN: return "雨";
    case BOX_WEATHER_SNOW: return "雪";
    case BOX_WEATHER_FOG: return "雾";
    case BOX_WEATHER_THUNDER: return "雷";
    default: return "天气";
  }
}

// --- Modal helpers ----------------------------------------------------------

static void clock_modal_close_cb(lv_event_t *e) {
  (void)e;
  if (s_clock_modal) {
    lv_obj_t *old = s_clock_modal;
    s_clock_modal = NULL;
    s_clock_modal_time = NULL;
    s_clock_modal_date = NULL;
    s_forecast = NULL;
    lv_obj_del_async(old);
  }
}

static void open_clock_modal(void) {
  if (s_clock_modal) return;
  const ui_theme_colors_t *th = ui_theme_get(s_night);
  s_clock_modal = lv_obj_create(lv_layer_top());
  ui_style_reset_box(s_clock_modal);
  lv_obj_set_size(s_clock_modal, 480, 320);
  lv_obj_set_style_bg_color(s_clock_modal, th->bg, 0);
  lv_obj_set_style_bg_opa(s_clock_modal, LV_OPA_COVER, 0);
  lv_obj_add_flag(s_clock_modal, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(s_clock_modal, clock_modal_close_cb, LV_EVENT_CLICKED, NULL);

  s_clock_modal_time = lv_label_create(s_clock_modal);
  lv_obj_set_style_text_font(s_clock_modal_time, &font_clock_48, 0);
  lv_obj_set_style_text_color(s_clock_modal_time, th->clock, 0);
  lv_obj_set_width(s_clock_modal_time, 180);
  lv_obj_set_style_text_align(s_clock_modal_time, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_style_transform_pivot_x(s_clock_modal_time, 90, 0);
  lv_obj_set_style_transform_pivot_y(s_clock_modal_time, 32, 0);
  lv_obj_set_style_transform_zoom(s_clock_modal_time, 420, 0);
  lv_obj_align(s_clock_modal_time, LV_ALIGN_TOP_MID, 0, 20);
  lv_obj_clear_flag(s_clock_modal_time, LV_OBJ_FLAG_CLICKABLE);

  s_clock_modal_date = ui_create_cn_label(s_clock_modal, "", th->text_muted, true);
  lv_obj_align(s_clock_modal_date, LV_ALIGN_TOP_MID, 0, 94);
  s_forecast = ui_create_cn_label(s_clock_modal, "", th->text, true);
  lv_obj_set_style_text_align(s_forecast, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_style_text_line_space(s_forecast, 6, 0);
  lv_obj_align(s_forecast, LV_ALIGN_TOP_MID, 0, 132);

  lv_obj_t *hint = ui_create_cn_label(s_clock_modal, "Open-Meteo   ·   轻触任意处返回", th->text_muted, false);
  lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -18);

  ui_home_refresh();
}

static size_t quote_utf8_len(unsigned char c) {
  if ((c & 0x80) == 0) return 1;
  if ((c & 0xE0) == 0xC0) return 2;
  if ((c & 0xF0) == 0xE0) return 3;
  if ((c & 0xF8) == 0xF0) return 4;
  return 1;
}

static size_t quote_paginate(const char *s, size_t max_units, size_t line_units,
                             size_t *offsets, size_t max_pages) {
  if (!s || !s[0] || max_pages == 0) return 1;
  size_t len = strlen(s);
  size_t pages = 0;
  size_t pos = 0;
  while (pos < len && pages < max_pages) {
    offsets[pages++] = pos;
    size_t units = 0;
    while (pos < len) {
      unsigned char c = (unsigned char)s[pos];
      size_t clen = quote_utf8_len(c);
      if (pos + clen > len) clen = len - pos;
      size_t u = (c == '\n') ? line_units : (clen > 1 ? 2 : 1);
      if (units > 0 && units + u > max_units) break;
      units += u;
      pos += clen;
    }
  }
  offsets[pages] = len;
  return pages > 0 ? pages : 1;
}

static void render_quote_page(void) {
  if (!s_quote_body_lbl) return;
  if (s_quote_page >= s_quote_pages) s_quote_page = s_quote_pages - 1;
  size_t start = s_quote_offsets[s_quote_page];
  size_t end = s_quote_offsets[s_quote_page + 1];
  size_t n = (end > start) ? (end - start) : 0;
  char buf[BOX_QUOTE_LONG_LEN + 4];
  if (n >= sizeof(buf)) n = sizeof(buf) - 1;
  memcpy(buf, s_quote_full + start, n);
  buf[n] = '\0';
  lv_label_set_text(s_quote_body_lbl, buf);
  if (s_quote_pg_lbl) {
    char pb[16];
    snprintf(pb, sizeof(pb), "%u/%u", (unsigned)(s_quote_page + 1), (unsigned)s_quote_pages);
    lv_label_set_text(s_quote_pg_lbl, pb);
  }
  if (s_quote_prev) {
    bool ok = s_quote_page > 0;
    if (ok) lv_obj_clear_state(s_quote_prev, LV_STATE_DISABLED);
    else lv_obj_add_state(s_quote_prev, LV_STATE_DISABLED);
    lv_obj_set_style_opa(s_quote_prev, ok ? LV_OPA_COVER : LV_OPA_40, 0);
  }
  if (s_quote_next) {
    bool ok = s_quote_page + 1 < s_quote_pages;
    if (ok) lv_obj_clear_state(s_quote_next, LV_STATE_DISABLED);
    else lv_obj_add_state(s_quote_next, LV_STATE_DISABLED);
    lv_obj_set_style_opa(s_quote_next, ok ? LV_OPA_COVER : LV_OPA_40, 0);
  }
}

static void quote_prev_cb(lv_event_t *e) {
  (void)e;
  if (s_quote_page > 0) {
    s_quote_page--;
    render_quote_page();
  }
}

static void quote_next_cb(lv_event_t *e) {
  (void)e;
  if (s_quote_page + 1 < s_quote_pages) {
    s_quote_page++;
    render_quote_page();
  }
}

static void quote_modal_close_cb(lv_event_t *e) {
  (void)e;
  if (s_quote_modal) {
    lv_obj_t *old = s_quote_modal;
    s_quote_modal = NULL;
    s_quote_body_lbl = NULL;
    s_quote_prev = NULL;
    s_quote_next = NULL;
    s_quote_pg_lbl = NULL;
    lv_obj_del_async(old);
  }
}

static void quote_voice_btn_cb(lv_event_t *e) {
  (void)e;
  box_daily_t d;
  box_sync_get_daily(&d);
  if (d.voice_url[0]) {
    music_play_track(d.voice_url, d.special_title[0] ? d.special_title : "每日语音", "小噜", 0);
    quote_modal_close_cb(NULL);
    ui_manager_goto(UI_PAGE_MUSIC);
  }
}

static void open_quote_modal(void) {
  if (s_quote_modal) return;
  box_daily_t d;
  box_sync_get_daily(&d);
  const ui_theme_colors_t *th = ui_theme_get(s_night);

  s_quote_modal = lv_obj_create(lv_layer_top());
  ui_style_reset_box(s_quote_modal);
  lv_obj_set_size(s_quote_modal, 480, 320);
  lv_obj_set_style_bg_color(s_quote_modal, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(s_quote_modal, LV_OPA_60, 0);
  lv_obj_add_flag(s_quote_modal, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(s_quote_modal, quote_modal_close_cb, LV_EVENT_CLICKED, NULL);

  lv_obj_t *card = lv_obj_create(s_quote_modal);
  ui_style_card(card, th, 16);
  lv_obj_set_size(card, 390, 240);
  lv_obj_center(card);
  lv_obj_set_style_pad_all(card, 16, 0);
  lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);

  const char *title_txt = d.special_title[0] ? d.special_title : "今日寄语";
  lv_obj_t *title = ui_create_cn_label(card, title_txt, th->primary, true);
  lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 0);

  const char *body_txt = d.long_text[0] ? d.long_text : (d.short_text[0] ? d.short_text : "今天也要开开心心呀～");
  strlcpy(s_quote_full, body_txt, sizeof(s_quote_full));
  s_quote_pages = quote_paginate(s_quote_full, 200, 40, s_quote_offsets, 15);
  s_quote_page = 0;

  lv_obj_t *box = lv_obj_create(card);
  ui_style_reset_box(box);
  lv_obj_set_size(box, 356, 134);
  lv_obj_align(box, LV_ALIGN_TOP_LEFT, 0, 32);

  s_quote_body_lbl = ui_create_cn_label(box, "", th->text, false);
  lv_obj_set_width(s_quote_body_lbl, 352);
  lv_label_set_long_mode(s_quote_body_lbl, LV_LABEL_LONG_WRAP);

  if (d.voice_url[0]) {
    lv_obj_t *vbtn = lv_btn_create(card);
    ui_style_pill_btn(vbtn, th->primary, lv_color_white(), 12);
    lv_obj_set_size(vbtn, 100, 36);
    lv_obj_align(vbtn, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_add_event_cb(vbtn, quote_voice_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_center(ui_create_cn_label(vbtn, "播放语音", lv_color_white(), false));
  }

  if (s_quote_pages > 1) {
    lv_coord_t px = d.voice_url[0] ? 108 : 0;
    s_quote_prev = lv_btn_create(card);
    ui_style_pill_btn(s_quote_prev, th->card_alt, th->text, 10);
    lv_obj_set_size(s_quote_prev, 44, 36);
    lv_obj_align(s_quote_prev, LV_ALIGN_BOTTOM_LEFT, px, 0);
    lv_obj_add_event_cb(s_quote_prev, quote_prev_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_center(ui_create_icon_label(s_quote_prev, LV_SYMBOL_LEFT, th->text, true));

    s_quote_pg_lbl = ui_create_cn_label(card, "1/1", th->text_muted, false);
    lv_obj_set_width(s_quote_pg_lbl, 46);
    lv_obj_set_style_text_align(s_quote_pg_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_quote_pg_lbl, LV_ALIGN_BOTTOM_LEFT, px + 46, -8);

    s_quote_next = lv_btn_create(card);
    ui_style_pill_btn(s_quote_next, th->card_alt, th->text, 10);
    lv_obj_set_size(s_quote_next, 44, 36);
    lv_obj_align(s_quote_next, LV_ALIGN_BOTTOM_LEFT, px + 94, 0);
    lv_obj_add_event_cb(s_quote_next, quote_next_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_center(ui_create_icon_label(s_quote_next, LV_SYMBOL_RIGHT, th->text, true));
  }

  render_quote_page();

  lv_obj_t *cbtn = lv_btn_create(card);
  ui_style_pill_btn(cbtn, th->card_alt, th->text, 12);
  lv_obj_set_size(cbtn, 88, 36);
  lv_obj_align(cbtn, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
  lv_obj_add_event_cb(cbtn, quote_modal_close_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *cl = ui_create_cn_label(cbtn, "关闭", th->text, false);
  lv_obj_center(cl);
}

// --- Event callbacks --------------------------------------------------------

static void top_bar_click_cb(lv_event_t *e) {
  (void)e;
  if (ui_manager_swipe_consumed()) return;
  ui_manager_note_touch();
  ui_manager_open_quick_settings();
}

static void music_pill_click_cb(lv_event_t *e) {
  (void)e;
  if (ui_manager_swipe_consumed()) return;
  ui_manager_note_touch();
  ui_manager_goto(UI_PAGE_MUSIC);
}

static void left_card_click_cb(lv_event_t *e) {
  (void)e;
  if (ui_manager_swipe_consumed()) return;
  ui_manager_note_touch();
  open_clock_modal();
}

static void right_card_click_cb(lv_event_t *e) {
  (void)e;
  if (ui_manager_swipe_consumed()) return;
  ui_manager_note_touch();
  open_quote_modal();
}

static void btn_msg_cb(lv_event_t *e) {
  (void)e;
  if (ui_manager_swipe_consumed()) return;
  ui_manager_note_touch();
  ui_manager_goto(UI_PAGE_INTERACT);
}

static void send_miss_you_action(void *ud);

static void heart_anim_exec(void *var, int32_t v) {
  lv_obj_t *obj = (lv_obj_t *)var;
  lv_obj_set_style_transform_zoom(obj, (lv_coord_t)v, 0);
}

static void bounce_heart(void) {
  if (!s_btn_heart) return;
  lv_anim_t a;
  lv_anim_init(&a);
  lv_anim_set_var(&a, s_btn_heart);
  lv_anim_set_values(&a, 290, 256);
  lv_anim_set_time(&a, 260);
  lv_anim_set_exec_cb(&a, heart_anim_exec);
  lv_anim_start(&a);
}

static void home_miss_done_cb(miss_you_result_t r, void *ud) {
  (void)ud;
  if (r == MISS_YOU_OK) {
    ui_manager_show_toast("已经告诉噜噜小兵啦～", 2400);
  } else {
    ui_manager_show_toast_cb("未发出，点此重试", 4500, send_miss_you_action, NULL);
  }
}

static void send_miss_you_action(void *ud) {
  (void)ud;
  miss_you_result_t r = box_send_miss_you_async(home_miss_done_cb, NULL);
  switch (r) {
    case MISS_YOU_SENDING:
      bounce_heart();
      ui_lulu_set_mood(s_lulu, LULU_MOOD_SMILE, 2500);
      ui_manager_show_toast("正在告诉噜噜小兵…", 3500);
      break;
    case MISS_YOU_OK:
      bounce_heart();
      ui_lulu_set_mood(s_lulu, LULU_MOOD_SMILE, 2500);
      ui_manager_show_toast("已经告诉噜噜小兵啦～", 2400);
      break;
    case MISS_YOU_THROTTLED:
      bounce_heart();
      break;
    case MISS_YOU_NOT_CONNECTED:
      bounce_heart();
      ui_manager_show_toast("远程通道暂未开通", 2400);
      break;
    case MISS_YOU_OFFLINE:
    case MISS_YOU_FAILED:
      ui_manager_show_toast_cb("未发出，点此重试", 4500, send_miss_you_action, NULL);
      break;
  }
}

static void btn_heart_cb(lv_event_t *e) {
  (void)e;
  if (ui_manager_swipe_consumed()) return;
  ui_manager_note_touch();
  send_miss_you_action(NULL);
}

static void btn_mic_cb(lv_event_t *e) {
  (void)e;
  if (ui_manager_swipe_consumed()) return;
  ui_manager_note_touch();
  if (!audio_hal_mic_ready()) {
    ui_manager_goto(UI_PAGE_VOICE);
    ui_voice_handle_event(VOICE_UI_EVT_ERROR, VOICE_ERR_MIC_FAIL, 0, NULL);
    return;
  }
  voice_app_trigger_listen();
}

static void btn_music_cb(lv_event_t *e) {
  (void)e;
  if (ui_manager_swipe_consumed()) return;
  ui_manager_note_touch();
  ui_manager_goto(UI_PAGE_MUSIC);
}

static void build_heart_icon(lv_obj_t *parent, lv_color_t color) {
  lv_obj_t *wrap = lv_obj_create(parent);
  ui_style_reset_box(wrap);
  lv_obj_set_size(wrap, 22, 20);
  lv_obj_align(wrap, LV_ALIGN_TOP_MID, 0, 10);
  lv_obj_clear_flag(wrap, LV_OBJ_FLAG_CLICKABLE);

  lv_obj_t *l = lv_obj_create(wrap);
  ui_style_reset_box(l);
  lv_obj_set_size(l, 11, 11);
  lv_obj_set_pos(l, 1, 1);
  lv_obj_set_style_bg_color(l, color, 0);
  lv_obj_set_style_bg_opa(l, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(l, LV_RADIUS_CIRCLE, 0);
  lv_obj_clear_flag(l, LV_OBJ_FLAG_CLICKABLE);

  lv_obj_t *r = lv_obj_create(wrap);
  ui_style_reset_box(r);
  lv_obj_set_size(r, 11, 11);
  lv_obj_set_pos(r, 10, 1);
  lv_obj_set_style_bg_color(r, color, 0);
  lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(r, LV_RADIUS_CIRCLE, 0);
  lv_obj_clear_flag(r, LV_OBJ_FLAG_CLICKABLE);

  lv_obj_t *d = lv_obj_create(wrap);
  ui_style_reset_box(d);
  lv_obj_set_size(d, 12, 12);
  lv_obj_set_pos(d, 5, 5);
  lv_obj_set_style_bg_color(d, color, 0);
  lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(d, 2, 0);
  lv_obj_set_style_transform_pivot_x(d, 6, 0);
  lv_obj_set_style_transform_pivot_y(d, 6, 0);
  lv_obj_set_style_transform_angle(d, 450, 0);
  lv_obj_clear_flag(d, LV_OBJ_FLAG_CLICKABLE);

  s_heart_icon_parts[0] = l;
  s_heart_icon_parts[1] = r;
  s_heart_icon_parts[2] = d;
}

static void build_mic_icon(lv_obj_t *parent, lv_color_t color) {
  lv_obj_t *wrap = lv_obj_create(parent);
  ui_style_reset_box(wrap);
  lv_obj_set_size(wrap, 20, 22);
  lv_obj_align(wrap, LV_ALIGN_TOP_MID, 0, 9);
  lv_obj_clear_flag(wrap, LV_OBJ_FLAG_CLICKABLE);

  s_mic_cap = lv_obj_create(wrap);
  ui_style_reset_box(s_mic_cap);
  lv_obj_set_size(s_mic_cap, 9, 13);
  lv_obj_set_pos(s_mic_cap, 6, 0);
  lv_obj_set_style_bg_color(s_mic_cap, color, 0);
  lv_obj_set_style_bg_opa(s_mic_cap, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(s_mic_cap, LV_RADIUS_CIRCLE, 0);
  lv_obj_clear_flag(s_mic_cap, LV_OBJ_FLAG_CLICKABLE);

  s_mic_arc = lv_obj_create(wrap);
  ui_style_reset_box(s_mic_arc);
  lv_obj_set_size(s_mic_arc, 15, 10);
  lv_obj_set_pos(s_mic_arc, 3, 6);
  lv_obj_set_style_bg_opa(s_mic_arc, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_color(s_mic_arc, color, 0);
  lv_obj_set_style_border_width(s_mic_arc, 2, 0);
  lv_obj_set_style_border_side(s_mic_arc, LV_BORDER_SIDE_BOTTOM | LV_BORDER_SIDE_LEFT | LV_BORDER_SIDE_RIGHT, 0);
  lv_obj_set_style_radius(s_mic_arc, 6, 0);
  lv_obj_clear_flag(s_mic_arc, LV_OBJ_FLAG_CLICKABLE);

  s_mic_stem = lv_obj_create(wrap);
  ui_style_reset_box(s_mic_stem);
  lv_obj_set_size(s_mic_stem, 6, 3);
  lv_obj_set_pos(s_mic_stem, 7, 17);
  lv_obj_set_style_bg_color(s_mic_stem, color, 0);
  lv_obj_set_style_bg_opa(s_mic_stem, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(s_mic_stem, 1, 0);
  lv_obj_clear_flag(s_mic_stem, LV_OBJ_FLAG_CLICKABLE);
}

static lv_obj_t *make_bottom_btn(lv_obj_t *parent, lv_coord_t x, lv_event_cb_t cb) {
  lv_obj_t *b = lv_obj_create(parent);
  ui_style_reset_box(b);
  lv_obj_set_size(b, 120, 64);
  lv_obj_set_pos(b, x, 0);
  lv_obj_set_style_transform_pivot_x(b, 60, 0);
  lv_obj_set_style_transform_pivot_y(b, 32, 0);
  lv_obj_set_style_bg_opa(b, LV_OPA_20, LV_STATE_PRESSED);
  lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
  return b;
}

lv_obj_t *ui_home_create(void) {
  if (s_scr) return s_scr;
  const ui_theme_colors_t *th = ui_theme_get(false);

  s_scr = lv_obj_create(NULL);
  ui_style_screen(s_scr, th);

  // --- Top status bar (0,0) 480x32 ---
  s_top_bar = lv_obj_create(s_scr);
  ui_style_reset_box(s_top_bar);
  lv_obj_set_size(s_top_bar, 480, 32);
  lv_obj_set_pos(s_top_bar, 0, 0);
  lv_obj_set_style_bg_color(s_top_bar, th->bar_bg, 0);
  lv_obj_set_style_bg_opa(s_top_bar, LV_OPA_COVER, 0);
  lv_obj_add_flag(s_top_bar, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(s_top_bar, top_bar_click_cb, LV_EVENT_CLICKED, NULL);

  s_wifi_icon = ui_create_icon_label(s_top_bar, LV_SYMBOL_WIFI, th->ok, true);
  lv_obj_set_pos(s_wifi_icon, 12, 8);
  s_wifi_txt = ui_create_cn_label(s_top_bar, "离线", th->text_muted, false);
  lv_obj_set_pos(s_wifi_txt, 34, 5);

  s_mic_mute_pill = lv_obj_create(s_top_bar);
  ui_style_reset_box(s_mic_mute_pill);
  lv_obj_set_size(s_mic_mute_pill, 28, 20);
  lv_obj_set_pos(s_mic_mute_pill, 98, 6);
  lv_obj_set_style_bg_color(s_mic_mute_pill, th->accent_soft, 0);
  lv_obj_set_style_bg_opa(s_mic_mute_pill, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(s_mic_mute_pill, 10, 0);
  lv_obj_clear_flag(s_mic_mute_pill, LV_OBJ_FLAG_CLICKABLE);
  s_mic_mute_icon = ui_create_icon_label(s_mic_mute_pill, LV_SYMBOL_MUTE, th->danger, true);
  lv_obj_center(s_mic_mute_icon);
  lv_obj_add_flag(s_mic_mute_pill, LV_OBJ_FLAG_HIDDEN);

  s_music_pill = lv_obj_create(s_top_bar);
  ui_style_reset_box(s_music_pill);
  lv_obj_set_size(s_music_pill, 36, 22);
  lv_obj_align(s_music_pill, LV_ALIGN_RIGHT_MID, -12, 0);
  lv_obj_set_style_bg_color(s_music_pill, th->primary_soft, 0);
  lv_obj_set_style_bg_opa(s_music_pill, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(s_music_pill, 11, 0);
  lv_obj_add_flag(s_music_pill, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(s_music_pill, music_pill_click_cb, LV_EVENT_CLICKED, NULL);
  s_music_icon = ui_create_icon_label(s_music_pill, LV_SYMBOL_AUDIO, th->primary, true);
  lv_obj_center(s_music_icon);
  lv_obj_add_flag(s_music_pill, LV_OBJ_FLAG_HIDDEN);

  s_unread_pill = lv_obj_create(s_top_bar);
  ui_style_reset_box(s_unread_pill);
  lv_obj_set_size(s_unread_pill, 48, 22);
  lv_obj_align(s_unread_pill, LV_ALIGN_RIGHT_MID, -56, 0);
  lv_obj_set_style_bg_color(s_unread_pill, th->accent_soft, 0);
  lv_obj_set_style_bg_opa(s_unread_pill, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(s_unread_pill, 11, 0);
  lv_obj_clear_flag(s_unread_pill, LV_OBJ_FLAG_CLICKABLE);
  s_unread_icon = ui_create_icon_label(s_unread_pill, LV_SYMBOL_ENVELOPE, th->accent, true);
  lv_obj_align(s_unread_icon, LV_ALIGN_LEFT_MID, 7, 0);
  s_unread_lbl = ui_create_cn_label(s_unread_pill, "0", th->accent, false);
  lv_obj_align(s_unread_lbl, LV_ALIGN_RIGHT_MID, -7, 0);
  lv_obj_add_flag(s_unread_pill, LV_OBJ_FLAG_HIDDEN);

  // --- Left info panel (0,32) 120x224 ---
  s_left_card = lv_obj_create(s_scr);
  ui_style_card(s_left_card, th, 14);
  lv_obj_set_style_pad_all(s_left_card, 0, 0);
  lv_obj_set_size(s_left_card, 112, 212);
  lv_obj_set_pos(s_left_card, 6, 38);
  lv_obj_add_flag(s_left_card, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(s_left_card, left_card_click_cb, LV_EVENT_CLICKED, NULL);

  // Scaled font_clock_48 so "22:35" fits cleanly inside 112px card (~96px visual width).
  s_time_lbl = lv_label_create(s_left_card);
  lv_label_set_text(s_time_lbl, "--:--");
  lv_obj_set_style_text_font(s_time_lbl, &font_clock_48, 0);
  lv_obj_set_style_text_color(s_time_lbl, th->clock, 0);
  lv_obj_set_width(s_time_lbl, 130);
  lv_obj_set_style_text_align(s_time_lbl, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_style_transform_pivot_x(s_time_lbl, 65, 0);
  lv_obj_set_style_transform_pivot_y(s_time_lbl, 32, 0);
  lv_obj_set_style_transform_zoom(s_time_lbl, 195, 0);
  lv_obj_align(s_time_lbl, LV_ALIGN_TOP_MID, 0, -3);
  lv_obj_clear_flag(s_time_lbl, LV_OBJ_FLAG_CLICKABLE);

  s_range_lbl = ui_create_cn_label(s_left_card, "", th->text_muted, false);
  lv_obj_align(s_range_lbl, LV_ALIGN_TOP_MID, 0, 152);

  s_date_lbl = ui_create_cn_label(s_left_card, "--月--日", th->text, false);
  lv_obj_align(s_date_lbl, LV_ALIGN_TOP_MID, 0, 52);

  s_wday_lbl = ui_create_cn_label(s_left_card, "星期--", th->text_muted, false);
  lv_obj_align(s_wday_lbl, LV_ALIGN_TOP_MID, 0, 74);

  s_weather_lbl = ui_create_cn_label(s_left_card, "天气", th->primary, false);
  lv_obj_align(s_weather_lbl, LV_ALIGN_TOP_MID, 0, 101);

  s_temp_lbl = ui_create_cn_label(s_left_card, "--℃", th->text, true);
  lv_obj_align(s_temp_lbl, LV_ALIGN_TOP_MID, 0, 123);

  s_stale_lbl = ui_create_cn_label(s_left_card, "", th->warn, false);
  lv_obj_align(s_stale_lbl, LV_ALIGN_TOP_MID, 0, 176);

  // --- Center lulu panel (120,32) 240x224 ---
  s_center_panel = lv_obj_create(s_scr);
  ui_style_reset_box(s_center_panel);
  lv_obj_set_size(s_center_panel, 240, 224);
  lv_obj_set_pos(s_center_panel, 120, 32);
  s_lulu = ui_lulu_create(s_center_panel);
  if (s_lulu) {
    lv_obj_set_pos(ui_lulu_obj(s_lulu), 30, 22);
  }

  // --- Right interact panel (360,32) 120x224 ---
  s_right_card = lv_obj_create(s_scr);
  ui_style_card(s_right_card, th, 14);
  lv_obj_set_size(s_right_card, 112, 212);
  lv_obj_set_pos(s_right_card, 362, 38);
  lv_obj_add_flag(s_right_card, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(s_right_card, right_card_click_cb, LV_EVENT_CLICKED, NULL);

  s_tag_pill = lv_obj_create(s_right_card);
  ui_style_reset_box(s_tag_pill);
  lv_obj_set_size(s_tag_pill, 92, 22);
  lv_obj_align(s_tag_pill, LV_ALIGN_TOP_MID, 0, 8);
  lv_obj_set_style_bg_color(s_tag_pill, th->accent_soft, 0);
  lv_obj_set_style_bg_opa(s_tag_pill, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(s_tag_pill, 11, 0);
  lv_obj_clear_flag(s_tag_pill, LV_OBJ_FLAG_CLICKABLE);
  s_tag_lbl = ui_create_cn_label(s_tag_pill, "纪念日", th->accent, false);
  lv_obj_center(s_tag_lbl);
  lv_obj_add_flag(s_tag_pill, LV_OBJ_FLAG_HIDDEN);

  s_love_lbl = ui_create_cn_label(s_right_card, "", th->accent, false);
  lv_obj_set_width(s_love_lbl, 98);
  lv_obj_set_style_text_align(s_love_lbl, LV_TEXT_ALIGN_CENTER, 0);
  lv_label_set_long_mode(s_love_lbl, LV_LABEL_LONG_WRAP);
  lv_obj_align(s_love_lbl, LV_ALIGN_TOP_MID, 0, 36);

  s_quote_lbl = ui_create_cn_label(s_right_card, "今天也要\n开开心心～", th->text, false);
  lv_obj_set_width(s_quote_lbl, 96);
  lv_label_set_long_mode(s_quote_lbl, LV_LABEL_LONG_WRAP);
  lv_obj_set_style_text_align(s_quote_lbl, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_align(s_quote_lbl, LV_ALIGN_TOP_MID, 0, 86);

  // --- Bottom action bar (0,256) 480x64 ---
  s_bot_bar = lv_obj_create(s_scr);
  ui_style_reset_box(s_bot_bar);
  lv_obj_set_size(s_bot_bar, 480, 64);
  lv_obj_set_pos(s_bot_bar, 0, 256);
  lv_obj_set_style_bg_color(s_bot_bar, th->bar_bg, 0);
  lv_obj_set_style_bg_opa(s_bot_bar, LV_OPA_COVER, 0);
  lv_obj_set_style_border_color(s_bot_bar, th->border, 0);
  lv_obj_set_style_border_width(s_bot_bar, 1, 0);
  lv_obj_set_style_border_side(s_bot_bar, LV_BORDER_SIDE_TOP, 0);

  // 1. Envelope (Interact / Inbox)
  s_btn_msg = make_bottom_btn(s_bot_bar, 0, btn_msg_cb);
  s_btn_msg_icon = ui_create_icon_label(s_btn_msg, LV_SYMBOL_ENVELOPE, th->primary, false);
  lv_obj_align(s_btn_msg_icon, LV_ALIGN_TOP_MID, 0, 12);
  s_btn_msg_lbl = ui_create_cn_label(s_btn_msg, "信封", th->text, false);
  lv_obj_align(s_btn_msg_lbl, LV_ALIGN_BOTTOM_MID, 0, -8);

  s_btn_msg_badge = lv_obj_create(s_btn_msg);
  ui_style_reset_box(s_btn_msg_badge);
  lv_obj_set_size(s_btn_msg_badge, 20, 18);
  lv_obj_set_pos(s_btn_msg_badge, 70, 6);
  lv_obj_set_style_bg_color(s_btn_msg_badge, th->danger, 0);
  lv_obj_set_style_bg_opa(s_btn_msg_badge, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(s_btn_msg_badge, 9, 0);
  lv_obj_clear_flag(s_btn_msg_badge, LV_OBJ_FLAG_CLICKABLE);
  s_btn_msg_badge_lbl = lv_label_create(s_btn_msg_badge);
  lv_label_set_text(s_btn_msg_badge_lbl, "1");
  lv_obj_set_style_text_font(s_btn_msg_badge_lbl, &lv_font_montserrat_14, 0);
  lv_obj_set_style_text_color(s_btn_msg_badge_lbl, lv_color_white(), 0);
  lv_obj_center(s_btn_msg_badge_lbl);
  lv_obj_add_flag(s_btn_msg_badge, LV_OBJ_FLAG_HIDDEN);

  // 2. Heart (Miss you)
  s_btn_heart = make_bottom_btn(s_bot_bar, 120, btn_heart_cb);
  build_heart_icon(s_btn_heart, th->accent);
  s_btn_heart_lbl = ui_create_cn_label(s_btn_heart, "想你", th->text, false);
  lv_obj_align(s_btn_heart_lbl, LV_ALIGN_BOTTOM_MID, 0, -8);

  // 3. Mic (Voice)
  s_btn_mic = make_bottom_btn(s_bot_bar, 240, btn_mic_cb);
  build_mic_icon(s_btn_mic, th->primary);
  s_btn_mic_lbl = ui_create_cn_label(s_btn_mic, "语音", th->text, false);
  lv_obj_align(s_btn_mic_lbl, LV_ALIGN_BOTTOM_MID, 0, -8);

  // 4. Music
  s_btn_music = make_bottom_btn(s_bot_bar, 360, btn_music_cb);
  s_btn_music_icon = ui_create_icon_label(s_btn_music, LV_SYMBOL_AUDIO, th->primary, false);
  lv_obj_align(s_btn_music_icon, LV_ALIGN_TOP_MID, 0, 12);
  s_btn_music_lbl = ui_create_cn_label(s_btn_music, "音乐", th->text, false);
  lv_obj_align(s_btn_music_lbl, LV_ALIGN_BOTTOM_MID, 0, -8);

  return s_scr;
}

void ui_home_apply_theme(bool night) {
  if (!s_scr) return;
  s_night = night;
  const ui_theme_colors_t *th = ui_theme_get(night);

  ui_style_screen(s_scr, th);
  lv_obj_set_style_bg_color(s_top_bar, th->bar_bg, 0);
  lv_obj_set_style_bg_color(s_bot_bar, th->bar_bg, 0);
  lv_obj_set_style_border_color(s_bot_bar, th->border, 0);

  ui_style_card(s_left_card, th, 14);
  lv_obj_set_style_pad_all(s_left_card, 0, 0);
  ui_style_card(s_right_card, th, 14);

  lv_obj_set_style_text_color(s_time_lbl, th->clock, 0);
  lv_obj_set_style_text_color(s_range_lbl, th->text_muted, 0);
  lv_obj_set_style_text_color(s_date_lbl, th->text, 0);
  lv_obj_set_style_text_color(s_wday_lbl, th->text_muted, 0);
  lv_obj_set_style_text_color(s_weather_lbl, th->primary, 0);
  lv_obj_set_style_text_color(s_temp_lbl, th->text, 0);
  lv_obj_set_style_text_color(s_stale_lbl, th->warn, 0);

  lv_obj_set_style_bg_color(s_tag_pill, th->accent_soft, 0);
  lv_obj_set_style_text_color(s_tag_lbl, th->accent, 0);
  lv_obj_set_style_text_color(s_love_lbl, th->accent, 0);
  lv_obj_set_style_text_color(s_quote_lbl, th->text, 0);

  lv_obj_set_style_bg_color(s_mic_mute_pill, th->accent_soft, 0);
  lv_obj_set_style_text_color(s_mic_mute_icon, th->danger, 0);
  lv_obj_set_style_bg_color(s_unread_pill, th->accent_soft, 0);
  lv_obj_set_style_text_color(s_unread_icon, th->accent, 0);
  lv_obj_set_style_text_color(s_unread_lbl, th->accent, 0);
  lv_obj_set_style_bg_color(s_music_pill, th->primary_soft, 0);
  lv_obj_set_style_text_color(s_music_icon, th->primary, 0);

  lv_obj_set_style_text_color(s_btn_msg_icon, th->primary, 0);
  lv_obj_set_style_text_color(s_btn_msg_lbl, th->text, 0);
  lv_obj_set_style_bg_color(s_btn_msg_badge, th->danger, 0);

  for (int i = 0; i < 3; i++) {
    lv_obj_set_style_bg_color(s_heart_icon_parts[i], th->accent, 0);
  }
  lv_obj_set_style_text_color(s_btn_heart_lbl, th->text, 0);

  lv_obj_set_style_bg_color(s_mic_cap, th->primary, 0);
  lv_obj_set_style_border_color(s_mic_arc, th->primary, 0);
  lv_obj_set_style_bg_color(s_mic_stem, th->primary, 0);
  lv_obj_set_style_text_color(s_btn_mic_lbl, th->text, 0);

  lv_obj_set_style_text_color(s_btn_music_icon, th->primary, 0);
  lv_obj_set_style_text_color(s_btn_music_lbl, th->text, 0);

  if (s_lulu) {
    ui_lulu_set_night(s_lulu, night);
    ui_lulu_set_base_mood(s_lulu, night ? LULU_MOOD_SLEEP : LULU_MOOD_IDLE);
  }
}

void ui_home_refresh(void) {
  if (!s_scr) return;
  const ui_theme_colors_t *th = ui_theme_get(s_night);

  box_prefs_t prefs;
  box_prefs_get(&prefs);

  // Status bar
  bool wifi_ok = wifi_sta_up();
  lv_obj_set_style_text_color(s_wifi_icon, wifi_ok ? th->ok : th->text_muted, 0);
  lv_label_set_text(s_wifi_txt, wifi_ok ? "在线" : "离线");
  lv_obj_set_style_text_color(s_wifi_txt, wifi_ok ? th->text_muted : th->warn, 0);

  if (prefs.mic_muted) {
    lv_obj_clear_flag(s_mic_mute_pill, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_add_flag(s_mic_mute_pill, LV_OBJ_FLAG_HIDDEN);
  }

  size_t unread = box_inbox_unread_count();
  if (unread > 0) {
    char ub[16];
    snprintf(ub, sizeof(ub), "%u", (unsigned)unread);
    lv_label_set_text(s_unread_lbl, ub);
    lv_obj_clear_flag(s_unread_pill, LV_OBJ_FLAG_HIDDEN);

    lv_label_set_text(s_btn_msg_badge_lbl, unread > 9 ? "9+" : ub);
    lv_obj_clear_flag(s_btn_msg_badge, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_add_flag(s_unread_pill, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_btn_msg_badge, LV_OBJ_FLAG_HIDDEN);
  }

  if (music_is_playing() && !music_is_paused()) {
    lv_obj_clear_flag(s_music_pill, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_add_flag(s_music_pill, LV_OBJ_FLAG_HIDDEN);
  }

  // Time & Date
  time_t now_t = time(NULL);
  struct tm tm_now;
  localtime_r(&now_t, &tm_now);
  char tbuf[16];
  char dbuf[32];
  if (box_time_synced() || tm_now.tm_year >= 120) {
    int hh = tm_now.tm_hour;
    const char *ampm = prefs.use_24h ? "" : (hh >= 12 ? " PM" : " AM");
    if (!prefs.use_24h) {
      hh = hh % 12;
      if (hh == 0) hh = 12;
    }
    snprintf(tbuf, sizeof(tbuf), "%02d:%02d", hh, tm_now.tm_min);
    lv_label_set_text(s_time_lbl, tbuf);
    snprintf(dbuf, sizeof(dbuf), "%d月%d日", tm_now.tm_mon + 1, tm_now.tm_mday);
    lv_label_set_text(s_date_lbl, dbuf);
    snprintf(dbuf, sizeof(dbuf), "%s%s", weekday_cn(tm_now.tm_wday), ampm);
    lv_label_set_text(s_wday_lbl, dbuf);
    if (s_clock_modal_time) lv_label_set_text(s_clock_modal_time, tbuf);
    if (s_clock_modal_date) {
      snprintf(dbuf, sizeof(dbuf), "%d月%d日 %s%s", tm_now.tm_mon + 1, tm_now.tm_mday, weekday_cn(tm_now.tm_wday), ampm);
      lv_label_set_text(s_clock_modal_date, dbuf);
    }
  } else {
    lv_label_set_text(s_time_lbl, "--:--");
    if (s_clock_modal_time) lv_label_set_text(s_clock_modal_time, "--:--");
    if (s_clock_modal_date) lv_label_set_text(s_clock_modal_date, "对时中");
    lv_label_set_text(s_date_lbl, "对时中…");
    lv_label_set_text(s_wday_lbl, "");
  }

  // Only use observations for the selected city, including after a reboot.
  box_weather_t w;
  box_sync_get_weather(&w);
  const char *city = prefs.weather_city;
  bool matches = !w.city[0] || strcmp(w.city, city) == 0;
  bool stale = !wifi_ok || (matches && w.stale);
  char summary[96], details[256];
  lv_obj_set_style_text_color(s_stale_lbl, stale ? th->warn : th->text_muted, 0);
  if (matches && w.valid) {
    const char *desc = w.desc[0] ? w.desc : weather_icon_cn(w.icon);
    snprintf(summary, sizeof(summary), "%s %s", city, desc);
    lv_label_set_text(s_weather_lbl, summary);
    snprintf(summary, sizeof(summary), "%d℃", w.temp_c);
    lv_label_set_text(s_temp_lbl, summary);
    summary[0] = '\0';
    if (w.details) snprintf(summary, sizeof(summary), "%d～%d℃", w.low_c, w.high_c);
    lv_label_set_text(s_range_lbl, summary);
    if (stale) {
      lv_label_set_text(s_stale_lbl, "缓存天气");
    } else {
      summary[0] = '\0';
      if (w.details) snprintf(summary, sizeof(summary), "湿度 %d%%", w.humidity);
      lv_label_set_text(s_stale_lbl, summary);
    }
    if (s_forecast) {
      char stamp[40] = "";
      if (w.updated_epoch > 0) {
        time_t t = (time_t)w.updated_epoch;
        struct tm tm;
        localtime_r(&t, &tm);
        strftime(stamp, sizeof(stamp), "%m/%d %H:%M", &tm);
      }
      char extra[128] = "";
      if (w.details)
        snprintf(extra, sizeof(extra), "体感 %d℃   湿度 %d%%   风速 %d km/h\n"
                 "当日 %d～%d℃   最高降水概率 %d%%",
                 w.feels_c, w.humidity, w.wind_kmh, w.low_c, w.high_c, w.rain_pct);
      snprintf(details, sizeof(details), "%s%s   %s %d℃\n%s\n%s %s",
               city, box_weather_district(city), desc, w.temp_c, extra,
               stale ? "缓存" : "更新", stamp);
      lv_label_set_text(s_forecast, details);
    }
  } else {
    const char *state = !wifi_ok ? "等待联网" : stale ? "稍后重试" : "更新中";
    lv_label_set_text(s_weather_lbl, city);
    lv_label_set_text(s_temp_lbl, "--℃");
    lv_label_set_text(s_range_lbl, "");
    lv_label_set_text(s_stale_lbl, state);
    if (s_forecast) {
      snprintf(details, sizeof(details), "%s%s\n天气%s", city, box_weather_district(city), state);
      lv_label_set_text(s_forecast, details);
    }
  }

  // Right interact panel: love days & daily quote
  int love_days = box_love_days(&tm_now);
  if (love_days >= 0) {
    char lb[48];
    snprintf(lb, sizeof(lb), "恋爱第\n%d 天", love_days);
    lv_label_set_text(s_love_lbl, lb);
    lv_obj_clear_flag(s_love_lbl, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_add_flag(s_love_lbl, LV_OBJ_FLAG_HIDDEN);
  }

  box_daily_t d;
  box_sync_get_daily(&d);
  if (d.special_tag[0]) {
    const char *sym = "★";
    if (strcmp(d.special_tag, "anniversary") == 0 || strcmp(d.special_tag, "valentine") == 0) {
      sym = "♥";
    }
    char tag_buf[64];
    snprintf(tag_buf, sizeof(tag_buf), "%s %s", sym,
             d.special_title[0] ? d.special_title : "纪念日");
    lv_label_set_text(s_tag_lbl, tag_buf);
    lv_obj_clear_flag(s_tag_pill, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_add_flag(s_tag_pill, LV_OBJ_FLAG_HIDDEN);
  }

  if (d.short_text[0]) {
    lv_label_set_text(s_quote_lbl, d.short_text);
  } else {
    lv_label_set_text(s_quote_lbl, "今天也要\n开开心心～");
  }
  lv_obj_align(s_quote_lbl, LV_ALIGN_TOP_MID, 0, love_days >= 0 ? 86 : 48);

  // Lulu music vs sleep vs idle priority when on home screen
  if (s_lulu && !ui_manager_voice_active()) {
    if (music_is_playing() && !music_is_paused()) {
      ui_lulu_set_base_mood(s_lulu, LULU_MOOD_MUSIC);
    } else if (s_night) {
      ui_lulu_set_base_mood(s_lulu, LULU_MOOD_SLEEP);
    } else {
      ui_lulu_set_base_mood(s_lulu, LULU_MOOD_IDLE);
    }
  }
}

void ui_home_on_new_msg(const box_message_t *msg) {
  (void)msg;
  ui_home_refresh();
  if (s_lulu && !ui_manager_voice_active() && !(music_is_playing() && !music_is_paused())) {
    ui_lulu_set_mood(s_lulu, LULU_MOOD_SURPRISE, 3000);
  }
}

void ui_home_set_lulu_mood(ui_lulu_mood_t mood, uint32_t revert_ms) {
  if (s_lulu) ui_lulu_set_mood(s_lulu, mood, revert_ms);
}
