// Voice-Box Custom Bluetooth A2DP Source Transmitter (MINI D1 ESP32, ESP32-D0WDQ6)
// Receives fixed 44.1 kHz / 16-bit / Stereo I2S Slave audio from ESP32-S3 master
// and streams continuously over Classic Bluetooth BR/EDR A2DP to Harman Kardon Onyx Studio 7.
//
// Features:
//  - Auto-connect on power-up (direct MAC or name-scan with NVS MAC caching)
//  - Auto-reconnect on link loss; A2DP media stream stays permanently STARTED
//  - Continuous silence / imperceptible +-1 LSB keepalive dither -> zero sleep & zero clipped first word
//  - BT_EN input (GPIO32, internal pull-up): HIGH = Bluetooth active, LOW = cleanly disconnect for wired AUX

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
// between ESP32-S3 and MINI D1 ESP32 without accumulating latency.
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

enum {
  EVT_STACK_UP = 0x0100,
  EVT_HEARTBEAT = 0x0101,
  EVT_BT_EN_CHANGED = 0x0102,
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

static av_state_t s_av_state = AV_STATE_IDLE;
static media_state_t s_media_state = MEDIA_STATE_IDLE;
static bool s_bt_enabled = true;
static bool s_has_peer_bda = false;
static bool s_fixed_mac = false;
static esp_bd_addr_t s_peer_bda = {0};
static char s_peer_name[ESP_BT_GAP_MAX_BDNAME_LEN + 1] = {0};
static int s_connect_ticks = 0;
static int s_direct_fail_cnt = 0;

static char *bda_to_str(const esp_bd_addr_t bda, char *out, size_t sz) {
  if (!bda || !out || sz < 18) return out;
  snprintf(out, sz, "%02X:%02X:%02X:%02X:%02X:%02X",
           bda[0], bda[1], bda[2], bda[3], bda[4], bda[5]);
  return out;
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

static void save_peer_bda_nvs(const esp_bd_addr_t bda) {
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
    nvs_set_blob(h, NVS_KEY_BDA, bda, ESP_BD_ADDR_LEN);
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
  ESP_LOGI(TAG, "Scanning for Bluetooth speaker matching \"%s\"...", CONFIG_BTTX_PEER_NAME);
  s_av_state = AV_STATE_DISCOVERING;
  esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 10, 0);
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

static void handle_gap_disc_res(const esp_bt_gap_cb_param_t *param) {
  if (s_av_state != AV_STATE_DISCOVERING || !s_bt_enabled) return;

  char bda_s[18];
  bda_to_str(param->disc_res.bda, bda_s, sizeof(bda_s));

  char name[ESP_BT_GAP_MAX_BDNAME_LEN + 1] = {0};
  uint32_t cod = 0;
  for (int i = 0; i < param->disc_res.num_prop; i++) {
    const esp_bt_gap_dev_prop_t *p = &param->disc_res.prop[i];
    if (p->type == ESP_BT_GAP_DEV_PROP_COD && p->len >= 4) {
      cod = *(const uint32_t *)p->val;
    } else if (p->type == ESP_BT_GAP_DEV_PROP_EIR && p->val) {
      extract_name_from_eir((const uint8_t *)p->val, name, sizeof(name));
    } else if (p->type == ESP_BT_GAP_DEV_PROP_BDNAME && p->val && !name[0]) {
      size_t n = (size_t)p->len < sizeof(name) - 1 ? (size_t)p->len : sizeof(name) - 1;
      memcpy(name, p->val, n);
      name[n] = '\0';
    }
  }

  if (name[0]) {
    ESP_LOGI(TAG, "Found BT device: %s  cod=0x%06" PRIx32 "  name=\"%s\"", bda_s, cod, name);
  }
  if (name[0] && strcasestr_match(name, CONFIG_BTTX_PEER_NAME)) {
    ESP_LOGI(TAG, "Matched target speaker \"%s\" at %s!", name, bda_s);
    memcpy(s_peer_bda, param->disc_res.bda, ESP_BD_ADDR_LEN);
    strlcpy(s_peer_name, name, sizeof(s_peer_name));
    s_has_peer_bda = true;
    s_direct_fail_cnt = 0;
    s_av_state = AV_STATE_DISCOVERED;
    esp_bt_gap_cancel_discovery();
  }
}

static void bt_sm_handler(uint16_t event, void *param);

static void bt_gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param) {
  switch (event) {
    case ESP_BT_GAP_DISC_RES_EVT:
      handle_gap_disc_res(param);
      break;
    case ESP_BT_GAP_DISC_STATE_CHANGED_EVT:
      if (param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED) {
        if (!s_bt_enabled) {
          s_av_state = AV_STATE_DISABLED;
        } else if (s_av_state == AV_STATE_DISCOVERED) {
          start_connect();
        } else if (s_av_state == AV_STATE_DISCOVERING) {
          ESP_LOGI(TAG, "Scan cycle finished without match; retrying...");
          s_av_state = AV_STATE_UNCONNECTED;
        }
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

static void handle_bt_en_change(bool enabled) {
  if (enabled == s_bt_enabled) return;
  s_bt_enabled = enabled;
  ESP_LOGI(TAG, "BT_EN changed -> %s", enabled ? "ON (wireless)" : "OFF (wired AUX)");

  if (!enabled) {
    if (s_av_state == AV_STATE_DISCOVERING) {
      esp_bt_gap_cancel_discovery();
      s_av_state = AV_STATE_DISABLED;
    } else if (s_av_state == AV_STATE_CONNECTED) {
      if (s_media_state == MEDIA_STATE_STARTED || s_media_state == MEDIA_STATE_STARTING) {
        s_media_state = MEDIA_STATE_STOPPING;
        esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_SUSPEND);
      } else {
        s_av_state = AV_STATE_DISCONNECTING;
        esp_a2d_source_disconnect(s_peer_bda);
      }
    } else if (s_av_state == AV_STATE_CONNECTING) {
      s_av_state = AV_STATE_DISCONNECTING;
      esp_a2d_source_disconnect(s_peer_bda);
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

  esp_a2d_cb_param_t *a2d = (esp_a2d_cb_param_t *)param;

  if (event == ESP_A2D_CONNECTION_STATE_EVT && a2d) {
    esp_a2d_connection_state_t st = a2d->conn_stat.state;
    if (st == ESP_A2D_CONNECTION_STATE_CONNECTED) {
      char bda_s[18];
      memcpy(s_peer_bda, a2d->conn_stat.remote_bda, ESP_BD_ADDR_LEN);
      s_has_peer_bda = true;
      s_direct_fail_cnt = 0;
      save_peer_bda_nvs(s_peer_bda);
      ESP_LOGI(TAG, "A2DP CONNECTED to %s", bda_to_str(s_peer_bda, bda_s, sizeof(bda_s)));
      if (!s_bt_enabled) {
        s_av_state = AV_STATE_DISCONNECTING;
        esp_a2d_source_disconnect(s_peer_bda);
      } else {
        s_av_state = AV_STATE_CONNECTED;
        s_media_state = MEDIA_STATE_CHECKING;
        ring_reset();
        esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
      }
    } else if (st == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
      ESP_LOGW(TAG, "A2DP DISCONNECTED (disc_rsn=%d)", (int)a2d->conn_stat.disc_rsn);
      s_media_state = MEDIA_STATE_IDLE;
      if (!s_bt_enabled) {
        s_av_state = AV_STATE_DISABLED;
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
      if (status == ESP_A2D_MEDIA_CTRL_ACK_SUCCESS && s_av_state == AV_STATE_CONNECTED && s_bt_enabled) {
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
      if (!s_bt_enabled && s_av_state == AV_STATE_CONNECTED) {
        s_av_state = AV_STATE_DISCONNECTING;
        esp_a2d_source_disconnect(s_peer_bda);
      }
    }
    return;
  }

  if (event == EVT_HEARTBEAT) {
    if (!s_bt_enabled) {
      if (s_av_state == AV_STATE_CONNECTED || s_av_state == AV_STATE_CONNECTING) {
        s_av_state = AV_STATE_DISCONNECTING;
        esp_a2d_source_disconnect(s_peer_bda);
      }
      return;
    }

    switch (s_av_state) {
      case AV_STATE_UNCONNECTED:
        if (!s_fixed_mac && s_has_peer_bda && s_direct_fail_cnt >= 3) {
          ESP_LOGW(TAG, "Direct reconnect failed %d times; scanning by name...", s_direct_fail_cnt);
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
        if (s_media_state == MEDIA_STATE_IDLE) {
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
          s_av_state = s_bt_enabled ? AV_STATE_UNCONNECTED : AV_STATE_DISABLED;
        }
        break;
      default:
        break;
    }
  }
}

// ============================================================================
// BT_EN Monitor & Status LED Task
// ============================================================================
static bool read_bt_en_pin(void) {
#if CONFIG_BTTX_ENABLE_GPIO >= 0
  return gpio_get_level(CONFIG_BTTX_ENABLE_GPIO) != 0;
#else
  return true;
#endif
}

static void monitor_led_task(void *arg) {
  (void)arg;
  bool last_pin = s_bt_enabled;
  int debounce = 0;
  int led_tick = 0;

  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(100));

    bool cur = read_bt_en_pin();
    if (cur != last_pin) {
      if (++debounce >= 3) {  // 300 ms debounce
        last_pin = cur;
        debounce = 0;
        work_dispatch(bt_sm_handler, EVT_BT_EN_CHANGED, &cur, sizeof(cur));
      }
    } else {
      debounce = 0;
    }

#if CONFIG_BTTX_LED_GPIO >= 0
    led_tick++;
    int level = 0;
    if (!s_bt_enabled || s_av_state == AV_STATE_DISABLED) {
      // Slow blink (200 ms ON every 2 s): wired AUX mode (BT disabled)
      level = ((led_tick % 20) < 2) ? 1 : 0;
    } else if (s_av_state == AV_STATE_CONNECTED && s_media_state == MEDIA_STATE_STARTED) {
      // Solid ON: connected & streaming
      level = 1;
    } else {
      // Fast blink (200 ms): scanning or connecting
      level = ((led_tick / 2) & 1);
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

  ESP_LOGI(TAG, "Voice-Box MINI D1 BT A2DP TX starting (target=\"%s\", BT_EN=%s)",
           CONFIG_BTTX_PEER_NAME, s_bt_enabled ? "HIGH/ON" : "LOW/OFF");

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

  s_work_q = xQueueCreate(24, sizeof(work_msg_t));
  configASSERT(s_work_q != NULL);
  xTaskCreatePinnedToCore(work_task, "bt_work", 4096, NULL, 10, NULL, 0);
  xTaskCreate(monitor_led_task, "bt_mon", 2048, NULL, 4, NULL);

  work_dispatch(bt_sm_handler, EVT_STACK_UP, NULL, 0);
}
