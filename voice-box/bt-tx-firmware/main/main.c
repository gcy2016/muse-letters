// Voice-Box Custom Bluetooth A2DP Source Transmitter (ESP-WROOM-32E / MINI D1 ESP32)
// Receives fixed 44.1 kHz / 16-bit / Stereo I2S Slave audio from ESP32-S3 master
// and streams continuously over Classic Bluetooth BR/EDR A2DP to Harman Kardon Onyx Studio 7
// or any classic Bluetooth speaker.
//
// Features:
//  - Auto-connect on power-up (cached NVS MAC -> preferred name -> any BT speaker by CoD+RSSI)
//  - Universal speaker re-pair without reflashing:
//      1) Double LOW pulse (~120 ms x 2) on BT_EN (GPIO32, sent from ESP32-S3 Settings UI)
//      2) Hold onboard BOOT button (GPIO0) for 2 seconds
//  - Auto-reconnect on link loss; A2DP media stream stays permanently STARTED
//  - Continuous silence / imperceptible +-1 LSB keepalive dither -> zero sleep & zero clipped first word
//  - BT_EN input (GPIO32, internal pull-up): HIGH = Bluetooth active, sustained LOW (>600 ms) = wired AUX

#include <ctype.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_a2dp_api.h"
#include "esp_bt.h"
#include "esp_bt_device.h"
#include "esp_bt_main.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_gap_bt_api.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

static const char *TAG = "bt_tx";

#define AUDIO_SAMPLE_RATE 44100U
#define NVS_NS "bttx"
#define NVS_KEY_BDA "peer_bda"

// ============================================================================
// Lock-free SPSC PCM Ring Buffer (44.1 kHz, 16-bit stereo = 176,400 B/s)
// 32 KB holds ~185 ms; bounded target fill ~45 ms (~8 KB) absorbs crystal drift
// between ESP32-S3 and ESP-WROOM-32E without accumulating latency.
// ============================================================================
#define PCM_RING_SIZE 32768U
#define PCM_RING_MASK (PCM_RING_SIZE - 1U)
#define PCM_TARGET_FILL 8192U     // ~46 ms
#define PCM_MAX_FILL 16384U       // ~93 ms high-water trim threshold

static uint8_t s_pcm_ring[PCM_RING_SIZE];
static volatile uint32_t s_ring_wr = 0;
static volatile uint32_t s_ring_rd = 0;
static volatile uint32_t s_i2s_rx_bytes = 0;
static volatile uint32_t s_a2dp_cb_cnt = 0;
static volatile uint32_t s_a2dp_underruns = 0;
static i2s_chan_handle_t s_i2s_rx = NULL;

static inline uint32_t ring_avail(void) {
  return s_ring_wr - s_ring_rd;
}

static void ring_reset(void) {
  s_ring_rd = s_ring_wr;
}

static void ring_push(const uint8_t *src, uint32_t len) {
  // Keep 4-byte (stereo int16) frame alignment.
  len &= ~3U;
  if (len == 0) return;

  uint32_t avail = ring_avail();
  if (avail + len > PCM_MAX_FILL) {
    // Trim oldest buffered audio down to target fill to bound latency.
    uint32_t target = (len < PCM_TARGET_FILL) ? (PCM_TARGET_FILL - len) : 0U;
    uint32_t drop = (avail > target) ? ((avail - target) & ~3U) : 0U;
    s_ring_rd += drop;
  }

  uint32_t wr = s_ring_wr;
  uint32_t pos = wr & PCM_RING_MASK;
  uint32_t first = PCM_RING_SIZE - pos;
  if (first >= len) {
    memcpy(&s_pcm_ring[pos], src, len);
  } else {
    memcpy(&s_pcm_ring[pos], src, first);
    memcpy(&s_pcm_ring[0], src + first, len - first);
  }
  __sync_synchronize();
  s_ring_wr = wr + len;
}

static uint32_t ring_pop(uint8_t *dst, uint32_t len) {
  len &= ~3U;
  uint32_t avail = ring_avail() & ~3U;
  uint32_t take = (avail < len) ? avail : len;
  if (take == 0) return 0;

  uint32_t rd = s_ring_rd;
  uint32_t pos = rd & PCM_RING_MASK;
  uint32_t first = PCM_RING_SIZE - pos;
  if (first >= take) {
    memcpy(dst, &s_pcm_ring[pos], take);
  } else {
    memcpy(dst, &s_pcm_ring[pos], first);
    memcpy(dst + first, &s_pcm_ring[0], take - first);
  }
  __sync_synchronize();
  s_ring_rd = rd + take;
  return take;
}

static void i2s_rx_task(void *arg) {
  (void)arg;
  static uint8_t rx_buf[1024];
  for (;;) {
    size_t got = 0;
    esp_err_t err = i2s_channel_read(s_i2s_rx, rx_buf, sizeof(rx_buf), &got, 200);
    if (err == ESP_OK && got >= 4) {
      ring_push(rx_buf, (uint32_t)got);
      s_i2s_rx_bytes += (uint32_t)got;
    } else if (err != ESP_ERR_TIMEOUT) {
      vTaskDelay(pdMS_TO_TICKS(10));
    }
  }
}

static esp_err_t init_i2s_slave(void) {
  i2s_chan_config_t chan_cfg =
      I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_SLAVE);
  chan_cfg.dma_desc_num = 6;
  chan_cfg.dma_frame_num = 256;
  ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, NULL, &s_i2s_rx), TAG,
                      "new i2s rx chan");

  i2s_std_config_t std_cfg = {
      .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE),
      .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                      I2S_SLOT_MODE_STEREO),
      .gpio_cfg =
          {
              .mclk = I2S_GPIO_UNUSED,
              .bclk = CONFIG_BTTX_I2S_BCLK_GPIO,
              .ws = CONFIG_BTTX_I2S_WS_GPIO,
              .dout = I2S_GPIO_UNUSED,
              .din = CONFIG_BTTX_I2S_DIN_GPIO,
              .invert_flags =
                  {
                      .mclk_inv = false,
                      .bclk_inv = false,
                      .ws_inv = false,
                  },
          },
  };
  std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;

  ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_i2s_rx, &std_cfg), TAG,
                      "init i2s slave std");
  ESP_RETURN_ON_ERROR(i2s_channel_enable(s_i2s_rx), TAG, "enable i2s rx");

  ESP_LOGI(TAG, "I2S0 Slave RX ready (44.1kHz 16-bit stereo): BCLK=%d WS=%d DIN=%d",
           CONFIG_BTTX_I2S_BCLK_GPIO, CONFIG_BTTX_I2S_WS_GPIO,
           CONFIG_BTTX_I2S_DIN_GPIO);

  BaseType_t ok = xTaskCreatePinnedToCore(i2s_rx_task, "i2s_rx", 3072, NULL,
                                          18, NULL, 1);
  return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}

// ============================================================================
// Bluetooth Event Worker Queue & State Machine
// ============================================================================
typedef void (*work_cb_t)(uint16_t event, void *param);

typedef struct {
  uint16_t event;
  work_cb_t cb;
  void *param;
} work_msg_t;

typedef struct {
  esp_bd_addr_t bda;
  uint32_t cod;
  int8_t rssi;
  char name[ESP_BT_GAP_MAX_BDNAME_LEN + 1];
} disc_item_t;

enum {
  EVT_STACK_UP = 0x0100,
  EVT_HEARTBEAT = 0x0101,
  EVT_BT_EN_CHANGED = 0x0102,
  EVT_FORCE_REPAIR = 0x0103,
  EVT_GAP_DISC_ITEM = 0x0104,
  EVT_GAP_DISC_STOPPED = 0x0105,
};

typedef enum {
  AV_STATE_IDLE = 0,
  AV_STATE_DISABLED,
  AV_STATE_DISCOVERING,
  AV_STATE_DISCOVERED,
  AV_STATE_UNCONNECTED,
  AV_STATE_CONNECTING,
  AV_STATE_CONNECTED,
  AV_STATE_DISCONNECTING,
} av_state_t;

typedef enum {
  MEDIA_STATE_IDLE = 0,
  MEDIA_STATE_CHECKING,
  MEDIA_STATE_STARTING,
  MEDIA_STATE_STARTED,
  MEDIA_STATE_STOPPING,
} media_state_t;

static QueueHandle_t s_work_q = NULL;
static TimerHandle_t s_hb_tmr = NULL;

static volatile av_state_t s_av_state = AV_STATE_IDLE;
static volatile media_state_t s_media_state = MEDIA_STATE_IDLE;
static volatile bool s_bt_enabled = true;
static volatile bool s_pair_mode = false;

static bool s_has_peer_bda = false;
static bool s_fixed_mac = false;
static esp_bd_addr_t s_peer_bda = {0};
static esp_bd_addr_t s_disconnect_bda = {0};
static char s_peer_name[ESP_BT_GAP_MAX_BDNAME_LEN + 1] = {0};

static bool s_has_avoid_bda = false;
static esp_bd_addr_t s_avoid_bda = {0};
static bool s_repair_pending_disc = false;
static bool s_restart_discovery = false;
static int s_pair_mode_ticks = 0;

static bool s_cand_valid = false;
static esp_bd_addr_t s_cand_bda = {0};
static int8_t s_cand_rssi = -127;
static char s_cand_name[ESP_BT_GAP_MAX_BDNAME_LEN + 1] = {0};

static int s_connect_ticks = 0;
static int s_direct_fail_cnt = 0;

static char *bda_to_str(const esp_bd_addr_t bda, char *out, size_t sz) {
  if (!bda || !out || sz < 18) return out;
  snprintf(out, sz, "%02X:%02X:%02X:%02X:%02X:%02X",
           bda[0], bda[1], bda[2], bda[3], bda[4], bda[5]);
  return out;
}

static bool bda_equal(const esp_bd_addr_t a, const esp_bd_addr_t b) {
  return memcmp(a, b, ESP_BD_ADDR_LEN) == 0;
}

static bool parse_mac_str(const char *s, esp_bd_addr_t out) {
  if (!s || !s[0]) return false;
  unsigned int b[6] = {0};
  if (sscanf(s, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6 &&
      sscanf(s, "%x-%x-%x-%x-%x-%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
    return false;
  }
  for (int i = 0; i < 6; i++) {
    if (b[i] > 0xFF) return false;
    out[i] = (uint8_t)b[i];
  }
  return true;
}

static bool strcasestr_match(const char *haystack, const char *needle) {
  if (!haystack || !needle || !needle[0]) return false;
  size_t nlen = strlen(needle);
  for (const char *p = haystack; *p; p++) {
    size_t i = 0;
    while (i < nlen && p[i] &&
           tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
      i++;
    }
    if (i == nlen) return true;
  }
  return false;
}

// Match classic Bluetooth audio output devices (speakers, headphones, HiFi, car audio)
// while filtering out phones, PCs, keyboards, watches, and pure microphones.
static bool is_bt_speaker_cod(uint32_t cod) {
  uint32_t major = (cod >> 8) & 0x1F;
  uint32_t minor = (cod >> 2) & 0x3F;
  bool has_audio_or_render = (cod & ((1U << 21) | (1U << 18))) != 0;
  if (major != 0x04) {
    return false;
  }
  switch (minor) {
    case 0x01:  // Wearable Headset
    case 0x02:  // Hands-free
    case 0x05:  // Loudspeaker
    case 0x06:  // Headphones
    case 0x07:  // Portable Audio
    case 0x08:  // Car Audio
    case 0x0A:  // HiFi Audio
      return true;
    case 0x00:  // Uncategorized Audio/Video with Audio or Rendering service bit
      return has_audio_or_render;
    default:
      return false;
  }
}

static void save_peer_bda_nvs(const esp_bd_addr_t bda) {
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
    nvs_set_blob(h, NVS_KEY_BDA, bda, ESP_BD_ADDR_LEN);
    nvs_commit(h);
    nvs_close(h);
  }
}

static void erase_peer_bda_nvs(void) {
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
    nvs_erase_key(h, NVS_KEY_BDA);
    nvs_commit(h);
    nvs_close(h);
  }
}

static bool load_peer_bda_nvs(esp_bd_addr_t out) {
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
  size_t len = ESP_BD_ADDR_LEN;
  esp_err_t err = nvs_get_blob(h, NVS_KEY_BDA, out, &len);
  nvs_close(h);
  return (err == ESP_OK && len == ESP_BD_ADDR_LEN);
}

static bool work_dispatch(work_cb_t cb, uint16_t event, const void *param, size_t param_len) {
  if (!s_work_q || !cb) return false;
  work_msg_t msg = {.event = event, .cb = cb, .param = NULL};
  if (param && param_len > 0) {
    msg.param = malloc(param_len);
    if (!msg.param) return false;
    memcpy(msg.param, param, param_len);
  }
  if (xQueueSend(s_work_q, &msg, pdMS_TO_TICKS(50)) != pdTRUE) {
    free(msg.param);
    return false;
  }
  return true;
}

static void work_task(void *arg) {
  (void)arg;
  work_msg_t msg;
  for (;;) {
    if (xQueueReceive(s_work_q, &msg, portMAX_DELAY) == pdTRUE) {
      if (msg.cb) {
        msg.cb(msg.event, msg.param);
      }
      free(msg.param);
    }
  }
}

// ============================================================================
// A2DP Audio Data Callback (called by Bluedroid media task every ~7-20 ms)
// Never returns 0 while streaming — pads with silence or imperceptible +-1 LSB
// keepalive dither to keep speaker DAC/amp wide awake with zero clipped syllables.
// ============================================================================
static int32_t a2dp_data_cb(uint8_t *data, int32_t len) {
  if (!data || len <= 0) return 0;

  uint32_t got = ring_pop(data, (uint32_t)len);
  if (got < (uint32_t)len) {
    memset(data + got, 0, (uint32_t)len - got);
    s_a2dp_underruns++;
  }

#if CONFIG_BTTX_KEEPALIVE_DITHER
  // Check whether buffer is completely zero (idle silence); if so, apply
  // alternating +-1 LSB (~-90 dBFS, inaudible) so speaker amp never sleeps.
  int16_t *samples = (int16_t *)data;
  int32_t n = len / 2;
  bool all_zero = true;
  for (int32_t i = 0; i < n; i += 8) {
    if (samples[i] != 0) {
      all_zero = false;
      break;
    }
  }
  if (all_zero) {
    static int16_t s_dither = 1;
    for (int32_t i = 0; i < n; i += 2) {
      s_dither = (int16_t)-s_dither;
      samples[i] = s_dither;
      samples[i + 1] = s_dither;
    }
  }
#endif

  s_a2dp_cb_cnt++;
  return len;
}

static void start_discovery(void) {
  if (!s_bt_enabled) return;
  s_cand_valid = false;
  s_cand_rssi = -127;
  s_cand_name[0] = '\0';
  s_restart_discovery = false;
  if (s_pair_mode) {
    ESP_LOGI(TAG, "Re-pair scan: searching for any nearby Bluetooth speaker (CoD+RSSI)...");
  } else if (CONFIG_BTTX_PEER_NAME[0]) {
    ESP_LOGI(TAG, "Scanning for speaker (preferred=\"%s\", auto_any=%s)...",
             CONFIG_BTTX_PEER_NAME,
#if CONFIG_BTTX_AUTO_ANY_SPEAKER
             "ON"
#else
             "OFF"
#endif
    );
  } else {
    ESP_LOGI(TAG, "Scanning for any nearby Bluetooth speaker (CoD+RSSI)...");
  }
  s_av_state = AV_STATE_DISCOVERING;
  // 6 * 1.28 s ~= 7.7 s per inquiry cycle
  esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 6, 0);
}

static void start_connect(void) {
  if (!s_bt_enabled) return;
  if (!s_has_peer_bda) {
    start_discovery();
    return;
  }
  char bda_s[18];
  ESP_LOGI(TAG, "Connecting A2DP to %s (%s)...",
           bda_to_str(s_peer_bda, bda_s, sizeof(bda_s)),
           s_peer_name[0] ? s_peer_name : "cached");
  memcpy(s_disconnect_bda, s_peer_bda, ESP_BD_ADDR_LEN);
  s_av_state = AV_STATE_CONNECTING;
  s_connect_ticks = 0;
  esp_a2d_source_connect(s_peer_bda);
}

static bool extract_name_from_eir(const uint8_t *eir, char *out, size_t out_sz) {
  if (!eir || !out || out_sz < 2) return false;
  uint8_t nlen = 0;
  uint8_t *name = esp_bt_gap_resolve_eir_data((uint8_t *)eir, ESP_BT_EIR_TYPE_CMPL_LOCAL_NAME, &nlen);
  if (!name) {
    name = esp_bt_gap_resolve_eir_data((uint8_t *)eir, ESP_BT_EIR_TYPE_SHORT_LOCAL_NAME, &nlen);
  }
  if (!name || nlen == 0) return false;
  if (nlen >= out_sz) nlen = (uint8_t)(out_sz - 1);
  memcpy(out, name, nlen);
  out[nlen] = '\0';
  return true;
}

static void bt_sm_handler(uint16_t event, void *param);

static void bt_gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param) {
  switch (event) {
    case ESP_BT_GAP_DISC_RES_EVT: {
      disc_item_t item = {0};
      memcpy(item.bda, param->disc_res.bda, ESP_BD_ADDR_LEN);
      item.rssi = -127;
      for (int i = 0; i < param->disc_res.num_prop; i++) {
        const esp_bt_gap_dev_prop_t *p = &param->disc_res.prop[i];
        if (p->type == ESP_BT_GAP_DEV_PROP_COD && p->len >= 4) {
          item.cod = *(const uint32_t *)p->val;
        } else if (p->type == ESP_BT_GAP_DEV_PROP_RSSI && p->len >= 1) {
          item.rssi = *(const int8_t *)p->val;
        } else if (p->type == ESP_BT_GAP_DEV_PROP_EIR && p->val) {
          extract_name_from_eir((const uint8_t *)p->val, item.name, sizeof(item.name));
        } else if (p->type == ESP_BT_GAP_DEV_PROP_BDNAME && p->val && !item.name[0]) {
          size_t n = (size_t)p->len < sizeof(item.name) - 1 ? (size_t)p->len : sizeof(item.name) - 1;
          memcpy(item.name, p->val, n);
          item.name[n] = '\0';
        }
      }
      work_dispatch(bt_sm_handler, EVT_GAP_DISC_ITEM, &item, sizeof(item));
      break;
    }
    case ESP_BT_GAP_DISC_STATE_CHANGED_EVT:
      if (param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED) {
        work_dispatch(bt_sm_handler, EVT_GAP_DISC_STOPPED, NULL, 0);
      }
      break;
    case ESP_BT_GAP_AUTH_CMPL_EVT:
      if (param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) {
        ESP_LOGI(TAG, "Auth success: %s", param->auth_cmpl.device_name);
      } else {
        ESP_LOGW(TAG, "Auth failed, status=%d", param->auth_cmpl.stat);
      }
      break;
    case ESP_BT_GAP_PIN_REQ_EVT: {
      esp_bt_pin_code_t pin = {'0', '0', '0', '0'};
      esp_bt_gap_pin_reply(param->pin_req.bda, true,
                           param->pin_req.min_16_digit ? 16 : 4, pin);
      break;
    }
    case ESP_BT_GAP_CFM_REQ_EVT:
      esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
      break;
    default:
      break;
  }
}

static void bt_a2d_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param) {
  work_dispatch(bt_sm_handler, (uint16_t)event, param, sizeof(esp_a2d_cb_param_t));
}

static void heartbeat_tmr_cb(TimerHandle_t tmr) {
  (void)tmr;
  work_dispatch(bt_sm_handler, EVT_HEARTBEAT, NULL, 0);
}

static void handle_disc_item(const disc_item_t *item) {
  if (!item || s_av_state != AV_STATE_DISCOVERING || !s_bt_enabled) return;

  char bda_s[18];
  bda_to_str(item->bda, bda_s, sizeof(bda_s));
  bool is_spk = is_bt_speaker_cod(item->cod);

  if (item->name[0] || is_spk) {
    ESP_LOGI(TAG, "Found BT device: %s  cod=0x%06" PRIx32 "  rssi=%d  spk=%d  name=\"%s\"",
             bda_s, item->cod, (int)item->rssi, is_spk ? 1 : 0, item->name);
  }

  // Normal mode fast-path: immediate match on preferred speaker name.
  if (!s_pair_mode && CONFIG_BTTX_PEER_NAME[0] && item->name[0] &&
      strcasestr_match(item->name, CONFIG_BTTX_PEER_NAME)) {
    ESP_LOGI(TAG, "Matched preferred speaker \"%s\" at %s!", item->name, bda_s);
    memcpy(s_peer_bda, item->bda, ESP_BD_ADDR_LEN);
    strlcpy(s_peer_name, item->name, sizeof(s_peer_name));
    s_has_peer_bda = true;
    s_direct_fail_cnt = 0;
    s_av_state = AV_STATE_DISCOVERED;
    esp_bt_gap_cancel_discovery();
    return;
  }

#if CONFIG_BTTX_AUTO_ANY_SPEAKER
  if (!is_spk) return;

  // During active re-pair window (first 60 s), skip the previous speaker so we pick the new one.
  if (s_pair_mode && s_has_avoid_bda && bda_equal(item->bda, s_avoid_bda)) {
    ESP_LOGI(TAG, "Re-pair: skipping previous speaker %s (\"%s\")", bda_s, item->name);
    return;
  }

  if (s_cand_valid && bda_equal(item->bda, s_cand_bda)) {
    if (item->rssi > s_cand_rssi) s_cand_rssi = item->rssi;
    if (item->name[0]) strlcpy(s_cand_name, item->name, sizeof(s_cand_name));
    return;
  }

  if (!s_cand_valid || item->rssi > s_cand_rssi) {
    s_cand_valid = true;
    memcpy(s_cand_bda, item->bda, ESP_BD_ADDR_LEN);
    s_cand_rssi = item->rssi;
    strlcpy(s_cand_name, item->name, sizeof(s_cand_name));
    ESP_LOGI(TAG, "Best speaker candidate: %s (\"%s\", rssi=%d dBm)",
             bda_s, s_cand_name[0] ? s_cand_name : "unnamed", (int)s_cand_rssi);
  }
#endif
}

static void handle_disc_stopped(void) {
  if (!s_bt_enabled) {
    s_av_state = AV_STATE_DISABLED;
    return;
  }
  if (s_restart_discovery) {
    s_restart_discovery = false;
    start_discovery();
    return;
  }
  if (s_av_state == AV_STATE_DISCOVERED) {
    start_connect();
    return;
  }
  if (s_av_state == AV_STATE_DISCOVERING) {
#if CONFIG_BTTX_AUTO_ANY_SPEAKER
    if (s_cand_valid) {
      char bda_s[18];
      memcpy(s_peer_bda, s_cand_bda, ESP_BD_ADDR_LEN);
      strlcpy(s_peer_name, s_cand_name[0] ? s_cand_name : "BT-Speaker", sizeof(s_peer_name));
      s_has_peer_bda = true;
      s_direct_fail_cnt = 0;
      ESP_LOGI(TAG, "Auto-selected speaker %s (\"%s\", rssi=%d dBm)",
               bda_to_str(s_peer_bda, bda_s, sizeof(bda_s)),
               s_peer_name, (int)s_cand_rssi);
      start_connect();
      return;
    }
#endif
    ESP_LOGI(TAG, "Scan cycle finished without speaker match; retrying...");
    s_av_state = AV_STATE_UNCONNECTED;
  }
}

static void handle_force_repair(void) {
  ESP_LOGI(TAG, "Re-pair triggered! Clearing cached speaker MAC and scanning for new speaker...");

  if (s_has_peer_bda) {
    memcpy(s_avoid_bda, s_peer_bda, ESP_BD_ADDR_LEN);
    memcpy(s_disconnect_bda, s_peer_bda, ESP_BD_ADDR_LEN);
    s_has_avoid_bda = true;
  }

  erase_peer_bda_nvs();
  s_has_peer_bda = false;
  s_fixed_mac = false;
  s_direct_fail_cnt = 0;
  s_peer_name[0] = '\0';
  s_cand_valid = false;

  s_bt_enabled = true;
  s_pair_mode = true;
  s_pair_mode_ticks = 0;
  s_repair_pending_disc = false;

  if (s_av_state == AV_STATE_CONNECTED) {
    if (s_media_state == MEDIA_STATE_STARTED || s_media_state == MEDIA_STATE_STARTING) {
      s_repair_pending_disc = true;
      s_media_state = MEDIA_STATE_STOPPING;
      esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_SUSPEND);
    } else {
      s_av_state = AV_STATE_DISCONNECTING;
      s_connect_ticks = 0;
      esp_a2d_source_disconnect(s_disconnect_bda);
    }
  } else if (s_av_state == AV_STATE_CONNECTING) {
    s_av_state = AV_STATE_DISCONNECTING;
    s_connect_ticks = 0;
    esp_a2d_source_disconnect(s_disconnect_bda);
  } else if (s_av_state == AV_STATE_DISCOVERING) {
    s_restart_discovery = true;
    esp_bt_gap_cancel_discovery();
  } else {
    s_media_state = MEDIA_STATE_IDLE;
    start_discovery();
  }
}

static void handle_bt_en_change(bool enabled) {
  if (enabled == s_bt_enabled) return;
  s_bt_enabled = enabled;
  ESP_LOGI(TAG, "BT_EN changed -> %s", enabled ? "ON (wireless)" : "OFF (wired AUX)");

  if (!enabled) {
    s_pair_mode = false;
    s_repair_pending_disc = false;
    s_restart_discovery = false;
    if (s_av_state == AV_STATE_DISCOVERING) {
      esp_bt_gap_cancel_discovery();
      s_av_state = AV_STATE_DISABLED;
    } else if (s_av_state == AV_STATE_CONNECTED) {
      if (s_media_state == MEDIA_STATE_STARTED || s_media_state == MEDIA_STATE_STARTING) {
        s_media_state = MEDIA_STATE_STOPPING;
        esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_SUSPEND);
      } else {
        s_av_state = AV_STATE_DISCONNECTING;
        s_connect_ticks = 0;
        esp_a2d_source_disconnect(s_disconnect_bda);
      }
    } else if (s_av_state == AV_STATE_CONNECTING) {
      s_av_state = AV_STATE_DISCONNECTING;
      s_connect_ticks = 0;
      esp_a2d_source_disconnect(s_disconnect_bda);
    } else {
      s_av_state = AV_STATE_DISABLED;
    }
    s_media_state = MEDIA_STATE_IDLE;
  } else {
    s_direct_fail_cnt = 0;
    s_av_state = AV_STATE_UNCONNECTED;
    start_connect();
  }
}

static void bt_sm_handler(uint16_t event, void *param) {
  if (event == EVT_STACK_UP) {
    esp_bt_gap_set_device_name(CONFIG_BTTX_LOCAL_NAME);
    esp_bt_gap_register_callback(bt_gap_cb);

    esp_a2d_source_init();
    esp_a2d_register_callback(bt_a2d_cb);
    esp_a2d_source_register_data_callback(a2dp_data_cb);

    // Non-connectable/non-discoverable so only this board initiates connections.
    esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);

    if (parse_mac_str(CONFIG_BTTX_PEER_MAC, s_peer_bda)) {
      s_has_peer_bda = true;
      s_fixed_mac = true;
      char bda_s[18];
      ESP_LOGI(TAG, "Using fixed speaker MAC: %s", bda_to_str(s_peer_bda, bda_s, sizeof(bda_s)));
    } else if (load_peer_bda_nvs(s_peer_bda)) {
      s_has_peer_bda = true;
      char bda_s[18];
      ESP_LOGI(TAG, "Loaded cached speaker MAC from NVS: %s", bda_to_str(s_peer_bda, bda_s, sizeof(bda_s)));
    }

    s_hb_tmr = xTimerCreate("bt_hb", pdMS_TO_TICKS(2000), pdTRUE, NULL, heartbeat_tmr_cb);
    if (s_hb_tmr) xTimerStart(s_hb_tmr, 0);

    if (s_bt_enabled) {
      start_connect();
    } else {
      s_av_state = AV_STATE_DISABLED;
      ESP_LOGI(TAG, "BT_EN is LOW at boot — staying idle (wired AUX mode)");
    }
    return;
  }

  if (event == EVT_BT_EN_CHANGED) {
    bool en = param ? (*(bool *)param) : true;
    handle_bt_en_change(en);
    return;
  }

  if (event == EVT_FORCE_REPAIR) {
    handle_force_repair();
    return;
  }

  if (event == EVT_GAP_DISC_ITEM) {
    handle_disc_item((const disc_item_t *)param);
    return;
  }

  if (event == EVT_GAP_DISC_STOPPED) {
    handle_disc_stopped();
    return;
  }

  esp_a2d_cb_param_t *a2d = (esp_a2d_cb_param_t *)param;

  if (event == ESP_A2D_CONNECTION_STATE_EVT && a2d) {
    esp_a2d_connection_state_t st = a2d->conn_stat.state;
    if (st == ESP_A2D_CONNECTION_STATE_CONNECTED) {
      char bda_s[18];
      memcpy(s_peer_bda, a2d->conn_stat.remote_bda, ESP_BD_ADDR_LEN);
      memcpy(s_disconnect_bda, s_peer_bda, ESP_BD_ADDR_LEN);
      s_has_peer_bda = true;
      s_direct_fail_cnt = 0;
      s_pair_mode = false;
      s_has_avoid_bda = false;
      s_repair_pending_disc = false;
      save_peer_bda_nvs(s_peer_bda);
      ESP_LOGI(TAG, "A2DP CONNECTED to %s (cached in NVS)",
               bda_to_str(s_peer_bda, bda_s, sizeof(bda_s)));
      if (!s_bt_enabled) {
        s_av_state = AV_STATE_DISCONNECTING;
        s_connect_ticks = 0;
        esp_a2d_source_disconnect(s_disconnect_bda);
      } else {
        s_av_state = AV_STATE_CONNECTED;
        s_media_state = MEDIA_STATE_CHECKING;
        ring_reset();
        esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
      }
    } else if (st == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
      ESP_LOGW(TAG, "A2DP DISCONNECTED (disc_rsn=%d)", (int)a2d->conn_stat.disc_rsn);
      s_media_state = MEDIA_STATE_IDLE;
      s_repair_pending_disc = false;
      if (!s_bt_enabled) {
        s_av_state = AV_STATE_DISABLED;
      } else if (s_pair_mode) {
        s_has_peer_bda = false;
        start_discovery();
      } else {
        if (s_av_state == AV_STATE_CONNECTING) {
          s_direct_fail_cnt++;
        }
        s_av_state = AV_STATE_UNCONNECTED;
      }
    }
    return;
  }

  if (event == ESP_A2D_MEDIA_CTRL_ACK_EVT && a2d) {
    esp_a2d_media_ctrl_t cmd = a2d->media_ctrl_stat.cmd;
    esp_a2d_media_ctrl_ack_t status = a2d->media_ctrl_stat.status;
    if (cmd == ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY) {
      if (status == ESP_A2D_MEDIA_CTRL_ACK_SUCCESS && s_av_state == AV_STATE_CONNECTED && s_bt_enabled && !s_repair_pending_disc) {
        ESP_LOGI(TAG, "A2DP media ready -> starting continuous stream...");
        s_media_state = MEDIA_STATE_STARTING;
        esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_START);
      } else {
        s_media_state = MEDIA_STATE_IDLE;
      }
    } else if (cmd == ESP_A2D_MEDIA_CTRL_START) {
      if (status == ESP_A2D_MEDIA_CTRL_ACK_SUCCESS) {
        ESP_LOGI(TAG, "A2DP media STREAMING (permanent keepalive active)");
        s_media_state = MEDIA_STATE_STARTED;
      } else {
        ESP_LOGW(TAG, "A2DP media start failed (status=%d), will retry", (int)status);
        s_media_state = MEDIA_STATE_IDLE;
      }
    } else if (cmd == ESP_A2D_MEDIA_CTRL_SUSPEND) {
      s_media_state = MEDIA_STATE_IDLE;
      if ((!s_bt_enabled || s_repair_pending_disc) && s_av_state == AV_STATE_CONNECTED) {
        s_repair_pending_disc = false;
        s_av_state = AV_STATE_DISCONNECTING;
        s_connect_ticks = 0;
        esp_a2d_source_disconnect(s_disconnect_bda);
      }
    }
    return;
  }

  if (event == EVT_HEARTBEAT) {
    if (!s_bt_enabled) {
      if (s_av_state == AV_STATE_CONNECTED || s_av_state == AV_STATE_CONNECTING) {
        s_av_state = AV_STATE_DISCONNECTING;
        s_connect_ticks = 0;
        esp_a2d_source_disconnect(s_disconnect_bda);
      }
      return;
    }

    if (s_pair_mode) {
      s_pair_mode_ticks++;
      if (s_has_avoid_bda && s_pair_mode_ticks >= 30) {  // 60 seconds
        ESP_LOGI(TAG, "Re-pair 60s window elapsed; allowing previous speaker too if still nearby");
        s_has_avoid_bda = false;
      }
    }

    switch (s_av_state) {
      case AV_STATE_UNCONNECTED:
        if (s_pair_mode || !s_has_peer_bda) {
          start_discovery();
        } else if (!s_fixed_mac && s_direct_fail_cnt >= 3) {
          ESP_LOGW(TAG, "Direct reconnect failed %d times; scanning for speakers...", s_direct_fail_cnt);
          s_direct_fail_cnt = 0;
          start_discovery();
        } else {
          start_connect();
        }
        break;
      case AV_STATE_CONNECTING:
        if (++s_connect_ticks >= 6) {  // 12 seconds timeout
          ESP_LOGW(TAG, "Connect timeout; retrying...");
          s_direct_fail_cnt++;
          s_av_state = AV_STATE_UNCONNECTED;
        }
        break;
      case AV_STATE_CONNECTED:
        if (s_media_state == MEDIA_STATE_IDLE && !s_repair_pending_disc) {
          s_media_state = MEDIA_STATE_CHECKING;
          esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
        } else if (s_media_state == MEDIA_STATE_STARTED) {
          static int s_log_div = 0;
          if (++s_log_div >= 15) {  // log health every ~30 s
            s_log_div = 0;
            ESP_LOGI(TAG, "streaming ok: ring=%u B, i2s_rx=%lu KB, a2dp_cb=%lu, underrun=%lu",
                     (unsigned)ring_avail(), (unsigned long)(s_i2s_rx_bytes / 1024),
                     (unsigned long)s_a2dp_cb_cnt, (unsigned long)s_a2dp_underruns);
          }
        }
        break;
      case AV_STATE_DISCONNECTING:
        if (++s_connect_ticks >= 4) {
          if (!s_bt_enabled) {
            s_av_state = AV_STATE_DISABLED;
          } else if (s_pair_mode) {
            start_discovery();
          } else {
            s_av_state = AV_STATE_UNCONNECTED;
          }
        }
        break;
      default:
        break;
    }
  }
}

// ============================================================================
// BT_EN Pulse/Switch Monitor, BOOT Re-pair Button & Status LED Task (20 ms tick)
// ============================================================================
static bool read_bt_en_pin(void) {
#if CONFIG_BTTX_ENABLE_GPIO >= 0
  return gpio_get_level(CONFIG_BTTX_ENABLE_GPIO) != 0;
#else
  return true;
#endif
}

static bool read_pair_btn_pressed(void) {
#if CONFIG_BTTX_PAIR_BTN_GPIO >= 0
  return gpio_get_level(CONFIG_BTTX_PAIR_BTN_GPIO) == 0;
#else
  return false;
#endif
}

static void monitor_led_task(void *arg) {
  (void)arg;
  // 20 ms sampling -> 50 ticks/sec
  enum {
    POLL_MS = 20,
    PULSE_LOW_MIN = 2,    // 40 ms
    PULSE_LOW_MAX = 16,   // 320 ms (master sends ~120 ms)
    PULSE_GAP_MIN = 2,    // 40 ms
    PULSE_GAP_MAX = 20,   // 400 ms (master sends ~120 ms)
    OFF_DEBOUNCE = 30,    // 600 ms sustained LOW -> wired AUX
    ON_DEBOUNCE = 15,     // 300 ms sustained HIGH -> BT ON
    BTN_HOLD_TICKS = 100, // 2000 ms BOOT button hold -> re-pair
  };

  bool last_stable_en = s_bt_enabled;
  bool prev_raw = read_bt_en_pin();
  int same_ticks = 0;
  int pulse_stage = 0;     // 0=idle, 1=got 1st LOW->HIGH, 2=in 2nd LOW
  int high_gap_ticks = 0;

  int btn_low_ticks = 0;
  bool btn_fired = false;
  int led_tick = 0;

  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(POLL_MS));

    // 1) Monitor BT_EN pin: sustained level switches wireless/wired; double short LOW pulse triggers re-pair.
    bool cur = read_bt_en_pin();
    if (cur != prev_raw) {
      if (cur) {
        // Rising edge (LOW -> HIGH)
        if (same_ticks >= PULSE_LOW_MIN && same_ticks <= PULSE_LOW_MAX) {
          if (pulse_stage == 0) {
            pulse_stage = 1;
            high_gap_ticks = 0;
          } else if (pulse_stage == 2) {
            pulse_stage = 0;
            last_stable_en = true;
            ESP_LOGI(TAG, "BT_EN double-pulse detected -> triggering speaker re-pair");
            work_dispatch(bt_sm_handler, EVT_FORCE_REPAIR, NULL, 0);
          } else {
            pulse_stage = 0;
          }
        } else {
          pulse_stage = 0;
        }
      } else {
        // Falling edge (HIGH -> LOW)
        if (pulse_stage == 1 && high_gap_ticks >= PULSE_GAP_MIN && high_gap_ticks <= PULSE_GAP_MAX) {
          pulse_stage = 2;
        } else {
          pulse_stage = 0;
        }
      }
      prev_raw = cur;
      same_ticks = 1;
    } else {
      if (same_ticks < 10000) same_ticks++;
      if (pulse_stage == 1) {
        if (++high_gap_ticks > PULSE_GAP_MAX) {
          pulse_stage = 0;
        }
      } else if (pulse_stage == 2 && same_ticks > PULSE_LOW_MAX) {
        pulse_stage = 0;
      }

      if (!cur && last_stable_en && same_ticks >= OFF_DEBOUNCE) {
        last_stable_en = false;
        bool en = false;
        work_dispatch(bt_sm_handler, EVT_BT_EN_CHANGED, &en, sizeof(en));
      } else if (cur && !last_stable_en && same_ticks >= ON_DEBOUNCE) {
        last_stable_en = true;
        bool en = true;
        work_dispatch(bt_sm_handler, EVT_BT_EN_CHANGED, &en, sizeof(en));
      }
    }

    // 2) Monitor onboard BOOT button (hold 2 s -> re-pair)
    if (read_pair_btn_pressed()) {
      if (btn_low_ticks < BTN_HOLD_TICKS) {
        btn_low_ticks++;
      } else if (!btn_fired) {
        btn_fired = true;
        last_stable_en = true;
        ESP_LOGI(TAG, "BOOT button held 2s -> triggering speaker re-pair");
        work_dispatch(bt_sm_handler, EVT_FORCE_REPAIR, NULL, 0);
      }
    } else {
      btn_low_ticks = 0;
      btn_fired = false;
    }

    // 3) Status LED patterns (GPIO2)
#if CONFIG_BTTX_LED_GPIO >= 0
    led_tick++;
    int level = 0;
    if (!s_bt_enabled || s_av_state == AV_STATE_DISABLED) {
      // Slow blink (0.2 s ON every 2 s): wired AUX mode (BT disabled)
      level = ((led_tick % 100) < 10) ? 1 : 0;
    } else if (s_av_state == AV_STATE_CONNECTED && s_media_state == MEDIA_STATE_STARTED) {
      // Solid ON: connected & streaming
      level = 1;
    } else if (s_pair_mode) {
      // Fast double-blink every 1 s: universal re-pair search mode
      int ph = led_tick % 50;
      level = (ph < 4 || (ph >= 8 && ph < 12)) ? 1 : 0;
    } else {
      // Uniform fast blink (0.2 s ON / 0.2 s OFF): normal scan or reconnect
      level = ((led_tick / 10) & 1);
    }
    gpio_set_level(CONFIG_BTTX_LED_GPIO, level);
#endif
  }
}

void app_main(void) {
  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ret = nvs_flash_init();
  }
  ESP_ERROR_CHECK(ret);

#if CONFIG_BTTX_ENABLE_GPIO >= 0
  gpio_config_t en_cfg = {
      .pin_bit_mask = 1ULL << CONFIG_BTTX_ENABLE_GPIO,
      .mode = GPIO_MODE_INPUT,
      .pull_up_en = GPIO_PULLUP_ENABLE,
      .pull_down_en = GPIO_PULLDOWN_DISABLE,
      .intr_type = GPIO_INTR_DISABLE,
  };
  gpio_config(&en_cfg);
  s_bt_enabled = read_bt_en_pin();
#else
  s_bt_enabled = true;
#endif

#if CONFIG_BTTX_PAIR_BTN_GPIO >= 0
  gpio_config_t btn_cfg = {
      .pin_bit_mask = 1ULL << CONFIG_BTTX_PAIR_BTN_GPIO,
      .mode = GPIO_MODE_INPUT,
      .pull_up_en = GPIO_PULLUP_ENABLE,
      .pull_down_en = GPIO_PULLDOWN_DISABLE,
      .intr_type = GPIO_INTR_DISABLE,
  };
  gpio_config(&btn_cfg);
#endif

#if CONFIG_BTTX_LED_GPIO >= 0
  gpio_config_t led_cfg = {
      .pin_bit_mask = 1ULL << CONFIG_BTTX_LED_GPIO,
      .mode = GPIO_MODE_OUTPUT,
      .pull_up_en = GPIO_PULLUP_DISABLE,
      .pull_down_en = GPIO_PULLDOWN_DISABLE,
      .intr_type = GPIO_INTR_DISABLE,
  };
  gpio_config(&led_cfg);
  gpio_set_level(CONFIG_BTTX_LED_GPIO, 0);
#endif

  ESP_LOGI(TAG, "Voice-Box BT A2DP TX starting (preferred=\"%s\", auto_any=%s, BT_EN=%s)",
           CONFIG_BTTX_PEER_NAME,
#if CONFIG_BTTX_AUTO_ANY_SPEAKER
           "ON",
#else
           "OFF",
#endif
           s_bt_enabled ? "HIGH/ON" : "LOW/OFF");

  // Start I2S Slave RX first so audio ring buffer is live as soon as S3 clocks run.
  ESP_ERROR_CHECK(init_i2s_slave());

  // Classic BT only — release BLE controller RAM.
  ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_BLE));

  esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_bt_controller_init(&bt_cfg));
  ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT));

  esp_bluedroid_config_t bluedroid_cfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_bluedroid_init_with_cfg(&bluedroid_cfg));
  ESP_ERROR_CHECK(esp_bluedroid_enable());

  // "Just Works" SSP for headless automatic pairing with speakers.
  esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_NONE;
  esp_bt_gap_set_security_param(ESP_BT_SP_IOCAP_MODE, &iocap, sizeof(uint8_t));
  esp_bt_pin_code_t default_pin = {'0', '0', '0', '0'};
  esp_bt_gap_set_pin(ESP_BT_PIN_TYPE_FIXED, 4, default_pin);

  char own_bda[18];
  ESP_LOGI(TAG, "Own BT MAC: %s", bda_to_str(esp_bt_dev_get_address(), own_bda, sizeof(own_bda)));

  s_work_q = xQueueCreate(32, sizeof(work_msg_t));
  configASSERT(s_work_q != NULL);
  xTaskCreatePinnedToCore(work_task, "bt_work", 4096, NULL, 10, NULL, 0);
  xTaskCreate(monitor_led_task, "bt_mon", 2048, NULL, 4, NULL);

  work_dispatch(bt_sm_handler, EVT_STACK_UP, NULL, 0);
}
