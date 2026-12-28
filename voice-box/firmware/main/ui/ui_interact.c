#include "ui_interact.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "box_sync.h"
#include "cloud_client.h"
#include "music_player.h"
#include "ui_fonts.h"
#include "ui_manager.h"
#include "ui_theme.h"

static lv_obj_t *s_scr = NULL;
static lv_obj_t *s_top_bar = NULL;
static lv_obj_t *s_btn_back = NULL;
static lv_obj_t *s_btn_back_icon = NULL;
static lv_obj_t *s_title_lbl = NULL;
static lv_obj_t *s_pending_pill = NULL;
static lv_obj_t *s_pending_lbl = NULL;

static lv_obj_t *s_list = NULL;
static lv_obj_t *s_bot_bar = NULL;
static lv_obj_t *s_btn_miss = NULL;
static lv_obj_t *s_btn_miss_lbl = NULL;
static lv_obj_t *s_miss_status = NULL;
static lv_obj_t *s_list_prev = NULL;
static lv_obj_t *s_list_prev_ico = NULL;
static lv_obj_t *s_list_next = NULL;
static lv_obj_t *s_list_next_ico = NULL;
static lv_obj_t *s_list_pg_lbl = NULL;
static size_t s_list_page = 0;

static lv_obj_t *s_detail_modal = NULL;
static lv_obj_t *s_detail_play_lbl = NULL;
static lv_obj_t *s_detail_body_lbl = NULL;
static lv_obj_t *s_detail_prev = NULL;
static lv_obj_t *s_detail_next = NULL;
static lv_obj_t *s_detail_pg_lbl = NULL;
static size_t s_detail_offsets[16];
static size_t s_detail_pages = 1;
static size_t s_detail_page = 0;
static box_message_t s_cur_msg;
static bool s_night = false;

#define INTERACT_PER_PAGE 3

static size_t utf8_char_len(unsigned char c) {
  if ((c & 0x80) == 0) return 1;
  if ((c & 0xE0) == 0xC0) return 2;
  if ((c & 0xF0) == 0xE0) return 3;
  if ((c & 0xF8) == 0xF0) return 4;
  return 1;
}

static size_t paginate_utf8_text(const char *s, size_t max_units, size_t line_units,
                                 size_t *offsets, size_t max_pages) {
  if (!s || !s[0] || max_pages == 0) return 0;
  size_t len = strlen(s);
  size_t pages = 0;
  size_t pos = 0;
  while (pos < len && pages < max_pages) {
    offsets[pages++] = pos;
    size_t units = 0;
    while (pos < len) {
      unsigned char c = (unsigned char)s[pos];
      size_t clen = utf8_char_len(c);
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

static void render_detail_text_page(void) {
  if (!s_detail_body_lbl) return;
  const char *src = s_cur_msg.text[0] ? s_cur_msg.text : "（空消息）";
  if (s_detail_page >= s_detail_pages) s_detail_page = s_detail_pages - 1;
  size_t start = s_detail_offsets[s_detail_page];
  size_t end = s_detail_offsets[s_detail_page + 1];
  size_t n = (end > start) ? (end - start) : 0;
  char buf[BOX_MSG_TEXT_LEN + 4];
  if (n >= sizeof(buf)) n = sizeof(buf) - 1;
  memcpy(buf, src + start, n);
  buf[n] = '\0';
  lv_label_set_text(s_detail_body_lbl, buf);
  if (s_detail_pg_lbl) {
    char pb[16];
    snprintf(pb, sizeof(pb), "%u/%u", (unsigned)(s_detail_page + 1), (unsigned)s_detail_pages);
    lv_label_set_text(s_detail_pg_lbl, pb);
  }
  if (s_detail_prev) {
    bool ok = s_detail_page > 0;
    if (ok) lv_obj_clear_state(s_detail_prev, LV_STATE_DISABLED);
    else lv_obj_add_state(s_detail_prev, LV_STATE_DISABLED);
    lv_obj_set_style_opa(s_detail_prev, ok ? LV_OPA_COVER : LV_OPA_40, 0);
  }
  if (s_detail_next) {
    bool ok = s_detail_page + 1 < s_detail_pages;
    if (ok) lv_obj_clear_state(s_detail_next, LV_STATE_DISABLED);
    else lv_obj_add_state(s_detail_next, LV_STATE_DISABLED);
    lv_obj_set_style_opa(s_detail_next, ok ? LV_OPA_COVER : LV_OPA_40, 0);
  }
}

static void detail_prev_cb(lv_event_t *e) {
  (void)e;
  if (s_detail_page > 0) {
    s_detail_page--;
    render_detail_text_page();
  }
}

static void detail_next_cb(lv_event_t *e) {
  (void)e;
  if (s_detail_page + 1 < s_detail_pages) {
    s_detail_page++;
    render_detail_text_page();
  }
}

static void list_prev_cb(lv_event_t *e) {
  (void)e;
  ui_manager_note_touch();
  if (s_list_page > 0) {
    s_list_page--;
    ui_interact_refresh();
  }
}

static void list_next_cb(lv_event_t *e) {
  (void)e;
  ui_manager_note_touch();
  size_t n = box_inbox_count();
  if (n > BOX_INBOX_MAX) n = BOX_INBOX_MAX;
  size_t pages = (n + INTERACT_PER_PAGE - 1) / INTERACT_PER_PAGE;
  if (s_list_page + 1 < pages) {
    s_list_page++;
    ui_interact_refresh();
  }
}

static void back_cb(lv_event_t *e) {
  (void)e;
  ui_manager_note_touch();
  ui_manager_goto(UI_PAGE_HOME);
}

static void miss_action(void *ud);

static void interact_miss_done_cb(miss_you_result_t r, void *ud) {
  (void)ud;
  if (r == MISS_YOU_OK) {
    ui_manager_show_toast("已经告诉噜噜小兵啦～", 2400);
  } else {
    ui_manager_show_toast_cb("未发出，点此重试", 4500, miss_action, NULL);
  }
}

static void miss_action(void *ud) {
  (void)ud;
  miss_you_result_t r = box_send_miss_you_async(interact_miss_done_cb, NULL);
  switch (r) {
    case MISS_YOU_SENDING:
      ui_manager_show_toast("正在告诉噜噜小兵…", 3500);
      break;
    case MISS_YOU_OK:
      ui_manager_show_toast("已经告诉噜噜小兵啦～", 2400);
      break;
    case MISS_YOU_THROTTLED: {
      char buf[48];
      snprintf(buf, sizeof(buf), "请 %d 秒后再试", box_miss_you_cooldown_sec());
      ui_manager_show_toast(buf, 1800);
      break;
    }
    case MISS_YOU_NOT_CONNECTED:
      ui_manager_show_toast("远程通道暂未开通", 2200);
      break;
    case MISS_YOU_OFFLINE:
    case MISS_YOU_FAILED:
      ui_manager_show_toast_cb("未发出，点此重试", 4500, miss_action, NULL);
      break;
  }
  ui_interact_refresh();
}

static void miss_btn_cb(lv_event_t *e) {
  (void)e;
  ui_manager_note_touch();
  miss_action(NULL);
}

static void detail_close_cb(lv_event_t *e) {
  (void)e;
  if (s_detail_modal) {
    lv_obj_t *old = s_detail_modal;
    s_detail_modal = NULL;
    s_detail_play_lbl = NULL;
    s_detail_body_lbl = NULL;
    s_detail_prev = NULL;
    s_detail_next = NULL;
    s_detail_pg_lbl = NULL;
    lv_obj_del_async(old);
  }
}

static void detail_play_cb(lv_event_t *e) {
  (void)e;
  if (!s_cur_msg.voice_url[0]) return;
  music_info_t info;
  music_get_info(&info);
  const char *cur = music_current_url();
  bool same = cur && strcmp(cur, s_cur_msg.voice_url) == 0;
  if (same && info.playing && !info.paused) {
    music_pause();
    if (s_detail_play_lbl) lv_label_set_text(s_detail_play_lbl, "播放");
  } else if (same && info.paused) {
    music_resume();
    if (s_detail_play_lbl) lv_label_set_text(s_detail_play_lbl, "暂停");
  } else {
    music_play_track(s_cur_msg.voice_url, "语音留言",
                     s_cur_msg.sender[0] ? s_cur_msg.sender : "对方",
                     s_cur_msg.voice_dur_sec);
    if (s_detail_play_lbl) lv_label_set_text(s_detail_play_lbl, "暂停");
  }
}

static void detail_replay_cb(lv_event_t *e) {
  (void)e;
  if (!s_cur_msg.voice_url[0]) return;
  music_play_track(s_cur_msg.voice_url, "语音留言",
                   s_cur_msg.sender[0] ? s_cur_msg.sender : "对方",
                   s_cur_msg.voice_dur_sec);
  if (s_detail_play_lbl) lv_label_set_text(s_detail_play_lbl, "暂停");
}

static void fmt_msg_time(int64_t epoch, char *buf, size_t len) {
  if (epoch <= 0) {
    snprintf(buf, len, "--:--");
    return;
  }
  time_t t = (time_t)epoch;
  struct tm tm_v;
  localtime_r(&t, &tm_v);
  snprintf(buf, len, "%02d-%02d %02d:%02d",
           tm_v.tm_mon + 1, tm_v.tm_mday, tm_v.tm_hour, tm_v.tm_min);
}

static void async_refresh_cb(void *ud) {
  (void)ud;
  ui_interact_refresh();
}

static void open_msg_detail(size_t idx) {
  if (!box_inbox_get(idx, &s_cur_msg)) return;
  if (!s_cur_msg.read && s_cur_msg.id[0]) {
    box_inbox_mark_read(s_cur_msg.id);
    lv_async_call(async_refresh_cb, NULL);
  }
  if (s_detail_modal) {
    lv_obj_del(s_detail_modal);
    s_detail_modal = NULL;
    s_detail_play_lbl = NULL;
  }

  const ui_theme_colors_t *th = ui_theme_get(s_night);
  s_detail_modal = lv_obj_create(lv_layer_top());
  ui_style_reset_box(s_detail_modal);
  lv_obj_set_size(s_detail_modal, 480, 320);
  lv_obj_set_style_bg_color(s_detail_modal, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(s_detail_modal, LV_OPA_60, 0);
  lv_obj_add_flag(s_detail_modal, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(s_detail_modal, detail_close_cb, LV_EVENT_CLICKED, NULL);

  lv_obj_t *card = lv_obj_create(s_detail_modal);
  ui_style_card(card, th, 16);
  lv_obj_set_size(card, 400, 236);
  lv_obj_center(card);
  lv_obj_set_style_pad_all(card, 14, 0);
  lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);

  char hdr[96], tbuf[24];
  fmt_msg_time(s_cur_msg.ts_epoch, tbuf, sizeof(tbuf));
  snprintf(hdr, sizeof(hdr), "%s · %s",
           s_cur_msg.sender[0] ? s_cur_msg.sender : "对方", tbuf);
  lv_obj_t *hl = ui_create_cn_label(card, hdr, th->primary, false);
  lv_obj_align(hl, LV_ALIGN_TOP_LEFT, 0, 0);

  if (s_cur_msg.type == BOX_MSG_VOICE) {
    char info_buf[64];
    snprintf(info_buf, sizeof(info_buf), "语音留言（%u 秒）", (unsigned)s_cur_msg.voice_dur_sec);
    lv_obj_t *il = ui_create_cn_label(card, info_buf, th->text, true);
    lv_obj_align(il, LV_ALIGN_TOP_LEFT, 0, 38);

    if (s_cur_msg.text[0]) {
      lv_obj_t *tl = ui_create_cn_label(card, s_cur_msg.text, th->text_muted, false);
      lv_obj_set_width(tl, 370);
      lv_label_set_long_mode(tl, LV_LABEL_LONG_WRAP);
      lv_obj_align(tl, LV_ALIGN_TOP_LEFT, 0, 74);
    }

    lv_obj_t *pbtn = lv_btn_create(card);
    ui_style_pill_btn(pbtn, th->primary, lv_color_white(), 12);
    lv_obj_set_size(pbtn, 108, 38);
    lv_obj_align(pbtn, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_add_event_cb(pbtn, detail_play_cb, LV_EVENT_CLICKED, NULL);
    s_detail_play_lbl = ui_create_cn_label(pbtn, "播放", lv_color_white(), false);
    lv_obj_center(s_detail_play_lbl);

    lv_obj_t *rbtn = lv_btn_create(card);
    ui_style_pill_btn(rbtn, th->card_alt, th->text, 12);
    lv_obj_set_size(rbtn, 108, 38);
    lv_obj_align(rbtn, LV_ALIGN_BOTTOM_LEFT, 120, 0);
    lv_obj_add_event_cb(rbtn, detail_replay_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *rl = ui_create_cn_label(rbtn, "重播", th->text, false);
    lv_obj_center(rl);
  } else {
    const char *src = s_cur_msg.text[0] ? s_cur_msg.text : "（空消息）";
    s_detail_pages = paginate_utf8_text(src, 210, 42, s_detail_offsets, 15);
    s_detail_page = 0;

    lv_obj_t *box = lv_obj_create(card);
    ui_style_reset_box(box);
    lv_obj_set_size(box, 370, 134);
    lv_obj_align(box, LV_ALIGN_TOP_LEFT, 0, 28);

    s_detail_body_lbl = ui_create_cn_label(box, "", th->text, false);
    lv_obj_set_width(s_detail_body_lbl, 366);
    lv_label_set_long_mode(s_detail_body_lbl, LV_LABEL_LONG_WRAP);

    if (s_detail_pages > 1) {
      s_detail_prev = lv_btn_create(card);
      ui_style_pill_btn(s_detail_prev, th->card_alt, th->text, 10);
      lv_obj_set_size(s_detail_prev, 56, 36);
      lv_obj_align(s_detail_prev, LV_ALIGN_BOTTOM_LEFT, 0, 0);
      lv_obj_add_event_cb(s_detail_prev, detail_prev_cb, LV_EVENT_CLICKED, NULL);
      lv_obj_center(ui_create_icon_label(s_detail_prev, LV_SYMBOL_LEFT, th->text, true));

      s_detail_pg_lbl = ui_create_cn_label(card, "1/1", th->text_muted, false);
      lv_obj_set_width(s_detail_pg_lbl, 60);
      lv_obj_set_style_text_align(s_detail_pg_lbl, LV_TEXT_ALIGN_CENTER, 0);
      lv_obj_align(s_detail_pg_lbl, LV_ALIGN_BOTTOM_LEFT, 60, -8);

      s_detail_next = lv_btn_create(card);
      ui_style_pill_btn(s_detail_next, th->card_alt, th->text, 10);
      lv_obj_set_size(s_detail_next, 56, 36);
      lv_obj_align(s_detail_next, LV_ALIGN_BOTTOM_LEFT, 124, 0);
      lv_obj_add_event_cb(s_detail_next, detail_next_cb, LV_EVENT_CLICKED, NULL);
      lv_obj_center(ui_create_icon_label(s_detail_next, LV_SYMBOL_RIGHT, th->text, true));
    }
    render_detail_text_page();
  }

  lv_obj_t *cbtn = lv_btn_create(card);
  ui_style_pill_btn(cbtn, th->card_alt, th->text, 12);
  lv_obj_set_size(cbtn, 92, 38);
  lv_obj_align(cbtn, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
  lv_obj_add_event_cb(cbtn, detail_close_cb, LV_EVENT_CLICKED, NULL);
  lv_obj_t *cl = ui_create_cn_label(cbtn, "关闭", th->text, false);
  lv_obj_center(cl);
}

static void msg_row_click_cb(lv_event_t *e) {
  size_t idx = (size_t)(uintptr_t)lv_event_get_user_data(e);
  ui_manager_note_touch();
  open_msg_detail(idx);
}

lv_obj_t *ui_interact_create(void) {
  if (s_scr) return s_scr;
  const ui_theme_colors_t *th = ui_theme_get(false);

  s_scr = lv_obj_create(NULL);
  ui_style_screen(s_scr, th);

  // Top bar
  s_top_bar = lv_obj_create(s_scr);
  ui_style_reset_box(s_top_bar);
  lv_obj_set_size(s_top_bar, 480, 44);
  lv_obj_set_pos(s_top_bar, 0, 0);
  lv_obj_set_style_bg_color(s_top_bar, th->bar_bg, 0);
  lv_obj_set_style_bg_opa(s_top_bar, LV_OPA_COVER, 0);

  s_btn_back = lv_btn_create(s_top_bar);
  ui_style_pill_btn(s_btn_back, th->card_alt, th->text, 12);
  lv_obj_set_size(s_btn_back, 76, 30);
  lv_obj_align(s_btn_back, LV_ALIGN_LEFT_MID, 10, 0);
  lv_obj_add_event_cb(s_btn_back, back_cb, LV_EVENT_CLICKED, NULL);
  s_btn_back_icon = ui_create_icon_label(s_btn_back, LV_SYMBOL_LEFT, th->text, true);
  lv_obj_center(s_btn_back_icon);

  s_title_lbl = ui_create_cn_label(s_top_bar, "留言与互动", th->text, true);
  lv_obj_align(s_title_lbl, LV_ALIGN_CENTER, 0, 0);

  s_pending_pill = lv_obj_create(s_top_bar);
  ui_style_reset_box(s_pending_pill);
  lv_obj_set_size(s_pending_pill, 66, 24);
  lv_obj_align(s_pending_pill, LV_ALIGN_RIGHT_MID, -10, 0);
  lv_obj_set_style_bg_color(s_pending_pill, th->accent_soft, 0);
  lv_obj_set_style_bg_opa(s_pending_pill, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(s_pending_pill, 12, 0);
  s_pending_lbl = ui_create_cn_label(s_pending_pill, "待对接", th->accent, false);
  lv_obj_center(s_pending_lbl);

  // Paginated list area (non-scrollable, 3 rows per page)
  s_list = lv_obj_create(s_scr);
  ui_style_reset_box(s_list);
  lv_obj_set_size(s_list, 464, 214);
  lv_obj_set_pos(s_list, 8, 50);
  lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(s_list, 8, 0);

  // Bottom quick action + pagination bar
  s_bot_bar = lv_obj_create(s_scr);
  ui_style_reset_box(s_bot_bar);
  lv_obj_set_size(s_bot_bar, 480, 50);
  lv_obj_set_pos(s_bot_bar, 0, 270);
  lv_obj_set_style_bg_color(s_bot_bar, th->bar_bg, 0);
  lv_obj_set_style_bg_opa(s_bot_bar, LV_OPA_COVER, 0);

  s_btn_miss = lv_btn_create(s_bot_bar);
  ui_style_pill_btn(s_btn_miss, th->accent, lv_color_white(), 16);
  lv_obj_set_size(s_btn_miss, 118, 36);
  lv_obj_align(s_btn_miss, LV_ALIGN_LEFT_MID, 12, 0);
  lv_obj_add_event_cb(s_btn_miss, miss_btn_cb, LV_EVENT_CLICKED, NULL);
  s_btn_miss_lbl = ui_create_cn_label(s_btn_miss, "想你了", lv_color_white(), false);
  lv_obj_center(s_btn_miss_lbl);

  s_miss_status = ui_create_cn_label(s_bot_bar, "", th->text_muted, false);
  lv_obj_align(s_miss_status, LV_ALIGN_LEFT_MID, 140, 0);

  s_list_prev = lv_btn_create(s_bot_bar);
  ui_style_pill_btn(s_list_prev, th->card_alt, th->text, 10);
  lv_obj_set_size(s_list_prev, 52, 34);
  lv_obj_align(s_list_prev, LV_ALIGN_RIGHT_MID, -126, 0);
  lv_obj_add_event_cb(s_list_prev, list_prev_cb, LV_EVENT_CLICKED, NULL);
  s_list_prev_ico = ui_create_icon_label(s_list_prev, LV_SYMBOL_LEFT, th->text, true);
  lv_obj_center(s_list_prev_ico);

  s_list_pg_lbl = ui_create_cn_label(s_bot_bar, "1/1", th->text_muted, false);
  lv_obj_set_width(s_list_pg_lbl, 56);
  lv_obj_set_style_text_align(s_list_pg_lbl, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_align(s_list_pg_lbl, LV_ALIGN_RIGHT_MID, -68, 0);

  s_list_next = lv_btn_create(s_bot_bar);
  ui_style_pill_btn(s_list_next, th->card_alt, th->text, 10);
  lv_obj_set_size(s_list_next, 52, 34);
  lv_obj_align(s_list_next, LV_ALIGN_RIGHT_MID, -12, 0);
  lv_obj_add_event_cb(s_list_next, list_next_cb, LV_EVENT_CLICKED, NULL);
  s_list_next_ico = ui_create_icon_label(s_list_next, LV_SYMBOL_RIGHT, th->text, true);
  lv_obj_center(s_list_next_ico);

  return s_scr;
}

void ui_interact_apply_theme(bool night) {
  if (!s_scr) return;
  s_night = night;
  const ui_theme_colors_t *th = ui_theme_get(night);

  ui_style_screen(s_scr, th);
  lv_obj_set_style_bg_color(s_top_bar, th->bar_bg, 0);
  ui_style_pill_btn(s_btn_back, th->card_alt, th->text, 12);
  lv_obj_set_style_text_color(s_btn_back_icon, th->text, 0);
  lv_obj_set_style_text_color(s_title_lbl, th->text, 0);
  lv_obj_set_style_bg_color(s_pending_pill, th->accent_soft, 0);
  lv_obj_set_style_text_color(s_pending_lbl, th->accent, 0);
  lv_obj_set_style_bg_color(s_bot_bar, th->bar_bg, 0);
  ui_style_pill_btn(s_btn_miss, th->accent, lv_color_white(), 16);
  lv_obj_set_style_text_color(s_btn_miss_lbl, lv_color_white(), 0);
  lv_obj_set_style_text_color(s_miss_status, th->text_muted, 0);
  ui_style_pill_btn(s_list_prev, th->card_alt, th->text, 10);
  lv_obj_set_style_text_color(s_list_prev_ico, th->text, 0);
  lv_obj_set_style_text_color(s_list_pg_lbl, th->text_muted, 0);
  ui_style_pill_btn(s_list_next, th->card_alt, th->text, 10);
  lv_obj_set_style_text_color(s_list_next_ico, th->text, 0);
}

void ui_interact_refresh(void) {
  if (!s_scr) return;
  const ui_theme_colors_t *th = ui_theme_get(s_night);

  bool remote_ok = cloud_connected() || box_get_miss_you_mode() == MISS_YOU_MODE_MOCK_OK;
  if (remote_ok) {
    lv_obj_add_flag(s_pending_pill, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_clear_flag(s_pending_pill, LV_OBJ_FLAG_HIDDEN);
  }

  int cd = box_miss_you_cooldown_sec();
  if (cd > 0) {
    char cb[40];
    snprintf(cb, sizeof(cb), "冷却中 %d 秒", cd);
    lv_label_set_text(s_miss_status, cb);
  } else if (!remote_ok) {
    lv_label_set_text(s_miss_status, "远程通道待对接");
  } else {
    lv_label_set_text(s_miss_status, "点击发送提醒");
  }

  lv_obj_clean(s_list);
  size_t n = box_inbox_count();
  if (n > BOX_INBOX_MAX) n = BOX_INBOX_MAX;
  size_t total_pages = (n == 0) ? 1 : ((n + INTERACT_PER_PAGE - 1) / INTERACT_PER_PAGE);
  if (s_list_page >= total_pages) s_list_page = total_pages - 1;

  if (total_pages > 1) {
    lv_obj_clear_flag(s_list_prev, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_list_pg_lbl, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_list_next, LV_OBJ_FLAG_HIDDEN);
    char pb[16];
    snprintf(pb, sizeof(pb), "%u/%u", (unsigned)(s_list_page + 1), (unsigned)total_pages);
    lv_label_set_text(s_list_pg_lbl, pb);
    bool can_prev = s_list_page > 0;
    bool can_next = s_list_page + 1 < total_pages;
    if (can_prev) lv_obj_clear_state(s_list_prev, LV_STATE_DISABLED);
    else lv_obj_add_state(s_list_prev, LV_STATE_DISABLED);
    lv_obj_set_style_opa(s_list_prev, can_prev ? LV_OPA_COVER : LV_OPA_40, 0);
    if (can_next) lv_obj_clear_state(s_list_next, LV_STATE_DISABLED);
    else lv_obj_add_state(s_list_next, LV_STATE_DISABLED);
    lv_obj_set_style_opa(s_list_next, can_next ? LV_OPA_COVER : LV_OPA_40, 0);
  } else {
    lv_obj_add_flag(s_list_prev, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_list_pg_lbl, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_list_next, LV_OBJ_FLAG_HIDDEN);
  }

  if (n == 0) {
    lv_obj_t *empty = ui_create_cn_label(s_list, "暂时还没有收到留言～", th->text_muted, false);
    lv_obj_set_style_pad_top(empty, 72, 0);
    lv_obj_set_width(empty, 456);
    lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
    return;
  }

  size_t start_i = s_list_page * INTERACT_PER_PAGE;
  size_t end_i = start_i + INTERACT_PER_PAGE;
  if (end_i > n) end_i = n;
  for (size_t i = start_i; i < end_i; i++) {
    box_message_t m;
    if (!box_inbox_get(i, &m)) continue;

    lv_obj_t *row = lv_obj_create(s_list);
    ui_style_card(row, th, 12);
    lv_obj_set_size(row, 456, 62);
    lv_obj_set_style_pad_hor(row, 12, 0);
    lv_obj_set_style_pad_ver(row, 6, 0);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(row, msg_row_click_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)i);

    if (!m.read) {
      lv_obj_t *dot = lv_obj_create(row);
      ui_style_reset_box(dot);
      lv_obj_set_size(dot, 8, 8);
      lv_obj_set_pos(dot, 0, 8);
      lv_obj_set_style_bg_color(dot, th->danger, 0);
      lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
      lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
      lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE);
    }

    char head[64];
    snprintf(head, sizeof(head), "%s · %s",
             m.sender[0] ? m.sender : "对方",
             m.type == BOX_MSG_VOICE ? "语音" : "文字");
    lv_obj_t *hl = ui_create_cn_label(row, head, m.read ? th->text_muted : th->primary, false);
    lv_obj_set_pos(hl, m.read ? 0 : 14, 0);

    char tbuf[24];
    fmt_msg_time(m.ts_epoch, tbuf, sizeof(tbuf));
    lv_obj_t *tl = ui_create_cn_label(row, tbuf, th->text_muted, false);
    lv_obj_align(tl, LV_ALIGN_TOP_RIGHT, 0, 0);

    const char *preview = m.type == BOX_MSG_VOICE
                              ? (m.text[0] ? m.text : "点击收听语音留言")
                              : (m.text[0] ? m.text : "（空消息）");
    lv_obj_t *pl = ui_create_cn_label(row, preview, th->text, false);
    lv_obj_set_width(pl, 420);
    lv_label_set_long_mode(pl, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(pl, 0, 22);
  }
}
