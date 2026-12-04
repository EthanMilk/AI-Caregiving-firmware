# AI Caregiving 固件

这是 AI Caregiving 的 **ESP-VoCat S31（ESP32-S31）** 固件源码。当前正式版本为 **2.7.87**，配套 [R79 语音服务](https://github.com/EthanMilk/AI-Caregiving)。

## 实机屏幕截图

以下是运行 2.7.87 的板端通过调试串口读取的 360 × 360 待机画面。

<img src="docs/screenshots/s31-standby.jpg" alt="ESP-VoCat S31 待机表情实机截屏" width="360">

## 语音交互

- 唤醒语和问答固定接话由板端预置音频播放。
- 固定接话根据服务端估算的等待时间挑选，起播前可调整。答案音频可播放时，板端停止提交新的接话块。
- 接话写入和答案写入使用同一板端时钟，分别回传记录。
- 语音输入支持带采样位置的音频帧。问答和内容审核路由由配套服务端处理。

## 源码与构建

- `app/main` 包含应用、音频链路、协议与板级实现。
- 板级代码位于 `app/main/boards/espressif/esp-vocat-s31`。
- `app/local_components` 和 `shared` 包含源码需要的本地组件。

使用支持 `esp32s31` 的 ESP-IDF `release/v6.1` 环境。加载 SDK 环境后，在 `app` 目录配置和构建。

~~~sh
cd app
idf.py set-target esp32s31
idf.py menuconfig
idf.py build
~~~

在板型设置中选择 ESP-VoCat S31，核对 16 MB Flash 与板型的分区配置。部署时，在配置中填入自己的 OTA 地址并设置 TLS 信任与设备身份。首次安装需按对应板型准备引导程序和分区布局。设备唤醒词可以按部署配置选择。

## 下载 2.7.87

[固件发布页](https://github.com/EthanMilk/AI-Caregiving-firmware/releases/tag/v2.7.87)

`s31-2.7.87.bin` 是现有部署使用的 2.7.87 应用镜像，内含原部署的局域网地址。现有设备的应用分区起始地址为 `0x10000`。更新前确认硬件、Flash 容量和分区布局匹配，保留设备已有的引导区和配网资料。用于其他部署时，请按前文配置服务器并构建。

SHA-256

~~~text
9283baa902bb6cb3abdd398143218ac961190599c9ffd50ac01a17a21ac1be43
~~~

## 上游与许可

固件基于 [78/xiaozhi-esp32](https://github.com/78/xiaozhi-esp32) 与 [ESP-IDF](https://github.com/espressif/esp-idf)。许可证见 [LICENSE](LICENSE) 与相应组件的许可文件。

