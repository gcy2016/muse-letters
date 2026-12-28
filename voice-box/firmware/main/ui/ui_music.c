#include "ui_music.h"

#include <stdio.h>
#include <string.h>

#include "audio_hal.h"
#include "box_prefs.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "music_player.h"
#include "voice_config.h"
#include "ui_fonts.h"
#include "ui_lulu.h"
#include "ui_manager.h"
#include "ui_theme.h"

static lv_obj_t *s_scr = NULL;
static ui_lulu_t *s_lulu = NULL;

static lv_obj_t *s_card = NULL;
static lv_obj_t *s_title_lbl = NULL;
static lv_obj_t *s_artist_lbl = NULL;
static lv_obj_t *s_time_lbl = NULL;
static lv_obj_t *s_prog_bar = NULL;
static lv_obj_t *s_err_lbl = NULL;

static lv_obj_t *s_btn_prev = NULL;
static lv_obj_t *s_btn_prev_icon = NULL;
static lv_obj_t *s_btn_play = NULL;
static lv_obj_t *s_btn_play_icon = NULL;
static lv_obj_t *s_btn_next = NULL;
static lv_obj_t *s_btn_next_icon = NULL;

static lv_obj_t *s_btn_vdown = NULL;
static lv_obj_t *s_btn_vdown_icon = NULL;
static lv_obj_t *s_vol_bar = NULL;
static lv_obj_t *s_vol_lbl = NULL;
static lv_obj_t *s_btn_vup = NULL;
static lv_obj_t *s_btn_vup_icon = NULL;

static lv_obj_t *s_btn_home = NULL;
static lv_obj_t *s_btn_home_lbl = NULL;

static bool s_night = false;

static void fmt_mmss(uint32_t sec, char *buf, size_t len) {
  snprintf(buf, len, "%02lu:%02lu", (unsigned long)(sec / 60), (unsigned long)(sec % 60));
}

static volatile bool s_track_ctrl_busy = false;

static void track_ctrl_task(void *arg) {
  int op = (int)(intptr_t)arg;
  if (op < 0) {
    music_prev();
  } else if (op > 0) {
    music_next();
  } else {
    const char *url = music_current_url();
    if (url && url[0]) music_play_url(url);
  }
  s_track_ctrl_busy = false;
  vTaskDelete(NULL);
}

static void launch_track_ctrl(int op) {
  if (s_track_ctrl_busy) return;
  s_track_ctrl_busy = true;
  if (xTaskCreatePinnedToCore(track_ctrl_task, "m_ctrl", 4096,
                              (void *)(intptr_t)op, 3, NULL, 1) != pdPASS) {
    s_track_ctrl_busy = false;
  }
}

static void prev_cb(lv_event_t *e) {
  (void)e;
  ui_manager_note_touch();
  if (music_can_prev()) {
    launch_track_ctrl(-1);
  }
}

static void play_cb(lv_event_t *e) {
  (void)e;
  ui_manager_note_touch();
  music_info_t info;
  music_get_info(&info);
  if (info.playing && !info.paused) {
    music_pause();
    ui_music_refresh();
  } else if (info.paused) {
    music_resume();
    ui_music_refresh();
  } else {
    const char *url = music_current_url();
    if (url && url[0]) {
      launch_track_ctrl(0);
    } else {
      ui_manager_show_toast("暂无播放记录", 1800);
    }
  }
}

static void next_cb(lv_event_t *e) {
  (void)e;
  ui_manager_note_touch();
  if (music_can_next()) {
    launch_track_ctrl(+1);
  }
}

static void adjust_volume(int delta) {
  ui_manager_note_touch();
  int v = audio_hal_get_volume() + delta;
  if (v < 0) v = 0;
  if (v > 100) v = 100;
  audio_hal_set_volume(v);
  box_prefs_set_volume((uint8_t)v);
  ui_music_refresh();
}

static void vdown_cb(lv_event_t *e) {
  (void)e;
  adjust_volume(-5);
}

static void vup_cb(lv_event_t *e) {
  (void)e;
  adjust_volume(5);
}

static void home_cb(lv_event_t *e) {
  (void)e;
  ui_manager_note_touch();
  ui_manager_goto(UI_PAGE_HOME);
}


// ---- Preset playlist (screen tap-to-play, no keyboard search) ----
// Tap a song: POST {title, artist} to gateway /song; the gateway fetches
// via the cloud function and pushes the stream back through /play.
typedef struct {
  const char *title;
  const char *artist;
} preset_song_t;

static const preset_song_t kPresetSongs[] = {
    {"断桥残雪", "许嵩"}, {"素颜", "许嵩"},   {"庐州月", "许嵩"},
    {"稻香", "周杰伦"},   {"七里香", "周杰伦"}, {"晴天", "周杰伦"},
};
#define PRESET_COUNT (sizeof(kPresetSongs) / sizeof(kPresetSongs[0]))
#define PRESET_PER_PAGE 3
#define PRESET_PAGES ((PRESET_COUNT + PRESET_PER_PAGE - 1) / PRESET_PER_PAGE)

static lv_obj_t *s_preset_box = NULL;
static lv_obj_t *s_preset_btns[PRESET_PER_PAGE];
static lv_obj_t *s_preset_lbls[PRESET_PER_PAGE];
static lv_obj_t *s_preset_prev = NULL;
static lv_obj_t *s_preset_prev_ico = NULL;
static lv_obj_t *s_preset_next = NULL;
static lv_obj_t *s_preset_next_ico = NULL;
static lv_obj_t *s_preset_pg_lbl = NULL;
static size_t s_preset_page = 0;
static volatile bool s_preset_busy = false;

static void preset_song_task(void *arg) {
  const preset_song_t *song = (const preset_song_t *)arg;
  const char *base = voice_config_get_url();
  if (!base || base[0] == '\0') {
    ui_manager_show_toast("语音网关未配置", 2200);
    s_preset_busy = false;
    vTaskDelete(NULL);
    return;
  }
  size_t blen = strlen(base);
  while (blen > 0 && base[blen - 1] == '/') blen--;
  char url[320];
  snprintf(url, sizeof(url), "%.*s/song", (int)blen, base);
  char body[160];
  snprintf(body, sizeof(body), "{\"title\":\"%s\",\"artist\":\"%s\"}",
           song->title, song->artist);
  esp_http_client_config_t cfg = {
      .url = url,
      .method = HTTP_METHOD_POST,
      .timeout_ms = 10000,
      .crt_bundle_attach = esp_crt_bundle_attach,
  };
  esp_http_client_handle_t client = esp_http_client_init(&cfg);
  int status = 0;
  esp_err_t err = ESP_FAIL;
  if (client) {
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "X-Voice-Token", voice_config_get_token());
    esp_http_client_set_post_field(client, body, strlen(body));
    err = esp_http_client_perform(client);
    status = esp_http_client_get_status_code(client);
    ESP_LOGI("ui_music", "preset %s -> err=%s status=%d", song->title,
             esp_err_to_name(err), status);
    esp_http_client_cleanup(client);
  }
  if (err != ESP_OK) {
    ui_manager_show_toast("点播失败，请检查网关", 2400);
  } else if (status == 400) {
    ui_manager_show_toast("点歌源未配置", 2400);
  } else if (status < 200 || status >= 300) {
    ui_manager_show_toast("点播失败，请重试", 2400);
  }
  s_preset_busy = false;
  vTaskDelete(NULL);
}

static void refresh_preset_page(void);

static void preset_cb(lv_event_t *e) {
  if (ui_manager_swipe_consumed()) return;
  ui_manager_note_touch();
  size_t slot = (size_t)(uintptr_t)lv_event_get_user_data(e);
  size_t idx = s_preset_page * PRESET_PER_PAGE + slot;
  if (idx >= PRESET_COUNT) return;
  const preset_song_t *song = &kPresetSongs[idx];
  if (s_preset_busy) {
    ui_manager_show_toast("正在点播中，请稍等", 1500);
    return;
  }
  s_preset_busy = true;
  char toast[96];
  snprintf(toast, sizeof(toast), "正在点播《%s》", song->title);
  ui_manager_show_toast(toast, 2200);
  if (xTaskCreate(preset_song_task, "preset_song", 6144, (void *)song, 5, NULL) != pdPASS) {
    s_preset_busy = false;
    ui_manager_show_toast("点播启动失败", 2000);
  }
}

static void preset_prev_cb(lv_event_t *e) {
  (void)e;
  ui_manager_note_touch();
  if (s_preset_page > 0) {
    s_preset_page--;
    refresh_preset_page();
  }
}

static void preset_next_cb(lv_event_t *e) {
  (void)e;
  ui_manager_note_touch();
  if (s_preset_page + 1 < PRESET_PAGES) {
    s_preset_page++;
    refresh_preset_page();
  }
}

static void refresh_preset_page(void) {
  if (!s_preset_box) return;
  const ui_theme_colors_t *th = ui_theme_get(s_night);
  for (size_t i = 0; i < PRESET_PER_PAGE; i++) {
    size_t idx = s_preset_page * PRESET_PER_PAGE + i;
    if (idx < PRESET_COUNT) {
      char label[96];
      snprintf(label, sizeof(label), "%s · %s", kPresetSongs[idx].title,
               kPresetSongs[idx].artist);
      lv_label_set_text(s_preset_lbls[i], label);
      ui_style_pill_btn(s_preset_btns[i], th->card_alt, th->text, 10);
      lv_obj_set_style_text_color(s_preset_lbls[i], th->text, 0);
      lv_obj_clear_flag(s_preset_btns[i], LV_OBJ_FLAG_HIDDEN);
    } else {
      lv_obj_add_flag(s_preset_btns[i], LV_OBJ_FLAG_HIDDEN);
    }
  }
  if (s_preset_pg_lbl) {
    char pb[16];
    snprintf(pb, sizeof(pb), "%u/%u", (unsigned)(s_preset_page + 1), (unsigned)PRESET_PAGES);
    lv_label_set_text(s_preset_pg_lbl, pb);
    lv_obj_set_style_text_color(s_preset_pg_lbl, th->text_muted, 0);
  }
  if (s_preset_prev) {
    bool ok = s_preset_page > 0;
    ui_style_pill_btn(s_preset_prev, th->card_alt, th->text, 8);
    if (s_preset_prev_ico) lv_obj_set_style_text_color(s_preset_prev_ico, th->text, 0);
    if (ok) lv_obj_clear_state(s_preset_prev, LV_STATE_DISABLED);
    else lv_obj_add_state(s_preset_prev, LV_STATE_DISABLED);
    lv_obj_set_style_opa(s_preset_prev, ok ? LV_OPA_COVER : LV_OPA_40, 0);
  }
  if (s_preset_next) {
    bool ok = s_preset_page + 1 < PRESET_PAGES;
    ui_style_pill_btn(s_preset_next, th->card_alt, th->text, 8);
    if (s_preset_next_ico) lv_obj_set_style_text_color(s_preset_next_ico, th->text, 0);
    if (ok) lv_obj_clear_state(s_preset_next, LV_STATE_DISABLED);
    else lv_obj_add_state(s_preset_next, LV_STATE_DISABLED);
    lv_obj_set_style_opa(s_preset_next, ok ? LV_OPA_COVER : LV_OPA_40, 0);
  }
}

static void build_preset_list(lv_obj_t *parent, const ui_theme_colors_t *th) {
  s_preset_box = lv_obj_create(parent);
  ui_style_reset_box(s_preset_box);
  lv_obj_set_size(s_preset_box, 180, 140);
  lv_obj_set_pos(s_preset_box, 10, 174);

  for (size_t i = 0; i < PRESET_PER_PAGE; i++) {
    lv_obj_t *btn = lv_btn_create(s_preset_box);
    ui_style_pill_btn(btn, th->card_alt, th->text, 10);
    lv_obj_set_size(btn, 178, 32);
    lv_obj_set_pos(btn, 0, (lv_coord_t)(i * 36));
    lv_obj_add_event_cb(btn, preset_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
    lv_obj_t *lbl = ui_create_cn_label(btn, "", th->text, false);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(lbl, 166);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(lbl);
    s_preset_btns[i] = btn;
    s_preset_lbls[i] = lbl;
  }

  s_preset_prev = lv_btn_create(s_preset_box);
  ui_style_pill_btn(s_preset_prev, th->card_alt, th->text, 8);
  lv_obj_set_size(s_preset_prev, 54, 26);
  lv_obj_set_pos(s_preset_prev, 0, 112);
  lv_obj_add_event_cb(s_preset_prev, preset_prev_cb, LV_EVENT_CLICKED, NULL);
  s_preset_prev_ico = ui_create_icon_label(s_preset_prev, LV_SYMBOL_LEFT, th->text, true);
  lv_obj_center(s_preset_prev_ico);

  s_preset_pg_lbl = ui_create_cn_label(s_preset_box, "1/2", th->text_muted, false);
  lv_obj_set_width(s_preset_pg_lbl, 64);
  lv_obj_set_style_text_align(s_preset_pg_lbl, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_pos(s_preset_pg_lbl, 57, 116);

  s_preset_next = lv_btn_create(s_preset_box);
  ui_style_pill_btn(s_preset_next, th->card_alt, th->text, 8);
  lv_obj_set_size(s_preset_next, 54, 26);
  lv_obj_set_pos(s_preset_next, 124, 112);
  lv_obj_add_event_cb(s_preset_next, preset_next_cb, LV_EVENT_CLICKED, NULL);
  s_preset_next_ico = ui_create_icon_label(s_preset_next, LV_SYMBOL_RIGHT, th->text, true);
  lv_obj_center(s_preset_next_ico);

  refresh_preset_page();
}

lv_obj_t *ui_music_create(void) {
  if (s_scr) return s_scr;
  const ui_theme_colors_t *th = ui_theme_get(false);

  s_scr = lv_obj_create(NULL);
  ui_style_screen(s_scr, th);

  // Left side Lulu in music mood (top-left, clear above preset list)
  s_lulu = ui_lulu_create(s_scr);
  if (s_lulu) {
    lv_obj_set_pos(ui_lulu_obj(s_lulu), 10, 4);
    ui_lulu_set_base_mood(s_lulu, LULU_MOOD_MUSIC);
    ui_lulu_set_mood(s_lulu, LULU_MOOD_MUSIC, 0);
  }

  build_preset_list(s_scr, th);

  // Right side card (200,26) 268x268
  s_card = lv_obj_create(s_scr);
  ui_style_card(s_card, th, 16);
  lv_obj_set_size(s_card, 268, 268);
  lv_obj_set_pos(s_card, 200, 26);
  lv_obj_set_style_pad_all(s_card, 14, 0);

  s_title_lbl = ui_create_cn_label(s_card, "无播放记录", th->text, true);
  lv_obj_set_width(s_title_lbl, 240);
  lv_label_set_long_mode(s_title_lbl, LV_LABEL_LONG_SCROLL_CIRCULAR);
  lv_obj_set_pos(s_title_lbl, 0, 2);

  s_artist_lbl = ui_create_cn_label(s_card, "", th->text_muted, false);
  lv_obj_set_width(s_artist_lbl, 240);
  lv_label_set_long_mode(s_artist_lbl, LV_LABEL_LONG_DOT);
  lv_obj_set_pos(s_artist_lbl, 0, 32);

  s_prog_bar = lv_bar_create(s_card);
  lv_obj_set_size(s_prog_bar, 240, 8);
  lv_obj_set_pos(s_prog_bar, 0, 66);
  lv_bar_set_range(s_prog_bar, 0, 100);
  lv_bar_set_value(s_prog_bar, 0, LV_ANIM_OFF);
  lv_obj_set_style_bg_color(s_prog_bar, th->card_alt, LV_PART_MAIN);
  lv_obj_set_style_bg_color(s_prog_bar, th->primary, LV_PART_INDICATOR);
  lv_obj_set_style_radius(s_prog_bar, 4, LV_PART_MAIN);
  lv_obj_set_style_radius(s_prog_bar, 4, LV_PART_INDICATOR);
  lv_obj_add_flag(s_prog_bar, LV_OBJ_FLAG_HIDDEN);

  s_time_lbl = ui_create_cn_label(s_card, "00:00", th->text_muted, false);
  lv_obj_set_pos(s_time_lbl, 0, 78);

  s_err_lbl = ui_create_cn_label(s_card, "", th->danger, false);
  lv_obj_set_width(s_err_lbl, 180);
  lv_label_set_long_mode(s_err_lbl, LV_LABEL_LONG_DOT);
  lv_obj_set_pos(s_err_lbl, 60, 78);
  lv_obj_add_flag(s_err_lbl, LV_OBJ_FLAG_HIDDEN);

  // Controls row: Prev, Play/Pause, Next
  s_btn_prev = lv_btn_create(s_card);
  ui_style_pill_btn(s_btn_prev, th->card_alt, th->text, 22);
  lv_obj_set_size(s_btn_prev, 56, 44);
  lv_obj_set_pos(s_btn_prev, 12, 108);
  lv_obj_add_event_cb(s_btn_prev, prev_cb, LV_EVENT_CLICKED, NULL);
  s_btn_prev_icon = ui_create_icon_label(s_btn_prev, LV_SYMBOL_PREV, th->text, false);
  lv_obj_center(s_btn_prev_icon);

  s_btn_play = lv_btn_create(s_card);
  ui_style_pill_btn(s_btn_play, th->primary, lv_color_white(), 24);
  lv_obj_set_size(s_btn_play, 72, 48);
  lv_obj_set_pos(s_btn_play, 84, 106);
  lv_obj_add_event_cb(s_btn_play, play_cb, LV_EVENT_CLICKED, NULL);
  s_btn_play_icon = ui_create_icon_label(s_btn_play, LV_SYMBOL_PLAY, lv_color_white(), false);
  lv_obj_center(s_btn_play_icon);

  s_btn_next = lv_btn_create(s_card);
  ui_style_pill_btn(s_btn_next, th->card_alt, th->text, 22);
  lv_obj_set_size(s_btn_next, 56, 44);
  lv_obj_set_pos(s_btn_next, 172, 108);
  lv_obj_add_event_cb(s_btn_next, next_cb, LV_EVENT_CLICKED, NULL);
  s_btn_next_icon = ui_create_icon_label(s_btn_next, LV_SYMBOL_NEXT, th->text, false);
  lv_obj_center(s_btn_next_icon);

  // Volume row: - / bar / +
  s_btn_vdown = lv_btn_create(s_card);
  ui_style_pill_btn(s_btn_vdown, th->card_alt, th->text, 12);
  lv_obj_set_size(s_btn_vdown, 36, 32);
  lv_obj_set_pos(s_btn_vdown, 0, 168);
  lv_obj_add_event_cb(s_btn_vdown, vdown_cb, LV_EVENT_CLICKED, NULL);
  s_btn_vdown_icon = ui_create_icon_label(s_btn_vdown, LV_SYMBOL_MINUS, th->text, true);
  lv_obj_center(s_btn_vdown_icon);

  s_vol_bar = lv_bar_create(s_card);
  lv_obj_set_size(s_vol_bar, 118, 10);
  lv_obj_set_pos(s_vol_bar, 44, 179);
  lv_bar_set_range(s_vol_bar, 0, 100);
  lv_bar_set_value(s_vol_bar, audio_hal_get_volume(), LV_ANIM_OFF);
  lv_obj_set_style_bg_color(s_vol_bar, th->card_alt, LV_PART_MAIN);
  lv_obj_set_style_bg_color(s_vol_bar, th->primary, LV_PART_INDICATOR);
  lv_obj_set_style_radius(s_vol_bar, 5, LV_PART_MAIN);
  lv_obj_set_style_radius(s_vol_bar, 5, LV_PART_INDICATOR);

  s_vol_lbl = ui_create_cn_label(s_card, "80%", th->text_muted, false);
  lv_obj_set_pos(s_vol_lbl, 166, 173);

  s_btn_vup = lv_btn_create(s_card);
  ui_style_pill_btn(s_btn_vup, th->card_alt, th->text, 12);
  lv_obj_set_size(s_btn_vup, 36, 32);
  lv_obj_set_pos(s_btn_vup, 204, 168);
  lv_obj_add_event_cb(s_btn_vup, vup_cb, LV_EVENT_CLICKED, NULL);
  s_btn_vup_icon = ui_create_icon_label(s_btn_vup, LV_SYMBOL_PLUS, th->text, true);
  lv_obj_center(s_btn_vup_icon);

  // Return home (keeps playing in background)
  s_btn_home = lv_btn_create(s_card);
  ui_style_pill_btn(s_btn_home, th->card_alt, th->text, 12);
  lv_obj_set_size(s_btn_home, 240, 34);
  lv_obj_align(s_btn_home, LV_ALIGN_BOTTOM_MID, 0, 0);
  lv_obj_add_event_cb(s_btn_home, home_cb, LV_EVENT_CLICKED, NULL);
  s_btn_home_lbl = ui_create_cn_label(s_btn_home, "返回首页", th->text, false);
  lv_obj_center(s_btn_home_lbl);

  return s_scr;
}

void ui_music_apply_theme(bool night) {
  if (!s_scr) return;
  s_night = night;
  const ui_theme_colors_t *th = ui_theme_get(night);

  ui_style_screen(s_scr, th);
  ui_style_card(s_card, th, 16);
  lv_obj_set_style_text_color(s_title_lbl, th->text, 0);
  lv_obj_set_style_text_color(s_artist_lbl, th->text_muted, 0);
  lv_obj_set_style_text_color(s_time_lbl, th->text_muted, 0);
  lv_obj_set_style_text_color(s_err_lbl, th->danger, 0);
  lv_obj_set_style_bg_color(s_prog_bar, th->card_alt, LV_PART_MAIN);
  lv_obj_set_style_bg_color(s_prog_bar, th->primary, LV_PART_INDICATOR);

  ui_style_pill_btn(s_btn_prev, th->card_alt, th->text, 22);
  lv_obj_set_style_text_color(s_btn_prev_icon, th->text, 0);
  ui_style_pill_btn(s_btn_play, th->primary, lv_color_white(), 24);
  lv_obj_set_style_text_color(s_btn_play_icon, lv_color_white(), 0);
  ui_style_pill_btn(s_btn_next, th->card_alt, th->text, 22);
  lv_obj_set_style_text_color(s_btn_next_icon, th->text, 0);

  ui_style_pill_btn(s_btn_vdown, th->card_alt, th->text, 12);
  lv_obj_set_style_text_color(s_btn_vdown_icon, th->text, 0);
  ui_style_pill_btn(s_btn_vup, th->card_alt, th->text, 12);
  lv_obj_set_style_text_color(s_btn_vup_icon, th->text, 0);
  lv_obj_set_style_bg_color(s_vol_bar, th->card_alt, LV_PART_MAIN);
  lv_obj_set_style_bg_color(s_vol_bar, th->primary, LV_PART_INDICATOR);
  lv_obj_set_style_text_color(s_vol_lbl, th->text_muted, 0);

  ui_style_pill_btn(s_btn_home, th->card_alt, th->text, 12);
  lv_obj_set_style_text_color(s_btn_home_lbl, th->text, 0);

  refresh_preset_page();

  if (s_lulu) ui_lulu_set_night(s_lulu, night);
}

void ui_music_refresh(void) {
  if (!s_scr) return;
  music_info_t info;
  music_get_info(&info);
  const char *url = music_current_url();
  bool has_track = (url && url[0] != '\0') || info.title[0] != '\0' || info.playing;

  // Dirty-value cache to avoid redundant SPI screen repaints while playing.
  static char last_title[MUSIC_TITLE_CAP] = "";
  static char last_artist[MUSIC_ARTIST_CAP] = "";
  static char last_time[40] = "";
  static int32_t last_pct = -1;
  static int last_prog_vis = -1;
  static int last_err_vis = -1;
  static int last_playing_ico = -1;
  static int last_can_prev = -1;
  static int last_can_next = -1;
  static int last_vol = -1;
  static int last_mood = -1;

  const char *want_title = !has_track ? "无播放记录" : (info.title[0] ? info.title : "正在播放");
  const char *want_artist = !has_track ? "" : (info.artist[0] ? info.artist : "未知歌手");
  if (strcmp(last_title, want_title) != 0) {
    strlcpy(last_title, want_title, sizeof(last_title));
    lv_label_set_text(s_title_lbl, want_title);
  }
  if (strcmp(last_artist, want_artist) != 0) {
    strlcpy(last_artist, want_artist, sizeof(last_artist));
    lv_label_set_text(s_artist_lbl, want_artist);
  }

  char ebuf[16], tbuf[16], line[40];
  fmt_mmss(info.elapsed_sec, ebuf, sizeof(ebuf));
  if (info.duration_sec > 0) {
    fmt_mmss(info.duration_sec, tbuf, sizeof(tbuf));
    snprintf(line, sizeof(line), "%s/%s", ebuf, tbuf);
    uint32_t pct = (info.elapsed_sec * 100U) / info.duration_sec;
    if (pct > 100U) pct = 100U;
    if ((int32_t)pct != last_pct) {
      last_pct = (int32_t)pct;
      lv_bar_set_value(s_prog_bar, last_pct, LV_ANIM_OFF);
    }
    if (last_prog_vis != 1) {
      last_prog_vis = 1;
      lv_obj_clear_flag(s_prog_bar, LV_OBJ_FLAG_HIDDEN);
    }
  } else {
    snprintf(line, sizeof(line), "%s", ebuf);
    if (last_prog_vis != 0) {
      last_prog_vis = 0;
      lv_obj_add_flag(s_prog_bar, LV_OBJ_FLAG_HIDDEN);
    }
  }
  if (strcmp(last_time, line) != 0) {
    strlcpy(last_time, line, sizeof(last_time));
    lv_label_set_text(s_time_lbl, line);
  }

  int err_vis = info.err[0] ? 1 : 0;
  if (err_vis != last_err_vis) {
    last_err_vis = err_vis;
    if (err_vis) {
      lv_label_set_text(s_err_lbl, "播放失败，请重试");
      lv_obj_clear_flag(s_err_lbl, LV_OBJ_FLAG_HIDDEN);
    } else {
      lv_obj_add_flag(s_err_lbl, LV_OBJ_FLAG_HIDDEN);
    }
  }

  int play_ico = (info.playing && !info.paused) ? 1 : 0;
  if (play_ico != last_playing_ico) {
    last_playing_ico = play_ico;
    lv_label_set_text(s_btn_play_icon, play_ico ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
  }

  int cp = info.can_prev ? 1 : 0;
  if (cp != last_can_prev) {
    last_can_prev = cp;
    if (cp) lv_obj_clear_state(s_btn_prev, LV_STATE_DISABLED);
    else lv_obj_add_state(s_btn_prev, LV_STATE_DISABLED);
    lv_obj_set_style_opa(s_btn_prev, cp ? LV_OPA_COVER : LV_OPA_40, 0);
  }

  int cn = info.can_next ? 1 : 0;
  if (cn != last_can_next) {
    last_can_next = cn;
    if (cn) lv_obj_clear_state(s_btn_next, LV_STATE_DISABLED);
    else lv_obj_add_state(s_btn_next, LV_STATE_DISABLED);
    lv_obj_set_style_opa(s_btn_next, cn ? LV_OPA_COVER : LV_OPA_40, 0);
  }

  int vol = audio_hal_get_volume();
  if (vol < 0) vol = 0;
  if (vol > 100) vol = 100;
  if (vol != last_vol) {
    last_vol = vol;
    lv_bar_set_value(s_vol_bar, vol, LV_ANIM_OFF);
    char vb[16];
    snprintf(vb, sizeof(vb), "%d%%", vol);
    lv_label_set_text(s_vol_lbl, vb);
  }

  if (s_lulu) {
    ui_lulu_mood_t want_mood = (info.playing && !info.paused)
                                   ? LULU_MOOD_MUSIC
                                   : (s_night ? LULU_MOOD_SLEEP : LULU_MOOD_IDLE);
    if ((int)want_mood != last_mood) {
      last_mood = (int)want_mood;
      ui_lulu_set_base_mood(s_lulu, want_mood);
    }
  }
}
