// Theme palette and reusable style helpers for voice-box UI V1.2 (480x320).
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  bool night;
  lv_color_t bg;
  lv_color_t card;
  lv_color_t card_alt;
  lv_color_t border;
  lv_color_t bar_bg;
  lv_color_t primary;
  lv_color_t primary_soft;
  lv_color_t accent;
  lv_color_t accent_soft;
  lv_color_t text;
  lv_color_t text_muted;
  lv_color_t clock;
  lv_color_t ok;
  lv_color_t warn;
  lv_color_t danger;
  lv_color_t overlay;
} ui_theme_colors_t;

const ui_theme_colors_t *ui_theme_get(bool night);

// Apply clean base styles (no border, no radius, no padding, non-scrollable).
void ui_style_reset_box(lv_obj_t *obj);

// Apply screen background style for the given theme.
void ui_style_screen(lv_obj_t *obj, const ui_theme_colors_t *c);

// Apply rounded card surface style with subtle 1px border.
void ui_style_card(lv_obj_t *obj, const ui_theme_colors_t *c, lv_coord_t radius);

// Apply pill button style (filled primary/accent/alt).
void ui_style_pill_btn(lv_obj_t *obj, lv_color_t bg, lv_color_t fg, lv_coord_t radius);

// Create a standalone icon label using Montserrat 16 (crisp LV_SYMBOL_* rendering).
lv_obj_t *ui_create_icon_label(lv_obj_t *parent, const char *symbol, lv_color_t color, bool small14);

// Create a Chinese text label using font_cn_16 (or font_cn_20 when size20=true).
lv_obj_t *ui_create_cn_label(lv_obj_t *parent, const char *text, lv_color_t color, bool size20);

#ifdef __cplusplus
}
#endif
