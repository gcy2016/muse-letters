// I2S audio HAL for INMP441 (I2S0 RX) and MAX98357A (I2S1 TX).
#include "audio_hal.h"

#include <math.h>
#include <string.h>

#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "sdkconfig.h"

static const char *TAG = "audio_hal";

static i2s_chan_handle_t s_rx_chan;
static i2s_chan_handle_t s_tx_chan;
static uint32_t s_spk_rate = 16000;
static uint8_t s_spk_channels = 1;
static bool s_tx_enabled;
static audio_diag_t s_diag = {
    .mic_init_err = ESP_ERR_INVALID_STATE,
    .spk_init_err = ESP_ERR_INVALID_STATE,
};

static esp_err_t init_mic_i2s(void) {
  i2s_chan_config_t chan_cfg =
      I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  chan_cfg.dma_desc_num = 6;
  chan_cfg.dma_frame_num = 512;
  ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, NULL, &s_rx_chan), TAG,
                      "new rx chan");

  // INMP441 outputs 24-bit left-justified in a 32-bit slot; L/R tied to GND
  // selects the left channel.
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
}

static esp_err_t init_spk_i2s(void) {
  i2s_chan_config_t chan_cfg =
      I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
  chan_cfg.dma_desc_num = 6;
  chan_cfg.dma_frame_num = 512;
  chan_cfg.auto_clear = true;
  ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_tx_chan, NULL), TAG,
                      "new tx chan");

  i2s_std_config_t std_cfg = {
      .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(s_spk_rate),
      .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                      I2S_SLOT_MODE_MONO),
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
  // Use I2S_STD_SLOT_BOTH with I2S_SLOT_MODE_MONO so ESP32-S3 hardware
  // duplicates the mono sample to both L and R slots, avoiding silent/attenuated
  // output regardless of the output device's channel selection
  // (MAX98357A SD_MODE pin, or a stereo DAC such as the PCM5102A).
  std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;

  ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx_chan, &std_cfg), TAG,
                      "init tx std");
  ESP_RETURN_ON_ERROR(i2s_channel_enable(s_tx_chan), TAG, "enable tx");
  s_tx_enabled = true;
#if CONFIG_VOICE_SPK_OUT_DAC
  ESP_LOGI(TAG, "PCM5102 DAC TX ready (line out): DIN=%d BCLK=%d LRC=%d (vol=%d%%)",
#else
  ESP_LOGI(TAG, "MAX98357A TX ready: DIN=%d BCLK=%d LRC=%d (vol=%d%%)",
#endif
           CONFIG_VOICE_SPK_I2S_DIN_GPIO, CONFIG_VOICE_SPK_I2S_BCLK_GPIO,
           CONFIG_VOICE_SPK_I2S_LRC_GPIO, CONFIG_VOICE_SPK_VOLUME_PCT);
  return ESP_OK;
}

esp_err_t audio_hal_init(void) {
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

esp_err_t audio_hal_mic_read_ex(int16_t *dst, int32_t *raw_dst,
                                size_t max_samples, size_t *out_samples,
                                uint32_t timeout_ms) {
  if (s_rx_chan == NULL || dst == NULL || max_samples == 0) {
    return ESP_ERR_INVALID_ARG;
  }
  static int32_t raw_buf[512];
  size_t want = max_samples > 512 ? 512 : max_samples;
  size_t bytes_read = 0;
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
}

esp_err_t audio_hal_mic_read(int16_t *dst, size_t max_samples,
                             size_t *out_samples, uint32_t timeout_ms) {
  return audio_hal_mic_read_ex(dst, NULL, max_samples, out_samples, timeout_ms);
}

esp_err_t audio_hal_spk_set_format(uint32_t sample_rate, uint8_t channels) {
  if (s_tx_chan == NULL || sample_rate < 8000 || sample_rate > 48000 ||
      (channels != 1 && channels != 2)) {
    return ESP_ERR_INVALID_ARG;
  }
  if (sample_rate == s_spk_rate && channels == s_spk_channels) {
    return ESP_OK;
  }
  if (s_tx_enabled) {
    ESP_RETURN_ON_ERROR(i2s_channel_disable(s_tx_chan), TAG, "disable tx");
    s_tx_enabled = false;
  }

  i2s_std_clk_config_t clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate);
  ESP_RETURN_ON_ERROR(i2s_channel_reconfig_std_clock(s_tx_chan, &clk_cfg), TAG,
                      "reconfig tx clk");

  i2s_std_slot_config_t slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
      I2S_DATA_BIT_WIDTH_16BIT,
      channels == 2 ? I2S_SLOT_MODE_STEREO : I2S_SLOT_MODE_MONO);
  slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;
  ESP_RETURN_ON_ERROR(i2s_channel_reconfig_std_slot(s_tx_chan, &slot_cfg), TAG,
                      "reconfig tx slot");

  ESP_RETURN_ON_ERROR(i2s_channel_enable(s_tx_chan), TAG, "re-enable tx");
  s_tx_enabled = true;
  s_spk_rate = sample_rate;
  s_spk_channels = channels;
  ESP_LOGI(TAG, "speaker format -> %lu Hz, %u ch", (unsigned long)sample_rate,
           (unsigned)channels);
  return ESP_OK;
}

esp_err_t audio_hal_spk_write(const int16_t *pcm, size_t sample_count,
                              uint32_t timeout_ms) {
  if (s_tx_chan == NULL || pcm == NULL || sample_count == 0) {
    return ESP_ERR_INVALID_ARG;
  }
  int16_t scaled[512];
  size_t pos = 0;
  const int32_t vol = CONFIG_VOICE_SPK_VOLUME_PCT;
  while (pos < sample_count) {
    size_t chunk = sample_count - pos;
    if (chunk > 512) chunk = 512;
    for (size_t i = 0; i < chunk; i++) {
      int32_t v = ((int32_t)pcm[pos + i] * vol) / 100;
      if (v > 32767) v = 32767;
      if (v < -32768) v = -32768;
      scaled[i] = (int16_t)v;
    }
    size_t written = 0;
    esp_err_t err = i2s_channel_write(
        s_tx_chan, scaled, chunk * sizeof(int16_t), &written, timeout_ms);
    if (err != ESP_OK) {
      s_diag.spk_err_cnt++;
      s_diag.spk_last_err = err;
      return err;
    }
    s_diag.spk_ok_cnt++;
    pos += chunk;
  }
  return ESP_OK;
}

void audio_hal_spk_flush_silence(void) {
  if (s_tx_chan == NULL) return;
  int16_t zeros[256];
  memset(zeros, 0, sizeof(zeros));
  for (int i = 0; i < 4; i++) {
    size_t written = 0;
    i2s_channel_write(s_tx_chan, zeros, sizeof(zeros), &written, 100);
  }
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
  play_tone(880.0f, 70, 0.35f);
  play_tone(1320.0f, 90, 0.35f);
  audio_hal_spk_flush_silence();
}

void audio_hal_play_end_tone(void) {
  play_tone(660.0f, 80, 0.25f);
  audio_hal_spk_flush_silence();
}

void audio_hal_play_error_tone(void) {
  play_tone(440.0f, 100, 0.30f);
  play_tone(330.0f, 140, 0.30f);
  audio_hal_spk_flush_silence();
}

void audio_hal_play_wol_ok_tone(void) {
  play_tone(880.0f, 100, 0.65f);
  play_tone(1175.0f, 100, 0.65f);
  play_tone(1568.0f, 160, 0.70f);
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
