#include "ui_lulu.h"

#include <stdlib.h>

#include "esp_random.h"
#include "lulu_sprites.h"
#include "ui_fonts.h"
#include "ui_theme.h"

// Forward declaration to avoid header cycle with ui_manager.h.
bool ui_manager_swipe_consumed(void);

struct ui_lulu_s {
  lv_obj_t *root;
  lv_obj_t *sprite_wrap;
  lv_obj_t *tail_img;
  lv_obj_t *base_img;
  lv_obj_t *face_img;

  // Overlay effects
  lv_obj_t *wave_grp;
  lv_obj_t *wave_bars[5];
  lv_obj_t *think_grp;
  lv_obj_t *think_dots[3];
  lv_obj_t *badge_lbl;   // "Zzz"
  lv_obj_t *music_grp;
  lv_obj_t *music_n1;
  lv_obj_t *music_n2;

  lv_timer_t *timer;

  ui_lulu_mood_t mood;
  ui_lulu_mood_t base_mood;
  bool night;
  int audio_level;
  uint32_t revert_at_ms;
  uint32_t tick_phase;

  // Autonomous blink state
  uint8_t blink_step;       // 0=open, 1=half, 2=blink, 3=half
  uint32_t next_blink_ms;

  // Autonomous tail wag state
  uint8_t wag_step;         // 0=mid, 1..4=wagging
  uint32_t next_wag_ms;

  // Tap detection (3 taps within 3s -> shy)
  uint32_t tap_times[3];
  uint8_t tap_idx;
  uint8_t tap_count;
  ui_lulu_tap_cb_t tap_cb;
  void *tap_user;
};

static uint32_t rand_range(uint32_t lo, uint32_t hi) {
  if (hi <= lo) return lo;
  return lo + (esp_random() % (hi - lo + 1));
}


static void hide_all_fx(ui_lulu_t *l) {
  lv_obj_add_flag(l->wave_grp, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_flag(l->think_grp, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_flag(l->badge_lbl, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_flag(l->music_grp, LV_OBJ_FLAG_HIDDEN);
}

static void set_tail_frame(ui_lulu_t *l, uint8_t frame) {
  if (!frame) {
    lv_obj_add_flag(l->tail_img, LV_OBJ_FLAG_HIDDEN);
    return;
  }
  const lv_img_dsc_t *tail = (frame & 1)
      ? (l->night ? &img_lulu_tail_left_night : &img_lulu_tail_left_day)
      : (l->night ? &img_lulu_tail_right_night : &img_lulu_tail_right_day);
  lv_img_set_src(l->tail_img, tail);
  lv_obj_clear_flag(l->tail_img, LV_OBJ_FLAG_HIDDEN);
}

static void set_face(ui_lulu_t *l, const lv_img_dsc_t *face) {
  if (face) {
    lv_img_set_src(l->face_img, face);
    lv_obj_clear_flag(l->face_img, LV_OBJ_FLAG_HIDDEN);
  } else {
    // The original portrait is also the neutral frame.
    lv_obj_add_flag(l->face_img, LV_OBJ_FLAG_HIDDEN);
  }
}

static void apply_visuals(ui_lulu_t *l) {
  const ui_theme_colors_t *th = ui_theme_get(l->night);
  hide_all_fx(l);
  lv_obj_set_y(l->sprite_wrap, 0);
  lv_img_set_src(l->base_img, l->night ? &img_lulu_night_base : &img_lulu_base);
  lv_obj_set_style_img_recolor(l->face_img, lv_color_black(), 0);
  lv_obj_set_style_img_recolor_opa(l->face_img, l->night ? 61 : LV_OPA_TRANSP, 0);
  set_tail_frame(l, l->mood == LULU_MOOD_IDLE ? l->wag_step : 0);
  const lv_img_dsc_t *face = NULL;
  switch (l->mood) {
    case LULU_MOOD_IDLE:
      if (l->blink_step) face = l->blink_step == 2 ? &img_lulu_face_sleep : &img_lulu_face_half;
      break;
    case LULU_MOOD_SMILE:
    case LULU_MOOD_SHY:
      face = l->mood == LULU_MOOD_SHY ? &img_lulu_face_shy : &img_lulu_face_smile;
      break;
    case LULU_MOOD_LISTEN:
      face = &img_lulu_face_listen;
      lv_obj_clear_flag(l->wave_grp, LV_OBJ_FLAG_HIDDEN);
      break;
    case LULU_MOOD_THINK:
      face = &img_lulu_face_think;
      lv_obj_clear_flag(l->think_grp, LV_OBJ_FLAG_HIDDEN);
      break;
    case LULU_MOOD_SPEAK:
      face = &img_lulu_face_speak;
      break;
    case LULU_MOOD_MUSIC:
      face = &img_lulu_face_music;
      lv_obj_clear_flag(l->music_grp, LV_OBJ_FLAG_HIDDEN);
      break;
    case LULU_MOOD_SLEEP:
      face = &img_lulu_face_sleep;
      lv_label_set_text(l->badge_lbl, "Zzz");
      lv_obj_set_style_text_color(l->badge_lbl, th->primary, 0);
      lv_obj_set_pos(l->badge_lbl, 132, 16);
      lv_obj_clear_flag(l->badge_lbl, LV_OBJ_FLAG_HIDDEN);
      break;
    case LULU_MOOD_CONFUSED:
      face = &img_lulu_face_confused;
      break;
    case LULU_MOOD_SAD:
      face = &img_lulu_face_sad;
      break;
    case LULU_MOOD_SURPRISE:
      face = &img_lulu_face_surprise;
      break;
  }
  set_face(l, face);
}

static void lulu_timer_cb(lv_timer_t *t) {
  ui_lulu_t *l = (ui_lulu_t *)t->user_data;
  if (!l || !lv_obj_is_visible(l->root)) return;

  uint32_t now = lv_tick_get();
  l->tick_phase++;

  // Auto-revert temporary mood.
  if (l->revert_at_ms != 0 && (int32_t)(now - l->revert_at_ms) >= 0) {
    l->revert_at_ms = 0;
    l->mood = l->base_mood;
    l->blink_step = 0;
    apply_visuals(l);
  }

  if (l->mood == LULU_MOOD_SLEEP) {
    // Slow breathing ±2px and gently floating Zzz every ~2.5s.
    static const int8_t breath_seq[12] = {0, 1, 2, 2, 1, 0, -1, -2, -2, -1, 0, 0};
    lv_coord_t by = breath_seq[(l->tick_phase / 2) % 12];
    lv_obj_set_y(l->sprite_wrap, by);
    uint32_t zp = l->tick_phase % 14;
    lv_coord_t zy = (lv_coord_t)(22 - (int)(zp < 10 ? zp : 10));
    lv_obj_set_pos(l->badge_lbl, 132 + (zp > 5 ? 4 : 0), zy);
    lv_obj_set_style_text_opa(l->badge_lbl,
                              zp < 10 ? LV_OPA_COVER : LV_OPA_40, 0);
    return;
  }

  if (l->mood == LULU_MOOD_IDLE) {
    // Random blink every 3..8 s.
    if (l->blink_step > 0) {
      l->blink_step++;
      if (l->blink_step > 3) {
        l->blink_step = 0;
        l->next_blink_ms = now + rand_range(3000, 8000);
      }
      apply_visuals(l);
    } else if ((int32_t)(now - l->next_blink_ms) >= 0) {
      l->blink_step = 1;
      apply_visuals(l);
    }

    // Occasional tail wag every 20..60 s.
    if (l->wag_step > 0) {
      l->wag_step++;
      if (l->wag_step > 4) {
        l->wag_step = 0;
        l->next_wag_ms = now + rand_range(20000, 60000);
      }
      set_tail_frame(l, l->wag_step);
    } else if ((int32_t)(now - l->next_wag_ms) >= 0) {
      l->wag_step = 1;
      set_tail_frame(l, l->wag_step);
    }
    return;
  }

  if (l->mood == LULU_MOOD_SPEAK) {
    static const lv_img_dsc_t *const seq[] = {
        &img_lulu_face_listen, &img_lulu_face_speak, &img_lulu_face_listen, NULL,
    };
    set_face(l, seq[l->tick_phase % 4]);
    return;
  }

  if (l->mood == LULU_MOOD_LISTEN) {
    // 5 animated wave bars responsive to audio_level.
    int base = l->audio_level > 10 ? l->audio_level : 25;
    static const uint8_t mult[5] = {55, 85, 100, 80, 50};
    for (int i = 0; i < 5; i++) {
      int wave = (int)((l->tick_phase + i * 2) % 6);
      int osc = (wave < 3) ? (wave + 1) : (6 - wave);
      lv_coord_t h = (lv_coord_t)(6 + ((base * mult[i] * osc) / 3000));
      if (h > 22) h = 22;
      lv_obj_set_height(l->wave_bars[i], h);
      lv_obj_set_y(l->wave_bars[i], 22 - h);
    }
    return;
  }

  if (l->mood == LULU_MOOD_THINK) {
    uint32_t active = (l->tick_phase / 2) % 3;
    for (int i = 0; i < 3; i++) {
      lv_obj_set_y(l->think_dots[i], (i == (int)active) ? 0 : 4);
    }
    return;
  }

  if (l->mood == LULU_MOOD_MUSIC) {
    uint32_t p = l->tick_phase % 8;
    lv_coord_t y1 = (lv_coord_t)(10 - (int)(p < 5 ? p : 5));
    lv_coord_t y2 = (lv_coord_t)(2 - (int)(p < 5 ? (p / 2) : 2));
    lv_obj_set_y(l->music_n1, y1);
    lv_obj_set_y(l->music_n2, y2);
    return;
  }

}

static void lulu_click_cb(lv_event_t *e) {
  ui_lulu_t *l = (ui_lulu_t *)lv_event_get_user_data(e);
  if (!l || ui_manager_swipe_consumed()) return;

  uint32_t now = lv_tick_get();
  l->tap_times[l->tap_idx] = now;
  l->tap_idx = (l->tap_idx + 1) % 3;
  if (l->tap_count < 3) l->tap_count++;

  int recent = 0;
  for (int i = 0; i < l->tap_count; i++) {
    if ((uint32_t)(now - l->tap_times[i]) <= 3000) recent++;
  }

  bool triple = (recent >= 3);
  if (triple) {
    l->tap_count = 0;
    ui_lulu_set_mood(l, LULU_MOOD_SHY, 3000);
  } else {
    ui_lulu_set_mood(l, LULU_MOOD_SMILE, 2000);
  }

  if (l->tap_cb) {
    l->tap_cb(l, triple, l->tap_user);
  }
}

ui_lulu_t *ui_lulu_create(lv_obj_t *parent) {
  ui_lulu_t *l = (ui_lulu_t *)calloc(1, sizeof(ui_lulu_t));
  if (!l) return NULL;

  l->mood = LULU_MOOD_IDLE;
  l->base_mood = LULU_MOOD_IDLE;
  l->audio_level = 30;
  uint32_t now = lv_tick_get();
  l->next_blink_ms = now + rand_range(2500, 5500);
  l->next_wag_ms = now + rand_range(15000, 35000);

  l->root = lv_obj_create(parent);
  ui_style_reset_box(l->root);
  lv_obj_set_size(l->root, LULU_BASE_W, LULU_BASE_H);
  lv_obj_add_flag(l->root, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(l->root, lulu_click_cb, LV_EVENT_CLICKED, l);

  l->sprite_wrap = lv_obj_create(l->root);
  ui_style_reset_box(l->sprite_wrap);
  lv_obj_set_size(l->sprite_wrap, LULU_BASE_W, LULU_BASE_H);
  lv_obj_set_pos(l->sprite_wrap, 0, 0);
  lv_obj_clear_flag(l->sprite_wrap, LV_OBJ_FLAG_CLICKABLE);

  l->base_img = lv_img_create(l->sprite_wrap);
  lv_img_set_src(l->base_img, &img_lulu_base);
  lv_obj_clear_flag(l->base_img, LV_OBJ_FLAG_CLICKABLE);

  // Resting tail is baked into the base. Wag frames replace just its region.
  l->tail_img = lv_img_create(l->sprite_wrap);
  lv_obj_set_pos(l->tail_img, LULU_TAIL_X, LULU_TAIL_Y);
  lv_obj_clear_flag(l->tail_img, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_flag(l->tail_img, LV_OBJ_FLAG_HIDDEN);

  l->face_img = lv_img_create(l->sprite_wrap);
  lv_obj_set_pos(l->face_img, LULU_FACE_X, LULU_FACE_Y);
  lv_obj_add_flag(l->face_img, LV_OBJ_FLAG_HIDDEN);
  lv_obj_clear_flag(l->face_img, LV_OBJ_FLAG_CLICKABLE);

  const ui_theme_colors_t *th = ui_theme_get(false);
  // 5 wave bars (listen)
  l->wave_grp = lv_obj_create(l->root);
  ui_style_reset_box(l->wave_grp);
  lv_obj_set_size(l->wave_grp, 40, 24);
  lv_obj_set_pos(l->wave_grp, 134, 14);
  lv_obj_clear_flag(l->wave_grp, LV_OBJ_FLAG_CLICKABLE);
  for (int i = 0; i < 5; i++) {
    lv_obj_t *bar = lv_obj_create(l->wave_grp);
    ui_style_reset_box(bar);
    lv_obj_set_size(bar, 5, 10);
    lv_obj_set_pos(bar, i * 8, 12);
    lv_obj_set_style_bg_color(bar, th->primary, 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(bar, 3, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_CLICKABLE);
    l->wave_bars[i] = bar;
  }
  lv_obj_add_flag(l->wave_grp, LV_OBJ_FLAG_HIDDEN);

  // Thinking bouncing "..."
  l->think_grp = lv_obj_create(l->root);
  ui_style_reset_box(l->think_grp);
  lv_obj_set_size(l->think_grp, 32, 16);
  lv_obj_set_pos(l->think_grp, 136, 18);
  lv_obj_clear_flag(l->think_grp, LV_OBJ_FLAG_CLICKABLE);
  for (int i = 0; i < 3; i++) {
    lv_obj_t *d = lv_obj_create(l->think_grp);
    ui_style_reset_box(d);
    lv_obj_set_size(d, 7, 7);
    lv_obj_set_pos(d, i * 11, 4);
    lv_obj_set_style_bg_color(d, th->primary, 0);
    lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
    lv_obj_clear_flag(d, LV_OBJ_FLAG_CLICKABLE);
    l->think_dots[i] = d;
  }
  lv_obj_add_flag(l->think_grp, LV_OBJ_FLAG_HIDDEN);

  // Text badge ("?", "!", "Zzz")
  l->badge_lbl = lv_label_create(l->root);
  lv_label_set_text(l->badge_lbl, "");
  lv_obj_set_style_text_font(l->badge_lbl, &lv_font_montserrat_16, 0);
  lv_obj_clear_flag(l->badge_lbl, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_flag(l->badge_lbl, LV_OBJ_FLAG_HIDDEN);


  // Floating music symbols
  l->music_grp = lv_obj_create(l->root);
  ui_style_reset_box(l->music_grp);
  lv_obj_set_size(l->music_grp, 44, 34);
  lv_obj_set_pos(l->music_grp, 130, 8);
  lv_obj_clear_flag(l->music_grp, LV_OBJ_FLAG_CLICKABLE);
  l->music_n1 = ui_create_icon_label(l->music_grp, LV_SYMBOL_AUDIO, th->primary, false);
  lv_obj_set_pos(l->music_n1, 2, 10);
  l->music_n2 = ui_create_icon_label(l->music_grp, LV_SYMBOL_AUDIO, th->accent, true);
  lv_obj_set_pos(l->music_n2, 24, 2);
  lv_obj_add_flag(l->music_grp, LV_OBJ_FLAG_HIDDEN);

  l->timer = lv_timer_create(lulu_timer_cb, 180, l);
  apply_visuals(l);
  return l;
}

void ui_lulu_destroy(ui_lulu_t *lulu) {
  if (!lulu) return;
  if (lulu->timer) {
    lv_timer_del(lulu->timer);
    lulu->timer = NULL;
  }
  if (lulu->root) {
    lv_obj_del(lulu->root);
    lulu->root = NULL;
  }
  free(lulu);
}

lv_obj_t *ui_lulu_obj(ui_lulu_t *lulu) {
  return lulu ? lulu->root : NULL;
}

void ui_lulu_set_mood(ui_lulu_t *lulu, ui_lulu_mood_t mood, uint32_t auto_revert_ms) {
  if (!lulu) return;
  lulu->mood = mood;
  lulu->blink_step = 0;
  lulu->revert_at_ms = auto_revert_ms > 0 ? (lv_tick_get() + auto_revert_ms) : 0;
  apply_visuals(lulu);
}

void ui_lulu_set_base_mood(ui_lulu_t *lulu, ui_lulu_mood_t mood) {
  if (!lulu) return;
  lulu->base_mood = mood;
  if (lulu->revert_at_ms == 0) {
    lulu->mood = mood;
    apply_visuals(lulu);
  }
}

ui_lulu_mood_t ui_lulu_get_mood(const ui_lulu_t *lulu) {
  return lulu ? lulu->mood : LULU_MOOD_IDLE;
}

void ui_lulu_set_night(ui_lulu_t *lulu, bool night) {
  if (!lulu) return;
  if (lulu->night == night) return;
  lulu->night = night;
  const ui_theme_colors_t *th = ui_theme_get(night);
  for (int i = 0; i < 5; i++) {
    lv_obj_set_style_bg_color(lulu->wave_bars[i], th->primary, 0);
  }
  for (int i = 0; i < 3; i++) {
    lv_obj_set_style_bg_color(lulu->think_dots[i], th->primary, 0);
  }
  lv_obj_set_style_text_color(lulu->music_n1, th->primary, 0);
  lv_obj_set_style_text_color(lulu->music_n2, th->accent, 0);
  apply_visuals(lulu);
}

void ui_lulu_set_audio_level(ui_lulu_t *lulu, int level_0_100) {
  if (!lulu) return;
  if (level_0_100 < 0) level_0_100 = 0;
  if (level_0_100 > 100) level_0_100 = 100;
  lulu->audio_level = level_0_100;
}

void ui_lulu_set_tap_cb(ui_lulu_t *lulu, ui_lulu_tap_cb_t cb, void *user_data) {
  if (!lulu) return;
  lulu->tap_cb = cb;
  lulu->tap_user = user_data;
}
