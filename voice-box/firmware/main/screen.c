#include "screen.h"
#include <string.h>
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
static const char *TAG="screen";
#define PIN_CS 10
#define PIN_RST 8
#define PIN_DC 9
#define PIN_MOSI 11
#define PIN_SCK 12
#define PIN_BL 17
#define PIN_TSCL 21
#define PIN_TSDA 18
#define PIN_TINT 14
#define PIN_TRST 13
static spi_device_handle_t s_spi;
static i2c_master_bus_handle_t s_i2c;
static i2c_master_dev_handle_t s_touch;
static void cmd(uint8_t c){ gpio_set_level(PIN_DC,0); spi_transaction_t t={.length=8,.tx_buffer=&c}; spi_device_polling_transmit(s_spi,&t); }
static void dat(const uint8_t *d,int n){ if(!n)return; gpio_set_level(PIN_DC,1); spi_transaction_t t={.length=n*8,.tx_buffer=d}; spi_device_polling_transmit(s_spi,&t); }
static void dat1(uint8_t d){ dat(&d,1); }
static void window(int x,int y,int w,int h){
  uint8_t b[4]; cmd(0x2A); b[0]=x>>8;b[1]=x;b[2]=(x+w-1)>>8;b[3]=x+w-1; dat(b,4);
  cmd(0x2B); b[0]=y>>8;b[1]=y;b[2]=(y+h-1)>>8;b[3]=y+h-1; dat(b,4); cmd(0x2C);
}
bool screen_init(void){
  gpio_config_t io={.pin_bit_mask=(1ULL<<PIN_CS)|(1ULL<<PIN_RST)|(1ULL<<PIN_DC)|(1ULL<<PIN_BL)|(1ULL<<PIN_TRST),.mode=GPIO_MODE_OUTPUT};
  gpio_config(&io);
  gpio_set_level(PIN_BL,1); gpio_set_level(PIN_CS,1); gpio_set_level(PIN_TRST,1);
  spi_bus_config_t bus={.mosi_io_num=PIN_MOSI,.miso_io_num=-1,.sclk_io_num=PIN_SCK,.quadwp_io_num=-1,.quadhd_io_num=-1,.max_transfer_sz=SCREEN_W*2*32};
  if(spi_bus_initialize(SPI2_HOST,&bus,SPI_DMA_CH_AUTO)!=ESP_OK){ESP_LOGE(TAG,"spi bus fail");return false;}
  spi_device_interface_config_t dev={.clock_speed_hz=40*1000*1000,.mode=0,.spics_io_num=PIN_CS,.queue_size=4};
  if(spi_bus_add_device(SPI2_HOST,&dev,&s_spi)!=ESP_OK){ESP_LOGE(TAG,"spi dev fail");return false;}
  gpio_set_level(PIN_RST,0); vTaskDelay(pdMS_TO_TICKS(20)); gpio_set_level(PIN_RST,1); vTaskDelay(pdMS_TO_TICKS(120));
  cmd(0x01); vTaskDelay(pdMS_TO_TICKS(120));           // SWRESET
  cmd(0x11); vTaskDelay(pdMS_TO_TICKS(120));           // SLPOUT
  cmd(0x36); dat1(0x48);                               // MADCTL: MX + BGR (portrait)
  cmd(0x3A); dat1(0x55);                               // COLMOD 16bpp RGB565
  cmd(0xB2); {uint8_t d[]={0x0C,0x0C,0x00,0x33,0x33};dat(d,5);} // porch
  cmd(0xB7); dat1(0x35);                               // gate control
  cmd(0xBB); dat1(0x19);                               // VCOM
  cmd(0xC0); dat1(0x2C);                               // LCM control
  cmd(0xC2); dat1(0x01);                               // VDV/VRH enable
  cmd(0xC3); dat1(0x12);                               // VRH
  cmd(0xC4); dat1(0x20);                               // VDV
  cmd(0xC6); dat1(0x0F);                               // frame rate 60Hz
  cmd(0xD0); {uint8_t d[]={0xA4,0xA1};dat(d,2);}       // power
  cmd(0xE0); {uint8_t d[]={0xD0,0x04,0x0D,0x11,0x13,0x2B,0x3F,0x54,0x4C,0x18,0x0D,0x0B,0x1F,0x23};dat(d,14);}
  cmd(0xE1); {uint8_t d[]={0xD0,0x04,0x0C,0x11,0x13,0x2C,0x3F,0x44,0x51,0x2F,0x1F,0x1F,0x20,0x23};dat(d,14);}
  cmd(0x21);                                           // INVON (IPS)
  cmd(0x29); vTaskDelay(pdMS_TO_TICKS(20));            // DISPON
  // FT6336U touch on I2C addr 0x38
  i2c_master_bus_config_t bc={.i2c_port=I2C_NUM_0,.sda_io_num=PIN_TSDA,.scl_io_num=PIN_TSCL,.clk_source=I2C_CLK_SRC_DEFAULT,.glitch_ignore_cnt=7,.flags={.enable_internal_pullup=true}};
  if(i2c_new_master_bus(&bc,&s_i2c)==ESP_OK){
    i2c_device_config_t dc={.dev_addr_length=I2C_ADDR_BIT_LEN_7,.device_address=0x38,.scl_speed_hz=400000};
    if(i2c_master_bus_add_device(s_i2c,&dc,&s_touch)!=ESP_OK) ESP_LOGW(TAG,"touch add fail");
  } else ESP_LOGW(TAG,"i2c bus fail");
  gpio_config_t ti={.pin_bit_mask=(1ULL<<PIN_TINT),.mode=GPIO_MODE_INPUT,.pull_up_en=GPIO_PULLUP_ENABLE};
  gpio_config(&ti);
  screen_fill(0x0000);
  ESP_LOGI(TAG,"ST7796U ready %dx%d",SCREEN_W,SCREEN_H);
  return true;
}
void screen_fill(uint16_t c){ screen_rect(0,0,SCREEN_W,SCREEN_H,c); }
void screen_rect(int x,int y,int w,int h,uint16_t c){
  if(x<0){w+=x;x=0;}
  if(y<0){h+=y;y=0;}
  if(x+w>SCREEN_W){w=SCREEN_W-x;}
  if(y+h>SCREEN_H){h=SCREEN_H-y;}
  if(w<=0||h<=0)return;
  window(x,y,w,h);
  static uint16_t line[SCREEN_W];
  for(int i=0;i<w;i++) line[i]=(c<<8)|(c>>8);
  gpio_set_level(PIN_DC,1);
  for(int r=0;r<h;r++){ spi_transaction_t t={.length=w*16,.tx_buffer=line}; spi_device_polling_transmit(s_spi,&t); }
}
// Minimal 5x7 font, ASCII 32..126, column-major (classic font5x7 subset via generated table omitted:
// use simple block glyph fallback for unknown, full table in font5x7.h)
#include "font5x7.h"
void screen_text(int x,int y,const char *s,uint16_t fg,uint16_t bg,int scale){
  if(scale<1)scale=1;
  for(const char *p=s;*p;p++,x+=6*scale){
    char ch=*p; if(ch<32||ch>126)ch='?';
    const uint8_t *g=font5x7[ch-32];
    for(int col=0;col<5;col++) for(int row=0;row<7;row++){
      uint16_t c=(g[col]>>row)&1?fg:bg;
      screen_rect(x+col*scale,y+row*scale,scale,scale,c);
    }
    screen_rect(x+5*scale,y,scale,7*scale,bg);
  }
}
void screen_status(const char *title,const char *l1,const char *l2){
  screen_fill(0x0841);
  screen_rect(0,0,SCREEN_W,64,0x1B3A);
  screen_text(16,20,title?title:"",0xFFFF,0x1B3A,3);
  if(l1)screen_text(16,96,l1,0xFFFF,0x0841,2);
  if(l2)screen_text(16,128,l2,0xBDF7,0x0841,2);
}
bool screen_touch_read(int *x,int *y){
  if(!s_touch)return false;
  uint8_t reg=0x02,buf[5]={0};
  if(i2c_master_transmit_receive(s_touch,&reg,1,buf,5,100)!=ESP_OK)return false;
  if((buf[0]&0x0F)==0)return false;
  *x=((buf[1]&0x0F)<<8)|buf[2];
  *y=((buf[3]&0x0F)<<8)|buf[4];
  return true;
}
