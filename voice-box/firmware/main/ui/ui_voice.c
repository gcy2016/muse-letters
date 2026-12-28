#include "ui_voice.h"

#include <stdio.h>
#include <string.h>

#include "ui_fonts.h"
#include "ui_lulu.h"
#include "ui_manager.h"
#include "ui_theme.h"

static lv_obj_t *s_scr = NULL;
static lv_obj_t *s_status_pill = NULL;
static lv_obj_t *s_status_lbl = NULL;
static ui_lulu_t *s_lulu = NULL;

static lv_obj_t *s_card = NULL;
static lv_obj_t *s_stt_lbl = NULL;
static lv_obj_t *s_sub_lbl = NULL;
static lv_obj_t *s_countdown_bar = NULL;
static lv_obj_t *s_btn_action = NULL;
static lv_obj_t *s_btn_action_lbl = NULL;
static lv_obj_t *s_btn_retry = NULL;
static lv_obj_t *s_btn_retry_lbl = NULL;

static bool s_night = false;
static bool s_in_error = false;

static const char *voice_err_cn(voice_err_t err) {
  switch (err) {
    case VOICE_ERR_WIFI_OFF: return "Wi-Fi已断开，请检查网络";
    case VOICE_ERR_GW_OFFLINE: return "网关离线，请稍后重试";
    case VOICE_ERR_MIC_FAIL: return "麦克风异常，请检查硬件连接";
    case VOICE_ERR_NO_MEM: return "内存不足，语音启动失败";
    case VOICE_ERR_NOT_READY: return "语音服务尚未就绪";
    case VOICE_ERR_NO_HEAR: return "没听清，再说一遍吧";
    case VOICE_ERR_TIMEOUT: return "请求超时，请重试";
    case VOICE_ERR_TTS_FAIL: return "语音合成失败，请重试";
    default: return "发生未知错误，请重试";
  }
}

static void set_sub_text(const char *txt) {
  const char *s = (txt && txt[0]) ? txt : "";
  // Auto-switch to 16px when a sentence exceeds ~26 Chinese chars so 3 lines fit without clipping.
  lv_obj_set_style_text_font(s_sub_lbl, (strlen(s) > 78) ? &font_cn_16 : &font_cn_20, 0);
  lv_label_set_text(s_sub_lbl, s);
}

static void action_btn_cb(lv_event_t *e) {
  (void)e;
  ui_manager_note_touch();
  voice_app_stop_turn();
  ui_voice_on_leave();
  ui_manager_goto(UI_PAGE_HOME);
}

static void retry_btn_cb(lv_event_t *e) {
  (void)e;
  ui_manager_note_touch();
  s_in_error = false;
  lv_obj_add_flag(s_btn_retry, LV_OBJ_FLAG_HIDDEN);
  voice_app_trigger_listen();
}

lv_obj_t *ui_voice_create(void) {
  if (s_scr) return s_scr;
  const ui_theme_colors_t *th = ui_theme_get(false);

  s_scr = lv_obj_create(NULL);
  ui_style_screen(s_scr, th);

  // Top status pill
  s_status_pill = lv_obj_create(s_scr);
  ui_style_reset_box(s_status_pill);
  lv_obj_set_size(s_status_pill, 140, 30);
  lv_obj_align(s_status_pill, LV_ALIGN_TOP_MID, 0, 10);
  lv_obj_set_style_bg_color(s_status_pill, th->primary_soft, 0);
  lv_obj_set_style_bg_opa(s_status_pill, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(s_status_pill, 15, 0);
  lv_obj_clear_flag(s_status_pill, LV_OBJ_FLAG_CLICKABLE);
  s_status_lbl = ui_create_cn_label(s_status_pill, "我在～", th->primary, false);
  lv_obj_center(s_status_lbl);

  // Center Lulu (never overlapped by bottom subtitle card at y=212)
  s_lulu = ui_lulu_create(s_scr);
  if (s_lulu) {
    lv_obj_set_pos(ui_lulu_obj(s_lulu), 150, 34);
  }

  // Bottom full-width subtitle card (10,210) 460x102
  s_card = lv_obj_create(s_scr);
  ui_style_card(s_card, th, 16);
  lv_obj_set_size(s_card, 460, 102);
  lv_obj_set_pos(s_card, 10, 210);
  lv_obj_set_style_pad_hor(s_card, 10, 0);
  lv_obj_set_style_pad_ver(s_card, 8, 0);

  s_stt_lbl = ui_create_cn_label(s_card, "", th->text_muted, false);
  lv_obj_set_size(s_stt_lbl, 348, 22);
  lv_label_set_long_mode(s_stt_lbl, LV_LABEL_LONG_DOT);
  lv_obj_set_pos(s_stt_lbl, 2, 0);

  s_sub_lbl = ui_create_cn_label(s_card, "", th->text, true);
  lv_obj_set_width(s_sub_lbl, 348);
  lv_label_set_long_mode(s_sub_lbl, LV_LABEL_LONG_WRAP);
  lv_obj_set_pos(s_sub_lbl, 2, 20);

  s_countdown_bar = lv_bar_create(s_card);
  lv_obj_set_size(s_countdown_bar, 342, 6);
  lv_obj_align(s_countdown_bar, LV_ALIGN_BOTTOM_LEFT, 2, -2);
  lv_bar_set_range(s_countdown_bar, 0, 5);
  lv_bar_set_value(s_countdown_bar, 0, LV_ANIM_OFF);
  lv_obj_set_style_bg_color(s_countdown_bar, th->card_alt, LV_PART_MAIN);
  lv_obj_set_style_bg_color(s_countdown_bar, th->primary, LV_PART_INDICATOR);
  lv_obj_set_style_radius(s_countdown_bar, 3, LV_PART_MAIN);
  lv_obj_set_style_radius(s_countdown_bar, 3, LV_PART_INDICATOR);
  lv_obj_add_flag(s_countdown_bar, LV_OBJ_FLAG_HIDDEN);

  s_btn_action = lv_btn_create(s_card);
  ui_style_pill_btn(s_btn_action, th->card_alt, th->text, 12);
  lv_obj_set_size(s_btn_action, 86, 36);
  lv_obj_align(s_btn_action, LV_ALIGN_BOTTOM_RIGHT, 0, -2);
  lv_obj_add_event_cb(s_btn_action, action_btn_cb, LV_EVENT_CLICKED, NULL);
  s_btn_action_lbl = ui_create_cn_label(s_btn_action, "停止", th->text, false);
  lv_obj_center(s_btn_action_lbl);

  s_btn_retry = lv_btn_create(s_card);
  ui_style_pill_btn(s_btn_retry, th->primary, lv_color_white(), 12);
  lv_obj_set_size(s_btn_retry, 86, 34);
  lv_obj_align(s_btn_retry, LV_ALIGN_TOP_RIGHT, 0, 0);
  lv_obj_add_event_cb(s_btn_retry, retry_btn_cb, LV_EVENT_CLICKED, NULL);
  s_btn_retry_lbl = ui_create_cn_label(s_btn_retry, "重试", lv_color_white(), false);
  lv_obj_center(s_btn_retry_lbl);
  lv_obj_add_flag(s_btn_retry, LV_OBJ_FLAG_HIDDEN);

  return s_scr;
}

void ui_voice_apply_theme(bool night) {
  if (!s_scr) return;
  s_night = night;
  const ui_theme_colors_t *th = ui_theme_get(night);

  ui_style_screen(s_scr, th);
  lv_obj_set_style_bg_color(s_status_pill, s_in_error ? th->accent_soft : th->primary_soft, 0);
  lv_obj_set_style_text_color(s_status_lbl, s_in_error ? th->danger : th->primary, 0);
  ui_style_card(s_card, th, 16);
  lv_obj_set_style_text_color(s_stt_lbl, th->text_muted, 0);
  lv_obj_set_style_text_color(s_sub_lbl, s_in_error ? th->danger : th->text, 0);
  lv_obj_set_style_bg_color(s_countdown_bar, th->card_alt, LV_PART_MAIN);
  lv_obj_set_style_bg_color(s_countdown_bar, th->primary, LV_PART_INDICATOR);
  ui_style_pill_btn(s_btn_action, th->card_alt, th->text, 12);
  lv_obj_set_style_text_color(s_btn_action_lbl, th->text, 0);
  ui_style_pill_btn(s_btn_retry, th->primary, lv_color_white(), 12);
  lv_obj_set_style_text_color(s_btn_retry_lbl, lv_color_white(), 0);
  if (s_lulu) ui_lulu_set_night(s_lulu, night);
}

void ui_voice_handle_event(voice_ui_evt_t evt, voice_err_t err, int level, const char *text) {
  if (!s_scr) ui_voice_create();
  const ui_theme_colors_t *th = ui_theme_get(s_night);

  s_in_error = false;
  lv_obj_add_flag(s_countdown_bar, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_flag(s_btn_retry, LV_OBJ_FLAG_HIDDEN);
  lv_obj_set_style_bg_color(s_status_pill, th->primary_soft, 0);
  lv_obj_set_style_text_color(s_status_lbl, th->primary, 0);
  lv_obj_set_style_text_color(s_sub_lbl, th->text, 0);

  switch (evt) {
    case VOICE_UI_EVT_WAKE:
      lv_label_set_text(s_status_lbl, "我在～");
      lv_label_set_text(s_stt_lbl, "");
      set_sub_text("我在听，请说吧");
      lv_label_set_text(s_btn_action_lbl, "停止");
      if (s_lulu) ui_lulu_set_mood(s_lulu, LULU_MOOD_SMILE, 0);
      break;

    case VOICE_UI_EVT_LISTENING:
      lv_label_set_text(s_status_lbl, "正在听");
      set_sub_text((text && text[0]) ? text : "请继续说…");
      lv_label_set_text(s_btn_action_lbl, "停止");
      if (s_lulu) {
        ui_lulu_set_mood(s_lulu, LULU_MOOD_LISTEN, 0);
        ui_lulu_set_audio_level(s_lulu, level);
      }
      break;

    case VOICE_UI_EVT_THINKING:
      lv_label_set_text(s_status_lbl, "让我想想");
      if (text && text[0]) {
        char stt[280];
        snprintf(stt, sizeof(stt), "你：%s", text);
        lv_label_set_text(s_stt_lbl, stt);
      }
      set_sub_text("正在整理回答…");
      lv_label_set_text(s_btn_action_lbl, "停止");
      if (s_lulu) ui_lulu_set_mood(s_lulu, LULU_MOOD_THINK, 0);
      break;

    case VOICE_UI_EVT_SPEAKING:
      lv_label_set_text(s_status_lbl, "小噜说");
      set_sub_text((text && text[0]) ? text : "正在回复…");
      lv_label_set_text(s_btn_action_lbl, "停止");
      if (s_lulu) ui_lulu_set_mood(s_lulu, LULU_MOOD_SPEAK, 0);
      break;

    case VOICE_UI_EVT_FOLLOWUP:
      lv_label_set_text(s_status_lbl, "请继续说");
      lv_label_set_text(s_btn_action_lbl, "退出");
      lv_bar_set_value(s_countdown_bar, level < 0 ? 0 : (level > 5 ? 5 : level), LV_ANIM_OFF);
      lv_obj_clear_flag(s_countdown_bar, LV_OBJ_FLAG_HIDDEN);
      if (s_lulu) ui_lulu_set_mood(s_lulu, LULU_MOOD_IDLE, 0);
      break;

    case VOICE_UI_EVT_ERROR:
      s_in_error = true;
      lv_obj_set_style_bg_color(s_status_pill, th->accent_soft, 0);
      lv_obj_set_style_text_color(s_status_lbl, th->danger, 0);
      lv_obj_set_style_text_color(s_sub_lbl, th->danger, 0);
      lv_label_set_text(s_status_lbl, "出了点问题");
      set_sub_text(voice_err_cn(err));
      lv_label_set_text(s_btn_action_lbl, "退出");
      if (err != VOICE_ERR_MIC_FAIL && err != VOICE_ERR_NO_MEM) {
        lv_obj_clear_flag(s_btn_retry, LV_OBJ_FLAG_HIDDEN);
      }
      if (s_lulu) {
        ui_lulu_mood_t m = (err == VOICE_ERR_NO_HEAR) ? LULU_MOOD_CONFUSED : LULU_MOOD_SAD;
        ui_lulu_set_mood(s_lulu, m, 0);
      }
      break;

    case VOICE_UI_EVT_IDLE:
    default:
      break;
  }
}

void ui_voice_on_leave(void) {
  s_in_error = false;
  if (s_stt_lbl) lv_label_set_text(s_stt_lbl, "");
  if (s_sub_lbl) lv_label_set_text(s_sub_lbl, "");
  if (s_countdown_bar) lv_obj_add_flag(s_countdown_bar, LV_OBJ_FLAG_HIDDEN);
  if (s_btn_retry) lv_obj_add_flag(s_btn_retry, LV_OBJ_FLAG_HIDDEN);
  if (s_lulu) ui_lulu_set_mood(s_lulu, LULU_MOOD_IDLE, 0);
}
