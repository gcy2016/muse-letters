#include "ui_theme.h"

#include "ui_fonts.h"

static ui_theme_colors_t s_day;
static ui_theme_colors_t s_night;
static bool s_inited = false;

static void init_palettes(void) {
  if (s_inited) return;
  s_inited = true;

  // Day theme: soft blue-white bg, crisp white cards, sky blue primary, peach/coral accent.
  s_day.night = false;
  s_day.bg = lv_color_hex(0xF3F8FF);
  s_day.card = lv_color_hex(0xFFFFFF);
  s_day.card_alt = lv_color_hex(0xE8F1FD);
  s_day.border = lv_color_hex(0xD6E4F7);
  s_day.bar_bg = lv_color_hex(0xEBF3FF);
  s_day.primary = lv_color_hex(0x3B82F6);
  s_day.primary_soft = lv_color_hex(0xDBEAFE);
  s_day.accent = lv_color_hex(0xFF7A85);
  s_day.accent_soft = lv_color_hex(0xFFE4E8);
  s_day.text = lv_color_hex(0x1E293B);
  s_day.text_muted = lv_color_hex(0x64748B);
  s_day.clock = lv_color_hex(0x1E293B);
  s_day.ok = lv_color_hex(0x22C55E);
  s_day.warn = lv_color_hex(0xF59E0B);
  s_day.danger = lv_color_hex(0xEF4444);
  s_day.overlay = lv_color_hex(0x0F172A);

  // Night theme: deep slate bg, card #1D293E, muted blue #60A5FA, readable clock #E2E8F0.
  s_night.night = true;
  s_night.bg = lv_color_hex(0x141C2B);
  s_night.card = lv_color_hex(0x1D293E);
  s_night.card_alt = lv_color_hex(0x25344E);
  s_night.border = lv_color_hex(0x2E405E);
  s_night.bar_bg = lv_color_hex(0x182235);
  s_night.primary = lv_color_hex(0x60A5FA);
  s_night.primary_soft = lv_color_hex(0x1E3A5F);
  s_night.accent = lv_color_hex(0xFB7185);
  s_night.accent_soft = lv_color_hex(0x3F2230);
  s_night.text = lv_color_hex(0xCBD5E1);
  s_night.text_muted = lv_color_hex(0x94A3B8);
  s_night.clock = lv_color_hex(0xE2E8F0);
  s_night.ok = lv_color_hex(0x4ADE80);
  s_night.warn = lv_color_hex(0xFBBF24);
  s_night.danger = lv_color_hex(0xF87171);
  s_night.overlay = lv_color_hex(0x05080F);
}

const ui_theme_colors_t *ui_theme_get(bool night) {
  init_palettes();
  return night ? &s_night : &s_day;
}

void ui_style_reset_box(lv_obj_t *obj) {
  lv_obj_set_style_pad_all(obj, 0, 0);
  lv_obj_set_style_border_width(obj, 0, 0);
  lv_obj_set_style_radius(obj, 0, 0);
  lv_obj_set_style_outline_width(obj, 0, 0);
  lv_obj_set_style_shadow_width(obj, 0, 0);
  lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, 0);
  lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
}

void ui_style_screen(lv_obj_t *obj, const ui_theme_colors_t *c) {
  ui_style_reset_box(obj);
  lv_obj_set_size(obj, 480, 320);
  lv_obj_set_style_bg_color(obj, c->bg, 0);
  lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
  lv_obj_set_style_text_color(obj, c->text, 0);
}

void ui_style_card(lv_obj_t *obj, const ui_theme_colors_t *c, lv_coord_t radius) {
  lv_obj_set_style_bg_color(obj, c->card, 0);
  lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
  lv_obj_set_style_border_color(obj, c->border, 0);
  lv_obj_set_style_border_width(obj, 1, 0);
  lv_obj_set_style_radius(obj, radius, 0);
  lv_obj_set_style_shadow_width(obj, 0, 0);
  lv_obj_set_style_outline_width(obj, 0, 0);
  lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
}

void ui_style_pill_btn(lv_obj_t *obj, lv_color_t bg, lv_color_t fg, lv_coord_t radius) {
  lv_obj_set_style_bg_color(obj, bg, 0);
  lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
  lv_obj_set_style_text_color(obj, fg, 0);
  lv_obj_set_style_border_width(obj, 0, 0);
  lv_obj_set_style_radius(obj, radius, 0);
  lv_obj_set_style_shadow_width(obj, 0, 0);
  lv_obj_set_style_outline_width(obj, 0, 0);
  lv_obj_set_style_opa(obj, LV_OPA_80, LV_STATE_PRESSED);
  lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
}

lv_obj_t *ui_create_icon_label(lv_obj_t *parent, const char *symbol, lv_color_t color, bool small14) {
  lv_obj_t *lbl = lv_label_create(parent);
  lv_label_set_text(lbl, symbol ? symbol : "");
  lv_obj_set_style_text_font(lbl, small14 ? &lv_font_montserrat_14 : &lv_font_montserrat_16, 0);
  lv_obj_set_style_text_color(lbl, color, 0);
  lv_obj_clear_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
  return lbl;
}

lv_obj_t *ui_create_cn_label(lv_obj_t *parent, const char *text, lv_color_t color, bool size20) {
  lv_obj_t *lbl = lv_label_create(parent);
  lv_label_set_text(lbl, text ? text : "");
  lv_obj_set_style_text_font(lbl, size20 ? &font_cn_20 : &font_cn_16, 0);
  lv_obj_set_style_text_color(lbl, color, 0);
  lv_obj_clear_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
  return lbl;
}
