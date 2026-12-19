#include <string.h>
#include <stdio.h>
#include "esp_http_server.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "http_extra.h"
#include "ota_update.h"
#include "voice_config.h"
#include "esp_http_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
static const char *TAG="http_extra";
static esp_err_t status_get(httpd_req_t *req){
  wifi_ap_record_t ap; char ssid[33]=""; int rssi=0;
  if(esp_wifi_sta_get_ap_info(&ap)==ESP_OK){memcpy(ssid,ap.ssid,32);rssi=ap.rssi;}
  esp_netif_ip_info_t ip; char ips[16]="0.0.0.0";
  esp_netif_t *n=esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  if(n&&esp_netif_get_ip_info(n,&ip)==ESP_OK) snprintf(ips,sizeof(ips),IPSTR,IP2STR(&ip.ip));
  int gw=0;
  char gwurl[192]; snprintf(gwurl,sizeof(gwurl),"%s/health",voice_config_get_url());
  esp_http_client_config_t c={.url=gwurl,.timeout_ms=2000};
  esp_http_client_handle_t h=esp_http_client_init(&c);
  if(h){ if(esp_http_client_perform(h)==ESP_OK&&esp_http_client_get_status_code(h)==200) gw=1; esp_http_client_cleanup(h); }
  char body[320];
  int len=snprintf(body,sizeof(body),"{\"fw\":\"%s\",\"ip\":\"%s\",\"ssid\":\"%s\",\"rssi\":%d,\"gateway_ok\":%s,\"uptime_s\":%lld,\"heap\":%lu}",
    ota_running_version(),ips,ssid,rssi,gw?"true":"false",esp_timer_get_time()/1000000,(unsigned long)esp_get_free_heap_size());
  httpd_resp_set_type(req,"application/json");
  return httpd_resp_send(req,body,len);
}
static esp_err_t reboot_post(httpd_req_t *req){
  httpd_resp_set_type(req,"application/json");
  httpd_resp_sendstr(req,"{\"ok\":true,\"rebooting\":true}");
  vTaskDelay(pdMS_TO_TICKS(500));
  esp_restart();
  return ESP_OK;
}
static esp_err_t wifi_post(httpd_req_t *req){
  httpd_resp_set_type(req,"application/json");
  return httpd_resp_sendstr(req,"{\"ok\":false,\"use\":\"POST https:///api/wifi on the box HTTPS port with X-Canlink-Provision: 1\"}");
}
static void start_task(void *arg){
  vTaskDelay(pdMS_TO_TICKS(15000));
  httpd_config_t cfg=HTTPD_DEFAULT_CONFIG();
  cfg.server_port=80; cfg.max_open_sockets=4; cfg.lru_purge_enable=true;
  httpd_handle_t srv=NULL;
  if(httpd_start(&srv,&cfg)!=ESP_OK){ESP_LOGE(TAG,"httpd 80 start failed");vTaskDelete(NULL);return;}
  httpd_uri_t u1={.uri="/api/status",.method=HTTP_GET,.handler=status_get};
  httpd_uri_t u2={.uri="/api/reboot",.method=HTTP_POST,.handler=reboot_post};
  httpd_uri_t u3={.uri="/api/wifi",.method=HTTP_POST,.handler=wifi_post};
  httpd_register_uri_handler(srv,&u1);
  httpd_register_uri_handler(srv,&u2);
  httpd_register_uri_handler(srv,&u3);
  ESP_LOGI(TAG,"plain HTTP listening on 80");
  vTaskDelete(NULL);
}
void http_extra_start(void){
  xTaskCreate(start_task,"http_extra",6144,NULL,5,NULL);
}
