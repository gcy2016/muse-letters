#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
// ST7796U 3.5" IPS 320x480 SPI + FT6336U I2C touch. Wiring (Dupont, no solder):
// VCC->5V  GND->GND  CS->GPIO10  RESET->GPIO8  DC/RS->GPIO9
// SDI(MOSI)->GPIO11  SCK->GPIO12  LED/BL->GPIO17  SDO(MISO)->not connected
// Touch: T_SCL->GPIO21  T_SDA->GPIO18  T_INT->GPIO14  T_RST->GPIO13
#define SCREEN_W 320
#define SCREEN_H 480
bool screen_init(void);
void screen_fill(uint16_t rgb565);
void screen_rect(int x,int y,int w,int h,uint16_t c);
void screen_text(int x,int y,const char *s,uint16_t fg,uint16_t bg,int scale);
void screen_status(const char *title,const char *line1,const char *line2);
bool screen_touch_read(int *x,int *y); // true if touched
#ifdef __cplusplus
}
#endif
