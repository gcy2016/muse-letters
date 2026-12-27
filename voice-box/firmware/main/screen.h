#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "sdkconfig.h"
#ifdef __cplusplus
extern "C" {
#endif
// MSP3526 3.5" IPS ST7796U SPI + FT6336U I2C0 touch (P06 finalized pinout):
// 1:VCC->5V(1-to-4)  2:GND->GND  3:LCD_CS->GPIO10  4:LCD_RST->GPIO8
// 5:LCD_RS(DC)->GPIO9  6:SDI(MOSI)->GPIO11  7:SCK->GPIO12  8:LED(BL)->GPIO17
// 9:SDO(MISO)->NC  10:CTP_SCL->GPIO21  11:CTP_RST->GPIO13
// 12:CTP_SDA->GPIO18  13:CTP_INT->GPIO14(optional)  14:SD_CS->NC
#if defined(CONFIG_VOICE_LCD_ROTATION) && ((CONFIG_VOICE_LCD_ROTATION == 1) || (CONFIG_VOICE_LCD_ROTATION == 3))
#define SCREEN_W 480
#define SCREEN_H 320
#else
#define SCREEN_W 320
#define SCREEN_H 480
#endif

typedef void (*screen_flush_done_cb_t)(void *user_data);

bool screen_init(void);
// Turn backlight on/off or set percentage (0=off, 10..100=gamma-corrected PWM).
void screen_set_brightness(int pct);
int screen_get_brightness(void);
// Called once after the first UI frame is rendered to avoid showing garbage on boot (#257).
void screen_backlight_enable(int pct);

// Fast DMA flush for LVGL (expects big-endian RGB565 when LV_COLOR_16_SWAP=1).
// Calls done_cb(user_data) when pixels have been transmitted.
void screen_flush_area(int x1, int y1, int x2, int y2, const uint16_t *rgb565,
                       screen_flush_done_cb_t done_cb, void *user_data);

// Legacy blocking drawing helpers (kept for fallback/early boot diagnostics).
void screen_fill(uint16_t rgb565);
void screen_rect(int x, int y, int w, int h, uint16_t c);
void screen_text(int x, int y, const char *s, uint16_t fg, uint16_t bg, int scale);
void screen_status(const char *title, const char *line1, const char *line2);

// Advance one sample in the LVGL input callback. True if more are buffered.
bool screen_touch_poll(void);
// Read the current sample already transformed to the current rotation.
bool screen_touch_read(int *x, int *y);
// Read raw FT6336U coordinates (for touch calibration diagnostic screen).
bool screen_touch_read_raw(int *rx, int *ry);
#ifdef __cplusplus
}
#endif
