#include "screen.h"
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "font5x7.h"

static const char *TAG = "screen";

#define PIN_CS   CONFIG_VOICE_LCD_CS_GPIO
#define PIN_RST  CONFIG_VOICE_LCD_RST_GPIO
#define PIN_DC   CONFIG_VOICE_LCD_DC_GPIO
#define PIN_MOSI CONFIG_VOICE_LCD_MOSI_GPIO
#define PIN_SCK  CONFIG_VOICE_LCD_SCK_GPIO
#define PIN_BL   CONFIG_VOICE_LCD_BL_GPIO
#define PIN_TSCL CONFIG_VOICE_TOUCH_SCL_GPIO
#define PIN_TSDA CONFIG_VOICE_TOUCH_SDA_GPIO
#define PIN_TINT CONFIG_VOICE_TOUCH_INT_GPIO
#define PIN_TRST CONFIG_VOICE_TOUCH_RST_GPIO

#ifndef CONFIG_VOICE_LCD_INIT_SPI_MHZ
#define CONFIG_VOICE_LCD_INIT_SPI_MHZ 8
#endif

#define SCR_CHUNK_LINES 12
#define SCR_BUF_PIXELS  (SCREEN_W * SCR_CHUNK_LINES)

#define BL_LEDC_MODE    LEDC_LOW_SPEED_MODE
#define BL_LEDC_TIMER   LEDC_TIMER_0
#define BL_LEDC_CHANNEL LEDC_CHANNEL_0
#define BL_LEDC_FREQ_HZ 20000
#define BL_LEDC_RES     LEDC_TIMER_10_BIT
#define BL_DUTY_MAX     ((1 << 10) - 1)

static spi_device_handle_t s_spi;
static int s_spi_err_cnt;
static i2c_master_bus_handle_t s_i2c;
static i2c_master_dev_handle_t s_touch;
static SemaphoreHandle_t s_scr_lock;
static DMA_ATTR uint16_t s_tx_buf[SCREEN_W * 2];
static bool s_bl_ready;
static int s_bl_pct = 80;
static bool s_ledc_ok;
static bool s_bl_steady;

static void touch_start(void);

static esp_err_t ft_read(uint8_t reg, uint8_t *data, size_t len) {
  return i2c_master_transmit_receive(s_touch, &reg, 1, data, len, 25);
}

static esp_err_t ft_write_reg(uint8_t reg, uint8_t val) {
  if (s_touch == NULL) return ESP_ERR_INVALID_STATE;
  uint8_t tx[2] = {reg, val};
  return i2c_master_transmit(s_touch, tx, sizeof(tx), 50);
}

static inline uint16_t swap16(uint16_t c) { return (uint16_t)((c << 8) | (c >> 8)); }

static void scr_lock(void) {
  if (s_scr_lock != NULL) xSemaphoreTake(s_scr_lock, portMAX_DELAY);
}

static void scr_unlock(void) {
  if (s_scr_lock != NULL) xSemaphoreGive(s_scr_lock);
}

static void spi_tx(spi_transaction_t *t, const char *op) {
  esp_err_t err = spi_device_polling_transmit(s_spi, t);
  if (err != ESP_OK) {
    s_spi_err_cnt++;
    ESP_LOGE(TAG, "spi tx fail (%s): %s", op, esp_err_to_name(err));
  }
}

static void cmd(uint8_t c) {
  gpio_set_level(PIN_DC, 0);
  spi_transaction_t t = {
      .flags = SPI_TRANS_USE_TXDATA,
      .length = 8,
      .tx_data = {c, 0, 0, 0},
  };
  spi_tx(&t, "cmd");
}

static void dat(const uint8_t *d, int n) {
  if (!n || !d) return;
  gpio_set_level(PIN_DC, 1);
  if (n <= 4) {
    spi_transaction_t t = {
        .flags = SPI_TRANS_USE_TXDATA,
        .length = (size_t)n * 8,
    };
    memcpy(t.tx_data, d, (size_t)n);
    spi_tx(&t, "dat4");
  } else {
    spi_transaction_t t = {
        .length = (size_t)n * 8,
        .tx_buffer = d,
    };
    spi_tx(&t, "dat");
  }
}

static void dat1(uint8_t d) { dat(&d, 1); }

static void window(int x, int y, int w, int h) {
  uint8_t b[4];
  cmd(0x2A);
  b[0] = (uint8_t)(x >> 8);
  b[1] = (uint8_t)x;
  b[2] = (uint8_t)((x + w - 1) >> 8);
  b[3] = (uint8_t)(x + w - 1);
  dat(b, 4);
  cmd(0x2B);
  b[0] = (uint8_t)(y >> 8);
  b[1] = (uint8_t)y;
  b[2] = (uint8_t)((y + h - 1) >> 8);
  b[3] = (uint8_t)(y + h - 1);
  dat(b, 4);
  cmd(0x2C);
}

static void backlight_init(void) {
  ledc_timer_config_t tcfg = {
      .speed_mode = BL_LEDC_MODE,
      .timer_num = BL_LEDC_TIMER,
      .duty_resolution = BL_LEDC_RES,
      .freq_hz = BL_LEDC_FREQ_HZ,
      .clk_cfg = LEDC_AUTO_CLK,
  };
  if (ledc_timer_config(&tcfg) != ESP_OK) {
    ESP_LOGW(TAG, "ledc timer init failed; falling back to GPIO backlight");
    return;
  }
  ledc_channel_config_t ccfg = {
      .gpio_num = PIN_BL,
      .speed_mode = BL_LEDC_MODE,
      .channel = BL_LEDC_CHANNEL,
      .intr_type = LEDC_INTR_DISABLE,
      .timer_sel = BL_LEDC_TIMER,
      .duty = 0,
      .hpoint = 0,
  };
  if (ledc_channel_config(&ccfg) != ESP_OK) {
    ESP_LOGW(TAG, "ledc channel init failed; falling back to GPIO backlight");
    return;
  }
  // GPIO17 runs alongside touch SDA on this harness. Use the weakest drive.
  gpio_set_drive_capability(PIN_BL, GPIO_DRIVE_CAP_0);
  s_ledc_ok = true;
}

static uint32_t pct_to_duty(int pct) {
  if (pct <= 0) return 0;
  if (pct > 100) pct = 100;
  // Gamma 2.2 mapping with minimum readable floor (~2.5% duty at 10%).
  float norm = (float)pct / 100.0f;
  float curved = powf(norm, 2.2f);
  uint32_t duty = (uint32_t)(curved * (float)(BL_DUTY_MAX - 24) + 24.0f);
  if (duty > BL_DUTY_MAX) duty = BL_DUTY_MAX;
  return duty;
}

// Serialize the UI slider and touch recovery. 100% must be DC, since even a
// duty of 1023/1024 still toggles the LED line.
static void backlight_apply(int pct) {
  if (s_ledc_ok) {
    if (pct == 0 || pct == 100 || s_bl_steady) {
      ledc_stop(BL_LEDC_MODE, BL_LEDC_CHANNEL, pct > 0);
    } else {
      ledc_set_duty(BL_LEDC_MODE, BL_LEDC_CHANNEL, pct_to_duty(pct));
      ledc_update_duty(BL_LEDC_MODE, BL_LEDC_CHANNEL);
    }
  } else {
    gpio_set_level(PIN_BL, pct > 0 ? 1 : 0);
  }
}

static void backlight_set(int pct, bool enable) {
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  scr_lock();
  if (enable) s_bl_ready = true;
  if (pct != s_bl_pct) s_bl_steady = false;
  s_bl_pct = pct;
  if (s_bl_ready) backlight_apply(pct);
  scr_unlock();
}

void screen_set_brightness(int pct) { backlight_set(pct, false); }

int screen_get_brightness(void) {
  scr_lock();
  int pct = s_bl_steady && s_bl_pct > 0 ? 100 : s_bl_pct;
  scr_unlock();
  return pct;
}

void screen_backlight_enable(int pct) {
  backlight_set(pct, true);
  ESP_LOGI(TAG, "backlight enabled at %d%% (PWM timer %d Hz)", s_bl_pct,
           s_ledc_ok ? BL_LEDC_FREQ_HZ : 0);
}

static void rect_locked(int x, int y, int w, int h, uint16_t c) {
  if (s_spi == NULL) return;
  if (x < 0) { w += x; x = 0; }
  if (y < 0) { h += y; y = 0; }
  if (x + w > SCREEN_W) w = SCREEN_W - x;
  if (y + h > SCREEN_H) h = SCREEN_H - y;
  if (w <= 0 || h <= 0) return;

  const int buf_px = (int)(sizeof(s_tx_buf) / sizeof(s_tx_buf[0]));
  window(x, y, w, h);
  uint16_t be = swap16(c);
  int max_rows = buf_px / w;
  if (max_rows < 1) max_rows = 1;
  if (max_rows > h) max_rows = h;
  int fill_px = max_rows * w;
  for (int i = 0; i < fill_px; i++) s_tx_buf[i] = be;

  gpio_set_level(PIN_DC, 1);
  int remain = h;
  while (remain > 0) {
    int rows = remain > max_rows ? max_rows : remain;
    spi_transaction_t t = {
        .length = (size_t)rows * (size_t)w * 16,
        .tx_buffer = s_tx_buf,
    };
    spi_tx(&t, "rect");
    remain -= rows;
  }
}

static void text_locked(int x, int y, const char *s, uint16_t fg, uint16_t bg,
                        int scale) {
  if (s_spi == NULL || s == NULL) return;
  if (scale < 1) scale = 1;
  uint16_t fg_be = swap16(fg);
  uint16_t bg_be = swap16(bg);
  int gw = 6 * scale;
  int gh = 7 * scale;
  const int buf_px = (int)(sizeof(s_tx_buf) / sizeof(s_tx_buf[0]));

  for (const char *p = s; *p; p++, x += gw) {
    if (x >= SCREEN_W) break;
    if (x + gw <= 0 || y >= SCREEN_H || y + gh <= 0) continue;
    char ch = *p;
    if (ch < 32 || ch > 126) ch = '?';
    const uint8_t *g = font5x7[ch - 32];

    if (gw * gh <= buf_px && x >= 0 && y >= 0 &&
        x + gw <= SCREEN_W && y + gh <= SCREEN_H) {
      for (int row = 0; row < 7; row++) {
        for (int sy = 0; sy < scale; sy++) {
          uint16_t *dst = s_tx_buf + (row * scale + sy) * gw;
          for (int col = 0; col < 5; col++) {
            uint16_t px = ((g[col] >> row) & 1) ? fg_be : bg_be;
            for (int sx = 0; sx < scale; sx++) *dst++ = px;
          }
          for (int sx = 0; sx < scale; sx++) *dst++ = bg_be;
        }
      }
      window(x, y, gw, gh);
      gpio_set_level(PIN_DC, 1);
      spi_transaction_t t = {
          .length = (size_t)gw * (size_t)gh * 16,
          .tx_buffer = s_tx_buf,
      };
      spi_tx(&t, "text");
    } else {
      for (int col = 0; col < 5; col++) {
        for (int row = 0; row < 7; row++) {
          uint16_t c = ((g[col] >> row) & 1) ? fg : bg;
          rect_locked(x + col * scale, y + row * scale, scale, scale, c);
        }
      }
      rect_locked(x + 5 * scale, y, scale, 7 * scale, bg);
    }
  }
}

bool screen_init(void) {
  if (s_scr_lock == NULL) {
    s_scr_lock = xSemaphoreCreateMutex();
  }

  // #257 hardening: preset output levels BEFORE gpio_config to prevent CS/DC glitches.
  gpio_set_level(PIN_BL, 0);
  gpio_set_level(PIN_CS, 1);
  gpio_set_level(PIN_DC, 1);
  gpio_set_level(PIN_RST, 1);
#if PIN_TRST >= 0
  gpio_set_level(PIN_TRST, 1);
#endif

  uint64_t out_mask = (1ULL << PIN_CS) | (1ULL << PIN_RST) |
                      (1ULL << PIN_DC) | (1ULL << PIN_BL);
#if PIN_TRST >= 0
  out_mask |= (1ULL << PIN_TRST);
#endif
  gpio_config_t io = {.pin_bit_mask = out_mask, .mode = GPIO_MODE_OUTPUT};
  gpio_config(&io);
  backlight_init();

  // #257 hardening: wait for external 5V->3.3V LCD rail to settle on cold power-on.
  if (esp_reset_reason() == ESP_RST_POWERON) {
    ESP_LOGI(TAG, "cold power-on detected; waiting 200ms for LCD rail");
    vTaskDelay(pdMS_TO_TICKS(200));
  }

#if PIN_TRST >= 0
  gpio_set_level(PIN_TRST, 0);
  vTaskDelay(pdMS_TO_TICKS(15));
  gpio_set_level(PIN_TRST, 1);
  vTaskDelay(pdMS_TO_TICKS(20));
#endif

  spi_bus_config_t bus = {
      .mosi_io_num = PIN_MOSI,
      .miso_io_num = -1,
      .sclk_io_num = PIN_SCK,
      .quadwp_io_num = -1,
      .quadhd_io_num = -1,
      .max_transfer_sz = SCR_BUF_PIXELS * sizeof(uint16_t),
  };
  if (spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) {
    ESP_LOGE(TAG, "spi bus fail");
    return false;
  }

  // Single SPI device on PIN_CS: avoids ESP-IDF overriding GPIO10 output signal
  // when two devices share the same physical CS pin (root cause of 1.4.0 blue screen).
  spi_device_interface_config_t dev_cfg = {
      .clock_speed_hz = CONFIG_VOICE_LCD_SPI_MHZ * 1000 * 1000,
      .mode = 0,
      .spics_io_num = PIN_CS,
      .cs_ena_pretrans = 2,
      .cs_ena_posttrans = 2,
      .queue_size = 6,
  };
  s_spi_err_cnt = 0;
  if (spi_bus_add_device(SPI2_HOST, &dev_cfg, &s_spi) != ESP_OK) {
    s_spi = NULL;
    ESP_LOGE(TAG, "spi dev fail");
    return false;
  }

  // #257 hardening: clean H->L->H hardware reset pulse after SPI bus is ready.
  gpio_set_level(PIN_RST, 1);
  vTaskDelay(pdMS_TO_TICKS(10));
  gpio_set_level(PIN_RST, 0);
  vTaskDelay(pdMS_TO_TICKS(30));
  gpio_set_level(PIN_RST, 1);
  vTaskDelay(pdMS_TO_TICKS(150));

  scr_lock();
  cmd(0x01); vTaskDelay(pdMS_TO_TICKS(150));  // SWRESET
  cmd(0x11); vTaskDelay(pdMS_TO_TICKS(150));  // SLPOUT

  cmd(0xF0); dat1(0xC3);
  cmd(0xF0); dat1(0x96);

#if CONFIG_VOICE_LCD_ROTATION == 0
  cmd(0x36); dat1(0x48);
#elif CONFIG_VOICE_LCD_ROTATION == 1
  cmd(0x36); dat1(0x28);  // Landscape 480x320 (MV | BGR)
#elif CONFIG_VOICE_LCD_ROTATION == 2
  cmd(0x36); dat1(0x88);
#else
  cmd(0x36); dat1(0xE8);
#endif
  cmd(0x3A); dat1(0x55);  // RGB565

  cmd(0xB4); dat1(0x01);
  cmd(0xB6); { static const uint8_t d[] = {0x80, 0x02, 0x3B}; dat(d, sizeof(d)); }
  cmd(0xE8); { static const uint8_t d[] = {0x40, 0x8A, 0x00, 0x00, 0x29, 0x19, 0xA5, 0x33}; dat(d, sizeof(d)); }
  cmd(0xC1); dat1(0x06);
  cmd(0xC2); dat1(0xA7);
  cmd(0xC5); dat1(0x18);
  vTaskDelay(pdMS_TO_TICKS(120));

  cmd(0xE0); { static const uint8_t d[] = {0xF0, 0x09, 0x0B, 0x06, 0x04, 0x15, 0x2F, 0x54, 0x42, 0x3C, 0x17, 0x14, 0x18, 0x1B}; dat(d, sizeof(d)); }
  cmd(0xE1); { static const uint8_t d[] = {0xE0, 0x09, 0x0B, 0x06, 0x04, 0x03, 0x2B, 0x43, 0x42, 0x3B, 0x16, 0x14, 0x17, 0x1B}; dat(d, sizeof(d)); }
  vTaskDelay(pdMS_TO_TICKS(120));

  cmd(0xF0); dat1(0x3C);
  cmd(0xF0); dat1(0x69);
  cmd(0x21);  // INVON (IPS)
  vTaskDelay(pdMS_TO_TICKS(120));
  cmd(0x29); vTaskDelay(pdMS_TO_TICKS(20));  // DISPON

  // Clear GRAM while backlight stays OFF (screen_backlight_enable turns it on after first frame).
  rect_locked(0, 0, SCREEN_W, SCREEN_H, 0x0000);
  scr_unlock();

  // FT6336U capacitive touch on dedicated I2C_NUM_0 (addr 0x38).
  i2c_master_bus_config_t bc = {
      .i2c_port = I2C_NUM_0,
      .sda_io_num = PIN_TSDA,
      .scl_io_num = PIN_TSCL,
      .clk_source = I2C_CLK_SRC_DEFAULT,
      .glitch_ignore_cnt = 7,
      .flags = {.enable_internal_pullup = true},
  };
  if (i2c_new_master_bus(&bc, &s_i2c) == ESP_OK) {
    i2c_device_config_t dc = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = 0x38,
        .scl_speed_hz = 50000,
    };
    if (i2c_master_bus_add_device(s_i2c, &dc, &s_touch) != ESP_OK) {
      ESP_LOGW(TAG, "touch add fail");
    }
  } else {
    ESP_LOGW(TAG, "i2c0 touch bus fail");
  }
#if PIN_TINT >= 0
  gpio_config_t ti = {
      .pin_bit_mask = (1ULL << PIN_TINT),
      .mode = GPIO_MODE_INPUT,
      .pull_up_en = GPIO_PULLUP_ENABLE,
  };
  gpio_config(&ti);
#endif

  if (s_i2c != NULL && s_touch != NULL) {
    int tint_lvl = (PIN_TINT >= 0) ? gpio_get_level(PIN_TINT) : -1;
    esp_err_t pr = i2c_master_probe(s_i2c, 0x38, 50);
    if (pr == ESP_OK) {
      ESP_LOGI(TAG, "touch I2C0 addr=0x38 tint=%d (polling)", tint_lvl);
    } else {
      int found = 0;
      char addrs[96] = {0};
      int off = 0;
      for (uint16_t a = 0x08; a <= 0x77; a++) {
        if (i2c_master_probe(s_i2c, a, 15) == ESP_OK) {
          found++;
          if (off < (int)sizeof(addrs) - 6) {
            off += snprintf(addrs + off, sizeof(addrs) - (size_t)off, "0x%02X ", a);
          }
        }
      }
      ESP_LOGW(TAG, "FT6336U NACK at 0x38 (%s); i2c0 scan found=%d [%s] sda=%d scl=%d rst_gpio=%d tint=%d",
               esp_err_to_name(pr), found, found ? addrs : "none",
               gpio_get_level(PIN_TSDA), gpio_get_level(PIN_TSCL),
               PIN_TRST, tint_lvl);
    }
    touch_start();
  }

  ESP_LOGI(TAG, "ST7796U ready %dx%d (rot=%d, %dMHz single SPI, err=%d, BL deferred)",
           SCREEN_W, SCREEN_H, CONFIG_VOICE_LCD_ROTATION,
           CONFIG_VOICE_LCD_SPI_MHZ, s_spi_err_cnt);
  return true;
}

void screen_flush_area(int x1, int y1, int x2, int y2, const uint16_t *rgb565,
                       screen_flush_done_cb_t done_cb, void *user_data) {
  if (s_spi == NULL || rgb565 == NULL) {
    if (done_cb) done_cb(user_data);
    return;
  }
  int w = x2 - x1 + 1;
  int h = y2 - y1 + 1;
  if (w <= 0 || h <= 0) {
    if (done_cb) done_cb(user_data);
    return;
  }
  size_t total_px = (size_t)w * (size_t)h;
  scr_lock();
  window(x1, y1, w, h);
  gpio_set_level(PIN_DC, 1);

  size_t sent_px = 0;
  while (sent_px < total_px) {
    size_t chunk_px = total_px - sent_px;
    if (chunk_px > SCR_BUF_PIXELS) chunk_px = SCR_BUF_PIXELS;
    spi_transaction_t t = {
        .length = chunk_px * 16,
        .tx_buffer = rgb565 + sent_px,
    };
    spi_tx(&t, "flush");
    sent_px += chunk_px;
  }
  scr_unlock();
  if (done_cb) done_cb(user_data);
}

void screen_fill(uint16_t c) {
  if (s_spi == NULL) return;
  scr_lock();
  rect_locked(0, 0, SCREEN_W, SCREEN_H, c);
  scr_unlock();
}

void screen_rect(int x, int y, int w, int h, uint16_t c) {
  if (s_spi == NULL) return;
  scr_lock();
  rect_locked(x, y, w, h, c);
  scr_unlock();
}

void screen_text(int x, int y, const char *s, uint16_t fg, uint16_t bg,
                 int scale) {
  if (s_spi == NULL || s == NULL) return;
  scr_lock();
  text_locked(x, y, s, fg, bg, scale);
  scr_unlock();
}

void screen_status(const char *title, const char *l1, const char *l2) {
  if (s_spi == NULL) return;
  scr_lock();
  rect_locked(0, 0, SCREEN_W, SCREEN_H, 0x0841);
  rect_locked(0, 0, SCREEN_W, 64, 0x1B3A);
  text_locked(16, 20, title ? title : "", 0xFFFF, 0x1B3A, 3);
  if (l1) text_locked(16, 96, l1, 0xFFFF, 0x0841, 2);
  if (l2) text_locked(16, 128, l2, 0xBDF7, 0x0841, 2);
  scr_unlock();
}

// The controller can ACK every transaction yet return only zeroes. Check its
// identity independently of TD_STATUS (zero is also a perfectly valid idle).
#define FT_CHIP_ID 0x64
#define FT_HEALTH_US 500000
#define FT_POLL_MS 8

typedef struct {
  int16_t x, y;
} touch_point_t;

static const touch_point_t released = {-1, -1};
static QueueHandle_t s_points;
static touch_point_t s_current = {-1, -1};  // LVGL task only

// Only probe the bus at boot. After a failed read, IDF 5.3.6's probe
// path can run the RX ISR with no destination. Use a normal ID read.
static esp_err_t ft_check_chip(void) {
  uint8_t id = 0;
  esp_err_t err = ft_read(0xA3, &id, 1);
  if (err != ESP_OK) return err;
  return id == FT_CHIP_ID ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

static bool ft_configure(void) {
  if (ft_check_chip() != ESP_OK) return false;
  uint8_t vid = 0, ctrl = 0xff;
  if (ft_read(0xA8, &vid, 1) != ESP_OK || vid == 0 || vid == 0xff) return false;
  // Keep active between taps. A failed write need not disable usable input.
  if (ft_write_reg(0x86, 0) != ESP_OK || ft_read(0x86, &ctrl, 1) != ESP_OK || ctrl != 0) {
    ESP_LOGW(TAG, "FT6336U active mode not confirmed");
  }
  ESP_LOGI(TAG, "FT6336U ready chip=0x%02X vendor=0x%02X ctrl=%d", FT_CHIP_ID, vid, ctrl);
  return true;
}

static bool ft_reset(void) {
  i2c_master_bus_reset(s_i2c);
#if PIN_TRST >= 0
  gpio_set_level(PIN_TRST, 0);
  vTaskDelay(pdMS_TO_TICKS(35));
  gpio_set_level(PIN_TRST, 1);
#endif
  vTaskDelay(pdMS_TO_TICKS(500));
  return ft_configure();
}

static void backlight_hold_steady(void) {
  scr_lock();
  if (s_bl_ready && s_ledc_ok && !s_bl_steady && s_bl_pct > 0 && s_bl_pct < 100) {
    s_bl_steady = true;
    backlight_apply(s_bl_pct);
    ESP_LOGW(TAG, "touch unstable: hold backlight high until brightness changes");
  }
  scr_unlock();
}

// Read status and the first contact in one transaction. Never clamp a corrupt
// (4095,4095) report into a click on the button in the corner.
static bool ft_sample(touch_point_t *point) {
  uint8_t buf[7];
  if (ft_read(0, buf, sizeof(buf)) != ESP_OK) return false;
  unsigned count = buf[2] & 0x0f;
  if (count == 0) {
    *point = released;
    return true;
  }
  int x = ((buf[3] & 0x0f) << 8) | buf[4];
  int y = ((buf[5] & 0x0f) << 8) | buf[6];
  unsigned event = buf[3] >> 6;
  if (count > 2 || (event != 0 && event != 2) || x >= 320 || y >= 480) return false;
  *point = (touch_point_t){x, y};
  return true;
}

// Keep polling while LVGL is busy flushing SPI. Queue changes, not identical
// samples from a long press. Reserve space for a release during a fast swipe.
static void ft_publish(touch_point_t p) {
  static touch_point_t last = {-1, -1};
  if (last.x == p.x && last.y == p.y) return;
  if (p.x >= 0 && uxQueueSpacesAvailable(s_points) <= 1) return;
  if (xQueueSend(s_points, &p, 0) == pdTRUE) last = p;
}

static void touch_task(void *arg) {
  (void)arg;
  bool ready = ft_configure();
  bool seen = ready;
  unsigned errors = 0, bad_ids = 0, samples = 0, dropped = 0;
  int64_t next_check = esp_timer_get_time() + FT_HEALTH_US;
  int64_t last_fault = 0, next_reset = 0;
  for (;;) {
    int64_t now = esp_timer_get_time();
    if (ready && now >= next_check) {
      bad_ids = ft_check_chip() == ESP_OK ? 0 : bad_ids + 1;
      next_check = now + FT_HEALTH_US;
    }
    if (ready && (errors >= 5 || bad_ids >= 2)) {
      // A short NACK burst can end before the next GUI refresh. Try the
      // bus first, without releasing a held finger or resetting the panel.
      i2c_master_bus_reset(s_i2c);
      touch_point_t retry;
      esp_err_t id_status = ft_check_chip();
      if (id_status == ESP_OK && ft_sample(&retry)) {
        ft_publish(retry);
        errors = bad_ids = 0;
        next_check = now + FT_HEALTH_US;
        vTaskDelay(pdMS_TO_TICKS(FT_POLL_MS));
        continue;
      }
      ft_publish(released);
      ESP_LOGW(TAG, "touch lost: errors=%u bad_id=%u id_read=%s sda=%d scl=%d",
               errors, bad_ids, esp_err_to_name(id_status), gpio_get_level(PIN_TSDA),
               gpio_get_level(PIN_TSCL));
      if (id_status == ESP_ERR_INVALID_RESPONSE && last_fault && now - last_fault < 30000000) {
        backlight_hold_steady();
      }
      last_fault = now;
      ready = false;
      // Allow a loose connection to recover without holding RESET low.
      next_reset = (id_status == ESP_ERR_INVALID_RESPONSE) ? now : now + 250000;
    }
    if (!ready) {
      // Poll for reconnection even during reset backoff. A transient outage
      // should not leave the next tap waiting for a multi-second sleep.
      if (now >= next_reset) {
        ready = ft_reset();
        next_reset = esp_timer_get_time() + 2500000;
        if (!ready) {
          esp_err_t id_status = ft_check_chip();
          ESP_LOGW(TAG, "touch offline: id_read=%s sda=%d scl=%d",
                   esp_err_to_name(id_status), gpio_get_level(PIN_TSDA), gpio_get_level(PIN_TSCL));
          if (seen && id_status == ESP_ERR_INVALID_RESPONSE) backlight_hold_steady();
        }
      } else {
        vTaskDelay(pdMS_TO_TICKS(50));
        ready = ft_configure();
      }
      if (ready) seen = true;
      errors = bad_ids = 0;
      next_check = esp_timer_get_time() + FT_HEALTH_US;
      continue;
    }
    touch_point_t p;
    if (ft_sample(&p)) {
      ft_publish(p);
      errors = 0;
    } else {
      ++errors;
      ++dropped;
    }
    if (++samples == 1000) {
      ESP_LOGI(TAG, "touch first 1000 polls: dropped=%u", dropped);
    }
    vTaskDelay(pdMS_TO_TICKS(FT_POLL_MS));
  }
}

static void touch_start(void) {
  s_points = xQueueCreate(16, sizeof(touch_point_t));
  // Keep I2C receive buffers in internal RAM on the bus ISR's core.
  if (!s_points || xTaskCreatePinnedToCore(touch_task, "ft6336", 4096, NULL, 4, NULL,
                                           xPortGetCoreID()) != pdPASS) {
    if (s_points) vQueueDelete(s_points);
    s_points = NULL;
    ESP_LOGW(TAG, "touch task allocation failed, using direct polling");
  }
}

// Only the LVGL input callback advances the queue. The calibration page
// reads both raw and mapped coordinates from this exact same sample.
bool screen_touch_poll(void) {
  if (!s_points) {
    if (!s_touch || !ft_sample(&s_current)) s_current = released;
    return false;
  }
  if (xQueueReceive(s_points, &s_current, 0) != pdTRUE) return false;
  return uxQueueMessagesWaiting(s_points) != 0;
}

bool screen_touch_read_raw(int *rx, int *ry) {
  if (!rx || !ry || s_current.x < 0) return false;
  *rx = s_current.x;
  *ry = s_current.y;
  return true;
}

bool screen_touch_read(int *x, int *y) {
  if (x == NULL || y == NULL) return false;
  int raw_x = 0, raw_y = 0;
  if (!screen_touch_read_raw(&raw_x, &raw_y)) return false;
#if CONFIG_VOICE_LCD_ROTATION == 1
  *x = raw_y;
  *y = 320 - 1 - raw_x;
#elif CONFIG_VOICE_LCD_ROTATION == 2
  *x = 320 - 1 - raw_x;
  *y = 480 - 1 - raw_y;
#elif CONFIG_VOICE_LCD_ROTATION == 3
  *x = 480 - 1 - raw_y;
  *y = raw_x;
#else
  *x = raw_x;
  *y = raw_y;
#endif
  if (*x < 0) *x = 0;
  if (*x >= SCREEN_W) *x = SCREEN_W - 1;
  if (*y < 0) *y = 0;
  if (*y >= SCREEN_H) *y = SCREEN_H - 1;
  return true;
}
