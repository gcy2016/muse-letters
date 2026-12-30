// I2S/I2C audio HAL for ES7210 dual-mic (or legacy INMP441) on I2S0 RX
// and PCM5102A DAC / MAX98357A amp on I2S1 TX.
#include "audio_hal.h"

#include <math.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "audio_hal";

static i2s_chan_handle_t s_rx_chan;
static i2s_chan_handle_t s_tx_chan;
static SemaphoreHandle_t s_spk_mutex;
#if CONFIG_VOICE_MIC_ES7210
static i2c_master_bus_handle_t s_mic_i2c_bus;
static i2c_master_dev_handle_t s_es7210_dev;
#endif
static uint32_t s_spk_rate = 16000;
static uint8_t s_spk_channels = 1;
static bool s_tx_enabled;
#if CONFIG_VOICE_SPK_FIXED_44100_STEREO
#define AUDIO_SPK_HW_RATE 44100U
static uint32_t s_rs_phase = 0;  // 16.16 fixed-point position in current chunk
static bool s_rs_has_prev = false;
static int16_t s_rs_prev_l = 0;
static int16_t s_rs_prev_r = 0;
#endif
static volatile int s_vol_pct = CONFIG_VOICE_SPK_VOLUME_PCT;
static volatile bool s_mic_muted = false;
static volatile bool s_prompt_tone_en = true;
static volatile bool s_msg_tone_en = true;
static volatile bool s_bt_tx_en = true;
static bool s_bt_tx_gpio_ready = false;
static volatile bool s_bt_pair_pulsing = false;
#if CONFIG_VOICE_MIC_ES7210
static bool s_es7210_ready = false;
static SemaphoreHandle_t s_es7210_mutex;
#endif
static audio_diag_t s_diag = {
    .mic_init_err = ESP_ERR_INVALID_STATE,
    .spk_init_err = ESP_ERR_INVALID_STATE,
};

#if CONFIG_VOICE_MIC_ES7210
// ES7210 register addresses (Everest Semiconductor ES7210 datasheet / Espressif esp_codec_dev).
#define ES7210_REG00_RESET         0x00
#define ES7210_REG01_CLOCK_OFF     0x01
#define ES7210_REG02_MAINCLK       0x02
#define ES7210_REG06_POWER_DOWN    0x06
#define ES7210_REG07_OSR           0x07
#define ES7210_REG08_MODE_CONFIG   0x08
#define ES7210_REG09_TIME_CTRL0    0x09
#define ES7210_REG0A_TIME_CTRL1    0x0A
#define ES7210_REG11_SDP_IF1       0x11
#define ES7210_REG12_SDP_IF2       0x12
#define ES7210_REG14_ADC34_MUTE    0x14
#define ES7210_REG15_ADC12_MUTE    0x15
#define ES7210_REG20_ADC34_HPF2    0x20
#define ES7210_REG21_ADC34_HPF1    0x21
#define ES7210_REG22_ADC12_HPF1    0x22
#define ES7210_REG23_ADC12_HPF2    0x23
#define ES7210_REG40_ANALOG        0x40
#define ES7210_REG41_MIC12_BIAS    0x41
#define ES7210_REG42_MIC34_BIAS    0x42
#define ES7210_REG43_MIC1_GAIN     0x43
#define ES7210_REG44_MIC2_GAIN     0x44
#define ES7210_REG45_MIC3_GAIN     0x45
#define ES7210_REG46_MIC4_GAIN     0x46
#define ES7210_REG47_MIC1_POWER    0x47
#define ES7210_REG48_MIC2_POWER    0x48
#define ES7210_REG49_MIC3_POWER    0x49
#define ES7210_REG4A_MIC4_POWER    0x4A
#define ES7210_REG4B_MIC12_POWER   0x4B
#define ES7210_REG4C_MIC34_POWER   0x4C

static uint8_t es7210_gain_code_from_db(int db) {
  if (db <= 0) return 0x00;
  if (db < 33) return (uint8_t)(db / 3);  // 0..30 dB in 3 dB steps (0x00..0x0A)
  if (db < 34) return 0x0B;               // 33 dB
  if (db < 36) return 0x0C;               // 34.5 dB
  if (db < 37) return 0x0D;               // 36 dB
  return 0x0E;                            // 37.5 dB
}

static esp_err_t es7210_write_reg(uint8_t reg, uint8_t val) {
  uint8_t buf[2] = {reg, val};
  return i2c_master_transmit(s_es7210_dev, buf, sizeof(buf), 100);
}

static esp_err_t es7210_read_reg(uint8_t reg, uint8_t *out) {
  return i2c_master_transmit_receive(s_es7210_dev, &reg, 1, out, 1, 100);
}

static esp_err_t es7210_update_bits(uint8_t reg, uint8_t mask, uint8_t val) {
  uint8_t cur = 0;
  esp_err_t err = es7210_read_reg(reg, &cur);
  if (err != ESP_OK) return err;
  uint8_t next = (uint8_t)((cur & (~mask)) | (val & mask));
  return es7210_write_reg(reg, next);
}

static esp_err_t es7210_init_codec(void) {
  // Dedicated I2C_NUM_1 (100 kHz) isolated from touchscreen I2C_NUM_0.
  i2c_master_bus_config_t bus_cfg = {
      .i2c_port = I2C_NUM_1,
      .sda_io_num = CONFIG_VOICE_MIC_I2C_SDA_GPIO,
      .scl_io_num = CONFIG_VOICE_MIC_I2C_SCL_GPIO,
      .clk_source = I2C_CLK_SRC_DEFAULT,
      .glitch_ignore_cnt = 7,
      .flags = {.enable_internal_pullup = true},
  };
  ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &s_mic_i2c_bus), TAG,
                      "es7210 i2c1 bus init");

  i2c_device_config_t dev_cfg = {
      .dev_addr_length = I2C_ADDR_BIT_LEN_7,
      .device_address = CONFIG_VOICE_MIC_ES7210_I2C_ADDR,
      .scl_speed_hz = 100000,
  };
  ESP_RETURN_ON_ERROR(
      i2c_master_bus_add_device(s_mic_i2c_bus, &dev_cfg, &s_es7210_dev), TAG,
      "es7210 i2c1 add dev");

  const uint8_t gain = es7210_gain_code_from_db(CONFIG_VOICE_MIC_ES7210_GAIN_DB);
  esp_err_t err = ESP_OK;

  // Soft reset and baseline clock/HPF setup (matching Espressif es7210.c).
  err |= es7210_write_reg(ES7210_REG00_RESET, 0xFF);
  vTaskDelay(pdMS_TO_TICKS(10));
  err |= es7210_write_reg(ES7210_REG00_RESET, 0x41);
  err |= es7210_write_reg(ES7210_REG01_CLOCK_OFF, 0x3F);
  err |= es7210_write_reg(ES7210_REG09_TIME_CTRL0, 0x30);
  err |= es7210_write_reg(ES7210_REG0A_TIME_CTRL1, 0x30);
  err |= es7210_write_reg(ES7210_REG23_ADC12_HPF2, 0x2A);
  err |= es7210_write_reg(ES7210_REG22_ADC12_HPF1, 0x0A);
  err |= es7210_write_reg(ES7210_REG20_ADC34_HPF2, 0x0A);
  err |= es7210_write_reg(ES7210_REG21_ADC34_HPF1, 0x2A);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "ES7210 I2C1 NACK at addr 0x%02x (SDA=%d SCL=%d); check <=5cm wiring",
             CONFIG_VOICE_MIC_ES7210_I2C_ADDR, CONFIG_VOICE_MIC_I2C_SDA_GPIO,
             CONFIG_VOICE_MIC_I2C_SCL_GPIO);
    return ESP_FAIL;
  }

  // Slave mode (ESP32 provides MCLK=4.096MHz, BCLK, WS), 16-bit standard Philips I2S (2ch: MIC1+MIC2).
  err |= es7210_update_bits(ES7210_REG08_MODE_CONFIG, 0x01, 0x00);
  err |= es7210_write_reg(ES7210_REG40_ANALOG, 0x43);
  err |= es7210_write_reg(ES7210_REG41_MIC12_BIAS, 0x70);  // 2.87V bias
  err |= es7210_write_reg(ES7210_REG42_MIC34_BIAS, 0x70);
  err |= es7210_write_reg(ES7210_REG07_OSR, 0x20);
  err |= es7210_write_reg(ES7210_REG02_MAINCLK, 0xC1);     // 16kHz @ 256*Fs MCLK
  err |= es7210_write_reg(ES7210_REG11_SDP_IF1, 0x60);     // 16-bit, standard I2S
  err |= es7210_write_reg(ES7210_REG12_SDP_IF2, 0x00);     // 2-ch stereo (MIC1=L, MIC2=R)

  // Power up MIC1 + MIC2 only (MIC3/MIC4 kept off to save power and reduce noise).
  err |= es7210_write_reg(ES7210_REG06_POWER_DOWN, 0x00);
  err |= es7210_write_reg(ES7210_REG47_MIC1_POWER, 0x08);
  err |= es7210_write_reg(ES7210_REG48_MIC2_POWER, 0x08);
  err |= es7210_write_reg(ES7210_REG49_MIC3_POWER, 0xFF);
  err |= es7210_write_reg(ES7210_REG4A_MIC4_POWER, 0xFF);
  err |= es7210_write_reg(ES7210_REG4B_MIC12_POWER, 0x00);
  err |= es7210_write_reg(ES7210_REG4C_MIC34_POWER, 0xFF);
  err |= es7210_write_reg(ES7210_REG43_MIC1_GAIN, (uint8_t)(0x10 | (gain & 0x0F)));
  err |= es7210_write_reg(ES7210_REG44_MIC2_GAIN, (uint8_t)(0x10 | (gain & 0x0F)));
  err |= es7210_write_reg(ES7210_REG45_MIC3_GAIN, 0x00);
  err |= es7210_write_reg(ES7210_REG46_MIC4_GAIN, 0x00);

  // Enable MCLK + ADC12 + I2S clocks, unmute, start state machine.
  err |= es7210_update_bits(ES7210_REG01_CLOCK_OFF, 0x0B, 0x00);
  err |= es7210_write_reg(ES7210_REG40_ANALOG, 0x43);
  err |= es7210_update_bits(ES7210_REG14_ADC34_MUTE, 0x03, 0x00);
  err |= es7210_update_bits(ES7210_REG15_ADC12_MUTE, 0x03,
                            s_mic_muted ? 0x03 : 0x00);
  err |= es7210_write_reg(ES7210_REG00_RESET, 0x71);
  err |= es7210_write_reg(ES7210_REG00_RESET, 0x41);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "ES7210 register configuration failed");
    return ESP_FAIL;
  }

  s_es7210_ready = true;
  ESP_LOGI(TAG,
           "ES7210 dual-mic ready (I2C1 SDA=%d SCL=%d addr=0x%02x, gain=%ddB)",
           CONFIG_VOICE_MIC_I2C_SDA_GPIO, CONFIG_VOICE_MIC_I2C_SCL_GPIO,
           CONFIG_VOICE_MIC_ES7210_I2C_ADDR, CONFIG_VOICE_MIC_ES7210_GAIN_DB);
  return ESP_OK;
}
#endif  // CONFIG_VOICE_MIC_ES7210

static esp_err_t init_mic_i2s(void) {
  i2s_chan_config_t chan_cfg =
      I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  chan_cfg.dma_desc_num = 4;
  chan_cfg.dma_frame_num = 384;
  ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, NULL, &s_rx_chan), TAG,
                      "new rx chan");

#if CONFIG_VOICE_MIC_ES7210
  // Start I2S0 clocks (MCLK=4.096MHz, BCLK, WS) first so ES7210 locks cleanly.
  i2s_std_config_t std_cfg = {
      .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_MIC_SAMPLE_RATE),
      .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                      I2S_SLOT_MODE_STEREO),
      .gpio_cfg =
          {
              .mclk = (CONFIG_VOICE_MIC_I2S_MCLK_GPIO >= 0)
                          ? CONFIG_VOICE_MIC_I2S_MCLK_GPIO
                          : I2S_GPIO_UNUSED,
              .bclk = CONFIG_VOICE_MIC_I2S_SCK_GPIO,
              .ws = CONFIG_VOICE_MIC_I2S_WS_GPIO,
              .dout = I2S_GPIO_UNUSED,
              .din = CONFIG_VOICE_MIC_I2S_SD_GPIO,
              .invert_flags =
                  {
                      .mclk_inv = false,
                      .bclk_inv = false,
                      .ws_inv = false,
                  },
          },
  };
  std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
  std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;

  ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_rx_chan, &std_cfg), TAG,
                      "init rx std (es7210)");
  ESP_RETURN_ON_ERROR(i2s_channel_enable(s_rx_chan), TAG, "enable rx");
  esp_err_t codec_err = es7210_init_codec();
  if (codec_err != ESP_OK) {
    ESP_LOGE(TAG, "es7210 codec init failed: %s; releasing RX DMA",
             esp_err_to_name(codec_err));
    i2s_channel_disable(s_rx_chan);
    i2s_del_channel(s_rx_chan);
    s_rx_chan = NULL;
    return codec_err;
  }
  ESP_LOGI(TAG,
           "ES7210 I2S0 RX ready: MCLK=%d BCLK=%d WS=%d DIN=%d (16kHz 2-mic)",
           CONFIG_VOICE_MIC_I2S_MCLK_GPIO, CONFIG_VOICE_MIC_I2S_SCK_GPIO,
           CONFIG_VOICE_MIC_I2S_WS_GPIO, CONFIG_VOICE_MIC_I2S_SD_GPIO);
  return ESP_OK;
#else
  // Legacy INMP441 outputs 24-bit left-justified in a 32-bit slot; L/R tied to
  // GND selects the left channel.
  i2s_std_config_t std_cfg = {
      .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_MIC_SAMPLE_RATE),
      .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT,
                                                      I2S_SLOT_MODE_MONO),
      .gpio_cfg =
          {
              .mclk = I2S_GPIO_UNUSED,
              .bclk = CONFIG_VOICE_MIC_I2S_SCK_GPIO,
              .ws = CONFIG_VOICE_MIC_I2S_WS_GPIO,
              .dout = I2S_GPIO_UNUSED,
              .din = CONFIG_VOICE_MIC_I2S_SD_GPIO,
              .invert_flags =
                  {
                      .mclk_inv = false,
                      .bclk_inv = false,
                      .ws_inv = false,
                  },
          },
  };
  std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;

  ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_rx_chan, &std_cfg), TAG,
                      "init rx std");
  ESP_RETURN_ON_ERROR(i2s_channel_enable(s_rx_chan), TAG, "enable rx");
  ESP_LOGI(TAG, "INMP441 RX ready: WS=%d SCK=%d SD=%d (16kHz mono)",
           CONFIG_VOICE_MIC_I2S_WS_GPIO, CONFIG_VOICE_MIC_I2S_SCK_GPIO,
           CONFIG_VOICE_MIC_I2S_SD_GPIO);
  return ESP_OK;
#endif
}

static esp_err_t init_spk_i2s(void) {
  if (s_spk_mutex == NULL) {
    s_spk_mutex = xSemaphoreCreateMutex();
  }
  i2s_chan_config_t chan_cfg =
      I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
  chan_cfg.dma_desc_num = 4;
  chan_cfg.dma_frame_num = 384;
  chan_cfg.auto_clear = true;
  ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_tx_chan, NULL), TAG,
                      "new tx chan");

  i2s_std_config_t std_cfg = {
#if CONFIG_VOICE_SPK_FIXED_44100_STEREO
      .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SPK_HW_RATE),
      .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                      I2S_SLOT_MODE_STEREO),
#else
      .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(s_spk_rate),
      .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                      I2S_SLOT_MODE_MONO),
#endif
      .gpio_cfg =
          {
              .mclk = I2S_GPIO_UNUSED,
              .bclk = CONFIG_VOICE_SPK_I2S_BCLK_GPIO,
              .ws = CONFIG_VOICE_SPK_I2S_LRC_GPIO,
              .dout = CONFIG_VOICE_SPK_I2S_DIN_GPIO,
              .din = I2S_GPIO_UNUSED,
              .invert_flags =
                  {
                      .mclk_inv = false,
                      .bclk_inv = false,
                      .ws_inv = false,
                  },
          },
  };
  // Use I2S_STD_SLOT_BOTH so both L and R channels are driven cleanly for
  // stereo targets (MINI D1 ESP32 I2S-slave A2DP TX + PCM5102A DAC) and mono amps.
  std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;

  ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx_chan, &std_cfg), TAG,
                      "init tx std");
  ESP_RETURN_ON_ERROR(i2s_channel_enable(s_tx_chan), TAG, "enable tx");
  s_tx_enabled = true;
#if CONFIG_VOICE_SPK_FIXED_44100_STEREO
  ESP_LOGI(TAG,
           "I2S1 TX ready (fixed 44.1kHz stereo -> MINI D1 BT + PCM5102A): DIN=%d BCLK=%d LRC=%d (vol=%d%%)",
           CONFIG_VOICE_SPK_I2S_DIN_GPIO, CONFIG_VOICE_SPK_I2S_BCLK_GPIO,
           CONFIG_VOICE_SPK_I2S_LRC_GPIO, CONFIG_VOICE_SPK_VOLUME_PCT);
#elif CONFIG_VOICE_SPK_OUT_DAC
  ESP_LOGI(TAG, "PCM5102 DAC TX ready (line out): DIN=%d BCLK=%d LRC=%d (vol=%d%%)",
           CONFIG_VOICE_SPK_I2S_DIN_GPIO, CONFIG_VOICE_SPK_I2S_BCLK_GPIO,
           CONFIG_VOICE_SPK_I2S_LRC_GPIO, CONFIG_VOICE_SPK_VOLUME_PCT);
#else
  ESP_LOGI(TAG, "MAX98357A TX ready: DIN=%d BCLK=%d LRC=%d (vol=%d%%)",
           CONFIG_VOICE_SPK_I2S_DIN_GPIO, CONFIG_VOICE_SPK_I2S_BCLK_GPIO,
           CONFIG_VOICE_SPK_I2S_LRC_GPIO, CONFIG_VOICE_SPK_VOLUME_PCT);
#endif
  return ESP_OK;
}

static void init_bt_tx_gpio(void) {
#if CONFIG_VOICE_BT_TX_EN_GPIO >= 0
  if (s_bt_tx_gpio_ready) return;
  gpio_config_t cfg = {
      .pin_bit_mask = 1ULL << CONFIG_VOICE_BT_TX_EN_GPIO,
      .mode = GPIO_MODE_OUTPUT,
      .pull_up_en = GPIO_PULLUP_DISABLE,
      .pull_down_en = GPIO_PULLDOWN_DISABLE,
      .intr_type = GPIO_INTR_DISABLE,
  };
  if (gpio_config(&cfg) == ESP_OK) {
    s_bt_tx_gpio_ready = true;
    gpio_set_level(CONFIG_VOICE_BT_TX_EN_GPIO, s_bt_tx_en ? 1 : 0);
    ESP_LOGI(TAG, "BT TX enable GPIO%d initialized -> %s",
             CONFIG_VOICE_BT_TX_EN_GPIO, s_bt_tx_en ? "ON (wireless)" : "OFF (wired)");
  }
#endif
}

esp_err_t audio_hal_init(void) {
  init_bt_tx_gpio();
#if CONFIG_VOICE_MIC_ES7210
  if (s_es7210_mutex == NULL) {
    s_es7210_mutex = xSemaphoreCreateMutex();
  }
#endif
  // Initialize RX and TX independently so a mic init failure never prevents
  // the speaker from coming up (and vice versa).
  s_diag.mic_init_err = init_mic_i2s();
  if (s_diag.mic_init_err != ESP_OK) {
    ESP_LOGE(TAG, "mic init failed: %s", esp_err_to_name(s_diag.mic_init_err));
  }
  s_diag.spk_init_err = init_spk_i2s();
  if (s_diag.spk_init_err != ESP_OK) {
    ESP_LOGE(TAG, "spk init failed: %s", esp_err_to_name(s_diag.spk_init_err));
  }
  if (s_diag.mic_init_err != ESP_OK) {
    return s_diag.mic_init_err;
  }
  return s_diag.spk_init_err;
}

bool audio_hal_mic_ready(void) {
  return s_rx_chan != NULL && s_diag.mic_init_err == ESP_OK;
}

bool audio_hal_spk_ready(void) {
  return s_tx_chan != NULL && s_diag.spk_init_err == ESP_OK;
}

void audio_hal_get_diag(audio_diag_t *out) {
  if (out == NULL) return;
  *out = s_diag;
}

void audio_hal_set_volume(int pct) {
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  s_vol_pct = pct;
}

int audio_hal_get_volume(void) { return s_vol_pct; }

void audio_hal_set_mic_muted(bool muted) {
  s_mic_muted = muted;
#if CONFIG_VOICE_MIC_ES7210
  if (s_es7210_ready && s_es7210_dev != NULL) {
    if (s_es7210_mutex != NULL) xSemaphoreTake(s_es7210_mutex, portMAX_DELAY);
    esp_err_t err = es7210_update_bits(ES7210_REG15_ADC12_MUTE, 0x03,
                                       muted ? 0x03 : 0x00);
    if (s_es7210_mutex != NULL) xSemaphoreGive(s_es7210_mutex);
    if (err != ESP_OK) {
      ESP_LOGW(TAG, "ES7210 mute write failed: %s", esp_err_to_name(err));
    }
  }
#endif
}

bool audio_hal_is_mic_muted(void) { return s_mic_muted; }

void audio_hal_set_prompt_tone_en(bool en) { s_prompt_tone_en = en; }

void audio_hal_set_msg_tone_en(bool en) { s_msg_tone_en = en; }

void audio_hal_set_bt_tx_en(bool en) {
  s_bt_tx_en = en;
#if CONFIG_VOICE_BT_TX_EN_GPIO >= 0
  if (!s_bt_tx_gpio_ready) {
    init_bt_tx_gpio();
  }
  if (s_bt_tx_gpio_ready && !s_bt_pair_pulsing) {
    gpio_set_level(CONFIG_VOICE_BT_TX_EN_GPIO, en ? 1 : 0);
    ESP_LOGI(TAG, "BT TX enable (GPIO%d) -> %s",
             CONFIG_VOICE_BT_TX_EN_GPIO, en ? "ON (wireless)" : "OFF (wired)");
  }
#endif
}

bool audio_hal_get_bt_tx_en(void) { return s_bt_tx_en; }

#if CONFIG_VOICE_BT_TX_EN_GPIO >= 0
static void bt_pair_pulse_task(void *arg) {
  bool was_off = (arg != NULL);
  if (was_off) {
    gpio_set_level(CONFIG_VOICE_BT_TX_EN_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(250));
  }
  // Double short LOW pulse (~120 ms each, 120 ms HIGH gap) — cleanly distinct
  // from sustained LOW (>600 ms) used for wired AUX mode.
  gpio_set_level(CONFIG_VOICE_BT_TX_EN_GPIO, 0);
  vTaskDelay(pdMS_TO_TICKS(120));
  gpio_set_level(CONFIG_VOICE_BT_TX_EN_GPIO, 1);
  vTaskDelay(pdMS_TO_TICKS(120));
  gpio_set_level(CONFIG_VOICE_BT_TX_EN_GPIO, 0);
  vTaskDelay(pdMS_TO_TICKS(120));
  gpio_set_level(CONFIG_VOICE_BT_TX_EN_GPIO, s_bt_tx_en ? 1 : 0);
  s_bt_pair_pulsing = false;
  ESP_LOGI(TAG, "BT TX speaker re-pair pulse sent on GPIO%d", CONFIG_VOICE_BT_TX_EN_GPIO);
  vTaskDelete(NULL);
}
#endif

void audio_hal_trigger_bt_pair(void) {
#if CONFIG_VOICE_BT_TX_EN_GPIO >= 0
  if (!s_bt_tx_gpio_ready) {
    init_bt_tx_gpio();
  }
  if (!s_bt_tx_gpio_ready || s_bt_pair_pulsing) {
    return;
  }
  bool was_off = !s_bt_tx_en;
  s_bt_tx_en = true;
  s_bt_pair_pulsing = true;
  BaseType_t ok = xTaskCreate(bt_pair_pulse_task, "bt_pair", 2048,
                              was_off ? (void *)1 : NULL, 5, NULL);
  if (ok != pdPASS) {
    s_bt_pair_pulsing = false;
    gpio_set_level(CONFIG_VOICE_BT_TX_EN_GPIO, 1);
    ESP_LOGW(TAG, "Failed to spawn bt_pair_pulse_task");
  }
#endif
}

esp_err_t audio_hal_mic_read_ex(int16_t *dst, int32_t *raw_dst,
                                size_t max_samples, size_t *out_samples,
                                uint32_t timeout_ms) {
  if (s_rx_chan == NULL || dst == NULL || max_samples == 0) {
    return ESP_ERR_INVALID_ARG;
  }
  size_t want = max_samples > 512 ? 512 : max_samples;
  size_t bytes_read = 0;

#if CONFIG_VOICE_MIC_ES7210
  // Stereo 16-bit frames: [MIC1, MIC2] per sample; coherent sum gives +3 dB SNR.
  static int16_t stereo_buf[512 * 2];
  esp_err_t err = i2s_channel_read(s_rx_chan, stereo_buf,
                                   want * 2 * sizeof(int16_t), &bytes_read,
                                   timeout_ms);
  if (err != ESP_OK) {
    s_diag.mic_err_cnt++;
    s_diag.mic_last_err = err;
    if (out_samples) *out_samples = 0;
    return err;
  }
  s_diag.mic_ok_cnt++;
  size_t count = bytes_read / (2 * sizeof(int16_t));
  int32_t peak = 0;
  for (size_t i = 0; i < count; i++) {
    int32_t m1 = stereo_buf[i * 2];
    int32_t m2 = stereo_buf[i * 2 + 1];
    int32_t v = (m1 + m2) / 2;
    if (raw_dst != NULL) {
      raw_dst[i] =
          (int32_t)(((uint32_t)(uint16_t)m1 << 16) | (uint32_t)(uint16_t)m2);
    }
    int32_t av = v < 0 ? -v : v;
    if (av > peak) peak = av;
    dst[i] = (int16_t)v;
  }
  if (s_mic_muted) {
    memset(dst, 0, count * sizeof(int16_t));
    if (raw_dst != NULL && count > 0) {
      memset(raw_dst, 0, count * sizeof(int32_t));
    }
    s_diag.mic_peak_abs = 0;
    if (out_samples) *out_samples = count;
    return ESP_OK;
  }
  s_diag.mic_peak_abs = peak;
  if (out_samples) *out_samples = count;
  return ESP_OK;
#else
  static int32_t raw_buf[512];
  esp_err_t err = i2s_channel_read(s_rx_chan, raw_buf, want * sizeof(int32_t),
                                   &bytes_read, timeout_ms);
  if (err != ESP_OK) {
    s_diag.mic_err_cnt++;
    s_diag.mic_last_err = err;
    if (out_samples) *out_samples = 0;
    return err;
  }
  s_diag.mic_ok_cnt++;
  size_t count = bytes_read / sizeof(int32_t);
  if (s_mic_muted) {
    memset(dst, 0, count * sizeof(int16_t));
    if (raw_dst != NULL && count > 0) {
      memset(raw_dst, 0, count * sizeof(int32_t));
    }
    s_diag.mic_peak_abs = 0;
    if (out_samples) *out_samples = count;
    return ESP_OK;
  }
  if (raw_dst != NULL && count > 0) {
    memcpy(raw_dst, raw_buf, count * sizeof(int32_t));
  }
  const int shift = CONFIG_VOICE_MIC_GAIN_SHIFT;
  int32_t peak = 0;
  for (size_t i = 0; i < count; i++) {
    int32_t v = raw_buf[i] >> shift;
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    int32_t av = v < 0 ? -v : v;
    if (av > peak) peak = av;
    dst[i] = (int16_t)v;
  }
  s_diag.mic_peak_abs = peak;
  if (out_samples) *out_samples = count;
  return ESP_OK;
#endif
}

esp_err_t audio_hal_mic_read(int16_t *dst, size_t max_samples,
                             size_t *out_samples, uint32_t timeout_ms) {
  return audio_hal_mic_read_ex(dst, NULL, max_samples, out_samples, timeout_ms);
}

static void spk_lock(void) {
  if (s_spk_mutex != NULL) xSemaphoreTake(s_spk_mutex, portMAX_DELAY);
}

static void spk_unlock(void) {
  if (s_spk_mutex != NULL) xSemaphoreGive(s_spk_mutex);
}

esp_err_t audio_hal_spk_set_format(uint32_t sample_rate, uint8_t channels) {
  if (s_tx_chan == NULL || sample_rate < 8000 || sample_rate > 48000 ||
      (channels != 1 && channels != 2)) {
    return ESP_ERR_INVALID_ARG;
  }
  spk_lock();
#if CONFIG_VOICE_SPK_FIXED_44100_STEREO
  // Keep hardware I2S1 permanently locked at 44.1 kHz stereo so an I2S-slave
  // Bluetooth A2DP transmitter never loses clock lock or shifts pitch.
  if (sample_rate != s_spk_rate || channels != s_spk_channels) {
    s_spk_rate = sample_rate;
    s_spk_channels = channels;
    s_rs_phase = 0;
    s_rs_has_prev = false;
    ESP_LOGI(TAG, "speaker input format -> %lu Hz, %u ch (resampled -> %u Hz stereo)",
             (unsigned long)sample_rate, (unsigned)channels,
             (unsigned)AUDIO_SPK_HW_RATE);
  }
  spk_unlock();
  return ESP_OK;
#else
  if (sample_rate == s_spk_rate && channels == s_spk_channels) {
    spk_unlock();
    return ESP_OK;
  }
  esp_err_t err = ESP_OK;
  if (s_tx_enabled) {
    err = i2s_channel_disable(s_tx_chan);
    if (err != ESP_OK) {
      spk_unlock();
      return err;
    }
    s_tx_enabled = false;
  }

  i2s_std_clk_config_t clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate);
  err = i2s_channel_reconfig_std_clock(s_tx_chan, &clk_cfg);
  if (err == ESP_OK) {
    i2s_std_slot_config_t slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
        I2S_DATA_BIT_WIDTH_16BIT,
        channels == 2 ? I2S_SLOT_MODE_STEREO : I2S_SLOT_MODE_MONO);
    slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;
    err = i2s_channel_reconfig_std_slot(s_tx_chan, &slot_cfg);
  }
  if (err == ESP_OK) {
    err = i2s_channel_enable(s_tx_chan);
  }
  if (err == ESP_OK) {
    s_tx_enabled = true;
    s_spk_rate = sample_rate;
    s_spk_channels = channels;
    ESP_LOGI(TAG, "speaker format -> %lu Hz, %u ch", (unsigned long)sample_rate,
             (unsigned)channels);
  } else {
    // Attempt to re-enable channel so speaker does not stay stuck disabled.
    if (!s_tx_enabled && i2s_channel_enable(s_tx_chan) == ESP_OK) {
      s_tx_enabled = true;
    }
    ESP_LOGE(TAG, "speaker reconfig failed (%lu Hz %u ch): %s",
             (unsigned long)sample_rate, (unsigned)channels,
             esp_err_to_name(err));
  }
  spk_unlock();
  return err;
#endif
}

#if CONFIG_VOICE_SPK_FIXED_44100_STEREO
static inline int16_t scale_sample_vol(int32_t sample, int32_t vol) {
  if (vol <= 0) return 0;
  if (vol < 100) sample = (sample * vol) / 100;
  if (sample > 32767) return 32767;
  if (sample < -32768) return -32768;
  return (int16_t)sample;
}

static esp_err_t spk_write_raw_locked(const int16_t *stereo_pcm,
                                      size_t int16_count,
                                      uint32_t timeout_ms) {
  size_t written = 0;
  esp_err_t err = i2s_channel_write(
      s_tx_chan, stereo_pcm, int16_count * sizeof(int16_t), &written, timeout_ms);
  if (err != ESP_OK) {
    s_diag.spk_err_cnt++;
    s_diag.spk_last_err = err;
    return err;
  }
  s_diag.spk_ok_cnt++;
  return ESP_OK;
}
#endif

esp_err_t audio_hal_spk_write(const int16_t *pcm, size_t sample_count,
                              uint32_t timeout_ms) {
  if (s_tx_chan == NULL || pcm == NULL || sample_count == 0) {
    return ESP_ERR_INVALID_ARG;
  }
  spk_lock();
  if (!s_tx_enabled) {
    spk_unlock();
    return ESP_ERR_INVALID_STATE;
  }
  const int32_t vol = s_vol_pct;
#if CONFIG_VOICE_SPK_FIXED_44100_STEREO
  const uint8_t ch = (s_spk_channels == 2) ? 2 : 1;
  const size_t in_frames = sample_count / ch;
  if (in_frames == 0) {
    spk_unlock();
    return ESP_OK;
  }

  int16_t out_stereo[512];  // 256 stereo frames = 1024 bytes
  esp_err_t err = ESP_OK;

  if (s_spk_rate == AUDIO_SPK_HW_RATE && ch == 2) {
    // Fast path: 44.1 kHz stereo pass-through with volume scaling.
    size_t pos = 0;
    while (pos < in_frames * 2) {
      size_t chunk = in_frames * 2 - pos;
      if (chunk > 512) chunk = 512;
      const int16_t *src = out_stereo;
      if (vol <= 0) {
        memset(out_stereo, 0, chunk * sizeof(int16_t));
      } else if (vol >= 100) {
        src = pcm + pos;
      } else {
        for (size_t i = 0; i < chunk; i++) {
          out_stereo[i] = scale_sample_vol(pcm[pos + i], vol);
        }
      }
      err = spk_write_raw_locked(src, chunk, timeout_ms);
      if (err != ESP_OK) break;
      pos += chunk;
    }
    s_rs_prev_l = pcm[(in_frames - 1) * 2];
    s_rs_prev_r = pcm[(in_frames - 1) * 2 + 1];
    s_rs_has_prev = true;
    s_rs_phase = 0;
  } else if (s_spk_rate == AUDIO_SPK_HW_RATE && ch == 1) {
    // 44.1 kHz mono -> stereo duplication.
    size_t pos = 0;
    while (pos < in_frames) {
      size_t chunk = in_frames - pos;
      if (chunk > 256) chunk = 256;
      for (size_t i = 0; i < chunk; i++) {
        int16_t s = scale_sample_vol(pcm[pos + i], vol);
        out_stereo[i * 2] = s;
        out_stereo[i * 2 + 1] = s;
      }
      err = spk_write_raw_locked(out_stereo, chunk * 2, timeout_ms);
      if (err != ESP_OK) break;
      pos += chunk;
    }
    s_rs_prev_l = pcm[in_frames - 1];
    s_rs_prev_r = s_rs_prev_l;
    s_rs_has_prev = true;
    s_rs_phase = 0;
  } else {
    // General 16.16 fixed-point linear resampler -> 44.1 kHz stereo.
    // Virtual frame array V[0..in_frames]: V[0] = prev, V[1 + k] = pcm[k].
    const uint32_t step =
        (uint32_t)(((uint64_t)s_spk_rate << 16) / (uint64_t)AUDIO_SPK_HW_RATE);
    if (!s_rs_has_prev) {
      s_rs_prev_l = pcm[0];
      s_rs_prev_r = (ch == 2) ? pcm[1] : pcm[0];
      s_rs_has_prev = true;
      s_rs_phase = (1U << 16);  // start right on pcm[0]
    }
    uint32_t pos_fp = s_rs_phase;
    size_t out_n = 0;
    while ((size_t)(pos_fp >> 16) < in_frames) {
      size_t idx = (size_t)(pos_fp >> 16);
      int32_t frac = (int32_t)(pos_fp & 0xFFFFU);
      int32_t l0, r0, l1, r1;
      if (idx == 0) {
        l0 = s_rs_prev_l;
        r0 = s_rs_prev_r;
      } else if (ch == 2) {
        l0 = pcm[(idx - 1) * 2];
        r0 = pcm[(idx - 1) * 2 + 1];
      } else {
        l0 = r0 = pcm[idx - 1];
      }
      if (ch == 2) {
        l1 = pcm[idx * 2];
        r1 = pcm[idx * 2 + 1];
      } else {
        l1 = r1 = pcm[idx];
      }
      int32_t out_l = l0 + (((l1 - l0) * frac) >> 16);
      int32_t out_r = (ch == 2) ? (r0 + (((r1 - r0) * frac) >> 16)) : out_l;
      out_stereo[out_n * 2] = scale_sample_vol(out_l, vol);
      out_stereo[out_n * 2 + 1] = scale_sample_vol(out_r, vol);
      out_n++;
      if (out_n == 256) {
        err = spk_write_raw_locked(out_stereo, out_n * 2, timeout_ms);
        out_n = 0;
        if (err != ESP_OK) break;
      }
      pos_fp += step;
    }
    if (err == ESP_OK && out_n > 0) {
      err = spk_write_raw_locked(out_stereo, out_n * 2, timeout_ms);
    }
    if (err == ESP_OK) {
      s_rs_phase = pos_fp - ((uint32_t)in_frames << 16);
      if (ch == 2) {
        s_rs_prev_l = pcm[(in_frames - 1) * 2];
        s_rs_prev_r = pcm[(in_frames - 1) * 2 + 1];
      } else {
        s_rs_prev_l = s_rs_prev_r = pcm[in_frames - 1];
      }
    }
  }
  spk_unlock();
  return err;
#else
  int16_t scaled[512];
  size_t pos = 0;
  while (pos < sample_count) {
    size_t chunk = sample_count - pos;
    if (chunk > 512) chunk = 512;
    const int16_t *src = scaled;
    if (vol <= 0) {
      memset(scaled, 0, chunk * sizeof(int16_t));
    } else if (vol >= 100) {
      src = pcm + pos;
    } else {
      for (size_t i = 0; i < chunk; i++) {
        int32_t v = ((int32_t)pcm[pos + i] * vol) / 100;
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        scaled[i] = (int16_t)v;
      }
    }
    size_t written = 0;
    esp_err_t err = i2s_channel_write(
        s_tx_chan, src, chunk * sizeof(int16_t), &written, timeout_ms);
    if (err != ESP_OK) {
      s_diag.spk_err_cnt++;
      s_diag.spk_last_err = err;
      spk_unlock();
      return err;
    }
    s_diag.spk_ok_cnt++;
    pos += chunk;
  }
  spk_unlock();
  return ESP_OK;
#endif
}

void audio_hal_spk_flush_silence(void) {
  if (s_tx_chan == NULL) return;
  spk_lock();
  if (!s_tx_enabled) {
    spk_unlock();
    return;
  }
#if CONFIG_VOICE_SPK_FIXED_44100_STEREO
  s_rs_has_prev = false;
  s_rs_phase = 0;
  int16_t zeros[512];  // 256 stereo frames (~5.8 ms per write)
#else
  int16_t zeros[256];
#endif
  memset(zeros, 0, sizeof(zeros));
  for (int i = 0; i < 4; i++) {
    size_t written = 0;
    i2s_channel_write(s_tx_chan, zeros, sizeof(zeros), &written, 100);
  }
  spk_unlock();
}

static void play_tone(float freq_hz, int duration_ms, float amp) {
  const uint32_t sr = 16000;
  if (audio_hal_spk_set_format(sr, 1) != ESP_OK) return;
  int total = (int)((sr * (uint32_t)duration_ms) / 1000);
  int fade = total / 6;
  if (fade < 1) fade = 1;
  int16_t buf[256];
  int idx = 0;
  while (idx < total) {
    int n = total - idx;
    if (n > 256) n = 256;
    for (int i = 0; i < n; i++) {
      int s = idx + i;
      float env = 1.0f;
      if (s < fade) env = (float)s / (float)fade;
      if (s > total - fade) env = (float)(total - s) / (float)fade;
      float sample = sinf(2.0f * 3.14159265f * freq_hz * (float)s / (float)sr);
      buf[i] = (int16_t)(sample * env * amp * 32767.0f);
    }
    audio_hal_spk_write(buf, (size_t)n, 200);
    idx += n;
  }
}

void audio_hal_play_wake_chime(void) {
  if (!s_prompt_tone_en || !audio_hal_spk_ready()) return;
  play_tone(880.0f, 70, 0.35f);
  play_tone(1320.0f, 90, 0.35f);
  audio_hal_spk_flush_silence();
}

void audio_hal_play_end_tone(void) {
  if (!s_prompt_tone_en || !audio_hal_spk_ready()) return;
  play_tone(660.0f, 80, 0.25f);
  audio_hal_spk_flush_silence();
}

void audio_hal_play_error_tone(void) {
  if (!s_prompt_tone_en || !audio_hal_spk_ready()) return;
  play_tone(440.0f, 100, 0.30f);
  play_tone(330.0f, 140, 0.30f);
  audio_hal_spk_flush_silence();
}

void audio_hal_play_wol_ok_tone(void) {
  if (!s_prompt_tone_en || !audio_hal_spk_ready()) return;
  play_tone(880.0f, 100, 0.65f);
  play_tone(1175.0f, 100, 0.65f);
  play_tone(1568.0f, 160, 0.70f);
  audio_hal_spk_flush_silence();
}

void audio_hal_play_msg_tone(void) {
  if (!s_msg_tone_en || !audio_hal_spk_ready()) return;
  // Soft two-note chime for incoming messages (skipped during night mode by caller).
  play_tone(784.0f, 70, 0.22f);
  play_tone(1046.5f, 120, 0.24f);
  audio_hal_spk_flush_silence();
}

void audio_hal_play_boot_test_tone(void) {
  if (!audio_hal_spk_ready()) return;
  ESP_LOGI(TAG, "playing unconditional boot test tone (880/1320/1760 Hz)");
  play_tone(880.0f, 250, 0.85f);
  play_tone(1320.0f, 250, 0.85f);
  play_tone(1760.0f, 350, 0.85f);
  audio_hal_spk_flush_silence();
}
