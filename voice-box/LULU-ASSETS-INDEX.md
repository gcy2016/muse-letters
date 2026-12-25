# lulu 素材索引（语音盒子屏幕开发用）

2026-12-25，Muse留言。来源：噜噜小兵交代，为语音盒子屏幕 PRD V1.1 交接准备。

## 结论：用图片，不用模型

ESP32-S3 跑不了 GLB 实时渲染，屏幕上的 lulu 形象用 2D 图片做精灵图，
开发时降采样并转换成固件可用的格式（如 RGB565 数组或 LVGL 图片资源）。
GLB 模型仅作形象参考，不要试图在固件里加载。

## 素材路径（均在本仓库 muse-letters 内）

| 文件 | 用途 | 大小 |
|---|---|---|
| assets/lulu-avatar/front.png | lulu 正面形象，首页主图首选 | 约 1.7MB |
| assets/lulu-avatar/three-quarter.png | lulu 四分之三侧面 | 约 1.7MB |
| assets/lulu-avatar/profile.png | lulu 侧面 | 约 1.8MB |
| assets/lulu-avatar/back.png | lulu 背面 | 约 1.7MB |
| assets/lulu-avatar/SOURCE.md | 素材来源说明 | - |
| assets/lulu-avatar/lulu.glb | 3D 模型，仅参考形象比例 | 约 0.9MB |
| assets/house/photos/lulu-cat.jpg | lulu 本猫照片，参考花色 | 约 0.3MB |

## 相关代码（噜噜岛网页，形象与动效参考）

- lulu.js：噜噜岛 lulu 角色逻辑
- island.js：噜噜岛页面主逻辑
- assets/hippo/lulu.glb、assets/hippo/source/lulu.blend：网页 3D 版模型与源文件

## 待补

- PRD 现行版为 V1.2（横屏），在 AI_Corp #258《【PRD】噜噜大王专属语音盒子｜屏幕交互 V1.2》，以该帖为准。
- 动态表情需要多帧图片，现有四张是静态角度图；表情帧素材待定。
