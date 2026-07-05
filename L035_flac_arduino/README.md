# L035 ESP32-S3 Arduino FLAC 播放

这是一个 Arduino IDE 草图项目。打开 `L035_flac_arduino.ino` 即可编译上传，不需要 PlatformIO。

项目从 SD 卡根目录读取 `/test.flac`，调用同级 clone 的 `micro-flac` 源码解码，然后通过 ESP32-S3 的 I2S 输出到 MAX98357A 或其他 I2S DAC。

## 目录结构

```text
L035_flac_arduino/
  L035_flac_arduino.ino
  micro_flac_adapter.h
  micro_flac_overlay/
  micro-flac/
```

- `micro-flac/`：原始 clone 项目，保持干净，不放本项目修改。
- `micro_flac_adapter.h`：Arduino 草图入口适配头，和 `.ino` 同级。
- `micro_flac_overlay/`：本项目对 `micro-flac` 的 Arduino 编译 overlay。

## 从 clone 构建项目

在 `L035_flac_arduino` 目录下 clone 官方 `micro-flac`，并固定到 0.2.0：

```bash
cd L035_flac_arduino
git clone --branch v0.2.0 https://github.com/esphome-libs/micro-flac.git micro-flac
```

不要修改或提交 `micro-flac/` 里的原始文件。本项目需要的改动放在 `micro_flac_overlay/`：

- `bit_reader.h`
- `frame_header.h`
- `frame_header.cpp`
- `flac_decoder.cpp`
- 若干转发头，指向 `micro-flac/src/*.h`

Arduino IDE 不会自动编译 clone 目录中的 `.cpp`，所以 `L035_flac_arduino.ino` 末尾显式 include 了原始源码和 overlay 源码。

## Arduino IDE 设置

- 开发板：ESP32S3 Dev Module 或你的 ESP32-S3 开发板
- USB CDC On Boot：Enabled
- PSRAM：OPI PSRAM / Enabled
- Flash Mode：QIO
- 串口监视器：115200

## 接线

### I2S DAC / MAX98357A

| ESP32-S3 | I2S DAC |
| --- | --- |
| GPIO40 | DIN / DOUT |
| GPIO41 | BCLK |
| GPIO42 | LRC / LRCK / WS |
| 5V 或 3V3 | VIN |
| GND | GND |

### SD_MMC 4-bit

| ESP32-S3 | SD 卡 |
| --- | --- |
| GPIO7 | CLK |
| GPIO6 | CMD |
| GPIO5 | D0 |
| GPIO4 | D1 |
| GPIO16 | D2 |
| GPIO15 | D3 |

如果你的板子 SD 卡座引脚不同，修改 `L035_flac_arduino.ino` 顶部的 `SD_*` 和 `I2S_*` 常量。

## 使用方法

1. 把 FLAC 文件放到 SD 卡根目录，命名为 `test.flac`。
2. 用 Arduino IDE 打开 `L035_flac_arduino.ino`。
3. 选择 ESP32-S3 开发板，开启 PSRAM。
4. 编译上传，打开串口监视器。

## 说明

- 当前 Arduino 版默认播放原生 `.flac`。
- 为了让 Arduino IDE 直接编译，已禁用 Ogg FLAC 和 Xtensa 汇编优化。
- 单声道会复制到左右声道；多声道只取前两个声道。
- I2S 输出为 32-bit stereo，适合 MAX98357A。
- `micro-flac` 源码许可证见 `micro-flac/LICENSE`。
