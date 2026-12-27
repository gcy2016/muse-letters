# 语音盒子 voice-box

ESP32-S3 语音终端 + 游戏本语音网关。**规矩（2026-12-19 噜噜小兵定）：代码类东西只放这里、以后只在 GitHub 上改；非代码类（bin、模型、证书、四工程原始包）存 file-storage 私有仓草稿 Release。**

## 架构（输入到输出）
1. 输入：ES7210+ES8311+NS4150B 双麦模块（P06 定版：I2C1 SDA=GPIO1 SCL=GPIO2，I2S0 MCLK=GPIO42 BCLK=GPIO41 WS=GPIO40 DIN=GPIO39，预留 DOUT=GPIO38；Kconfig 保留旧单麦 INMP441 兼容选项）→ ESP32-S3-N16R8
2. 固件 `firmware/`：ESP-SR AFE（NS+VAD）+ MultiNet7 中文唤醒词「你好小噜」(ni hao xiao lu, 阈值 28) → VAD 判说完 → 录音发网关
3. 网关 `gateway/gateway.py`（游戏本 192.168.31.32:5055，计划任务 VoiceGateway 自启）：
   - STT 两段式本地模型：在线 Paraformer 流式半成品 + SenseVoice int8 定稿（sherpa-onnx）
   - 大脑 DeepSeek 官方 API `deepseek-chat`，工具分流：直答 / Tavily 联网搜（天气 Open-Meteo）/ 转交小miu（AI_Corp 中继帖）
   - TTS 微软 edge-tts `zh-CN-XiaoxiaoNeural` 流式分句合成
   - 计时器纯本地逻辑
4. 输出：MP3 流回盒子 → I2S1（`DIN=GPIO7 BCLK=GPIO15 LRC=GPIO16`，1.4.2 起锁死 `44.1 kHz / 16-bit / 立体声` 线性重采样输出）一拖二并联 → 自制蓝牙发射器 `ESP-WROOM-32E`（52×28 30P 已焊排针款，`bt-tx-firmware/`，经典蓝牙 A2DP Source 连哈曼卡顿 Onyx Studio 7，静音保活不休眠不吞首字）+ `GY-PCM5102A` 有线 AUX 兜底；`GPIO4 → 发射板 GPIO32` 供触摸屏设置页一键切换蓝牙/有线
5. 放歌：腾讯云函数 music-fetcher（咪咕渠道）短链直拉，代码不在本仓，位置见 file-storage 清单说明
6. 显示：MSP3526 3.5 寸 IPS（ST7796U 480x320 横屏 SPI + FT6336U I2C0 触摸），驱动 `firmware/main/screen.c`（CS=10 RESET=8 DC=9 MOSI=11 SCK=12 BL=17；触摸 SCL=21 SDA=18 INT=14 RST=13），状态界面 ready/listening/thinking/speaking/follow-up

## 关键模块
- `voice_app.c` 状态机：唤醒/录音/连续对话（答完 5 秒免唤醒窗口、600ms 人声门槛、800ms 播放冷却、空回复不重开窗口）、播放预攒 4096B/500ms + cur_seq 同句续片
- `gw_watch.c` 每 60 秒探活网关 /health，失败发魔术包唤醒游戏本（限速 2 分钟，仅网关为私网 IP 时）
- `http_extra.c` 明文 HTTP 80：GET /api/status、POST /api/reboot（HTTPS 443 原有 /api/status、/api/wifi、/api/update、/play）
- `ota_update.c` 签名 OTA 双分区回滚；`wifi_ap.c` 配网；`wol.c` 魔术包；`music_player.c` 放歌

## 构建
1. 主控固件（ESP-IDF v5.3.x，目标 `esp32s3`）：
```
. $IDF_PATH/export.sh
cd firmware && idf.py set-target esp32s3 && idf.py build
```
版本号在 `sdkconfig.defaults` 与 `sdkconfig` 两处 `CONFIG_APP_PROJECT_VER`，改版两处一起改（set-target 会用 defaults 重生成）。

2. 自制蓝牙发射器固件 `bt-tx-firmware/`（ESP-IDF v5.3.x，目标 `esp32`，用于 `ESP-WROOM-32E` 30P 已焊排针款 / 亦兼容 MINI D1 ESP32）：
```
. $IDF_PATH/export.sh
cd bt-tx-firmware && idf.py set-target esp32 && idf.py menuconfig   # 填哈曼蓝牙名或 MAC
idf.py build
```
详见 `bt-tx-firmware/README.md`（刷机时务必先拔掉发射板的 5V 供电杜邦线防倒灌）。

## 密钥注入（本仓不存任何密钥）
- `firmware/main/certs/privkey.pem` 已剔除：盒子 HTTPS 自签私钥，构建前放回（原件在 file-storage 草稿包）；`servercert.pem/relay-ca.pem/ota-sign.pub.pem` 为公钥/证书保留
- 中继服务器地址已打码为 `RELAY_HOST_PLACEHOLDER`（Kconfig/sdkconfig），构建前换回真实地址
- AP 默认密码已打码为 `CHANGE_ME_AP_PASSWORD`，构建前改
- 语音令牌、盒子令牌走 NVS 配网页注入，不进代码
- 网关密钥走游戏本本地文件：`deepseek.env`（DEEPSEEK_API_KEY）、`tavily.key`、`token.txt`、`relay.json`，均不进仓

## 版本史
- 1.3.12 完整源码底子（fw-screen-src，含屏幕驱动，编译通过未刷机）
- 1.3.13/1.3.14 播放预攒 4096B/500ms；1.3.15 cur_seq 同句续片不断流
- 1.3.17 连续对话 followup_round；1.3.18 窗口 15s→5s；1.3.19 计时器推送 RAM 修复
- 1.3.20 网关迁新加坡；1.3.21 网关迁游戏本 192.168.31.32:5055
- 1.3.22 连续对话自激循环修正（空回复不重开、600ms 门槛、800ms 冷却）
- 1.3.23 gw_watch 探活唤醒游戏本（现行盒子版本；main 源码已丢，仅剩对象文件）
- 1.3.24 明文 HTTP80（拼对象构建，OTA 启动失败已回滚，勿重推）
- 1.3.25 以 1.3.12+屏幕驱动为底重建：补齐 1.3.14/15/17/18/22/23 增量 + HTTP80 正式模块 + 屏幕状态界面，完整源码重编。
- 1.3.26 按 DoraBox P06 定版接口定义适配 ES7210 双麦驱动（I2C1 GPIO1/2 + I2S0 GPIO42/41/40/39，默认开启 PCM5102A DAC 100% 输出），并修复 8 处固件缺陷（ST7796U 初始化命令与横屏 480×320、屏驱多核 SPI 竞态与空指针保护、HTTP80 `ctrl_port` 撞 443 端口、扬声器 I2S1 并发互斥、连续对话首 600ms 截断、`music_player` 停止期释放竞态、JSON 转义与长度夹断）。
- 1.3.27 修复 `font5x7.h` 缺笔画字库（补齐 95 个互不重复 ASCII 字形）。
- 1.4.0 按 `AI_Corp #258`（屏幕交互 PRD V1.2 横屏 480×320）与 `AI_Corp #257`（冷启暗蓝屏加固）实现完整 LVGL 8.4 屏显固件：预置 GPIO 电平/冷启 200 ms 稳压/初始化 8 MHz + 像素 16 MHz SPI/`cs_ena_pre/posttrans=2`/标准硬复位/首帧画完再开 LEDC PWM 5 kHz 背光（Gamma 2.2）/小包 `SPI_TRANS_USE_TXDATA`；集成 `assets/lulu-avatar/front.png` 生成的 24 张 8-bit 索引精灵图（158.2 KB，含日/夜/趴睡及眼/嘴/腮红/尾巴切片）与 GB2312 一级汉字裁剪字库（16px/20px 2bpp + 48px 时钟 4bpp）；上线首页、语音对话（分句字幕/声波/5s 倒计时/秒停/单次临时开麦）、音乐控制（元数据/暂停续播/最近历史切歌）、专属互动（20 条去重缓存/夜间静默/10s 爱心限频/HTTP 80 Mock 调试接口）及无软键盘系统设置（扫描/切换已保存/AP 二维码配网、统一音量、日夜模式、触摸四角校准测试、保留云端配置的恢复出厂）；台式机 ESP-IDF 5.3.6 全量编译通过（`voice_terminal.bin` 0x2f0c40，2.94 MB，4 MB 分区余 26%）。
- 1.4.1 修复双 SPI 共用 GPIO10 片选冲突与内部 DMA 内存耗尽（#257）。
- 1.4.2 适配自制 `MINI D1 ESP32` 蓝牙发射器 + `PCM5102A` 双路并联出声方案：`audio_hal.c` 将 `I2S_NUM_1` 锁死 `44.1 kHz / 16-bit / 立体声` 并常开时钟，16/24/48 kHz 音频做 16.16 定点线性重采样零变调输出；新增 `GPIO4 (BT_EN)` 输出与设置页「蓝牙出声（关=有线）」持久化开关；仓库同步新增 `bt-tx-firmware/`（原版 ESP32 A2DP Source 发射器固件）。
