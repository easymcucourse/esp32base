[English Version](README.md)

# L050 ESP-IDF v6.1 I3C 双 LSM6DSV16X 动态地址分配与 IBI 教学演示

本工程用于视频教学演示，基于 **ESP-IDF v6.1.1** 与 **ESP32-P4（启明云端 `WT9932P4-TINY`，芯片版本 `v1.3`）**，在同一条 2 线 MIPI I3C 总线（`SDA = GPIO33`、`SCL = GPIO32`）上挂载两颗秋月电子 **`AE-LSM6DSV16X`（130950）** 六轴 IMU 模块，完整演示：

- 通过 **`RSTDAA (0x06)` + `ENTDAA (0x07)`** 自动发现两颗芯片并分配动态地址（`0x08` / `0x09`）
- 分别配置两颗芯片的敲击检测（Single / Double Tap）经 `INT1` 通道**独立触发 I3C 带内中断（IBI）**
- 在 `IRAM_ATTR` 中断回调中通过各自的 `user_data` 区分中断来源，经 FreeRTOS 队列延迟读取 `TAP_SRC (0x46)` 解析敲击类型、轴向与正负方向
- 周期性（每 3 秒）读取并打印两颗芯片的片内温度与累计 IBI 次数
- 仅在 `ENTDAA` 未发现设备时自动触发内置诊断（纯 GPIO 电气检测、50 kHz 软件开漏 I2C 扫描及硬件多上拉/反接探测）

## 连线图

![I3C 双传感器连线图](L050_i3c_wiring_diagram.png)

矢量源文件：[L050_i3c_wiring_diagram.svg](L050_i3c_wiring_diagram.svg)

## 硬件接线与秋月模块跳线

### 1. ESP32-P4 (`WT9932P4-TINY` J1 左排针) 对照表

| WT9932P4-TINY 排针 | 丝印 | 信号 | 连接目标 | 备注 |
| --- | --- | --- | --- | --- |
| **Pin 25** | `3V3` | 3.3V 电源输出 | IMU-0 & IMU-1 的 `3V3` | 仅限输出，禁止外部反灌 |
| **Pin 26** | `GND` | 参考地 | IMU-0 & IMU-1 的 `GND` | 共地连接 |
| **Pin 16** | `33` | `GPIO33` (`I3C SDA`) | IMU-0 & IMU-1 的 `SDA` | 内部 `2.4kΩ` 上拉（硬件支持） |
| **Pin 17** | `32` | `GPIO32` (`I3C SCL`) | IMU-0 & IMU-1 的 `SCL` | 内部 `2.4kΩ` 上拉（含 IDF v6.1 补丁） |

> 核对技巧：`IO33` 位于 `34`（Pin 15）与 `32`（Pin 17）中间，不要误看成靠近 `GND`/`5V` 的 `3V3`。

### 2. 秋月 `AE-LSM6DSV16X`（130950）Qwiic (`CN1`) 线序

| 线色 | 信号 | 接线说明 |
| --- | --- | --- |
| **红** | `3V3` | 接面包板 `+` 电源横轨（**严禁接 5V**） |
| **黑** | `GND` | 接面包板 `-` 地横轨 |
| **蓝** | `SDA` | 接面包板**独立空白汇流列**，与 `GPIO33` 相连 |
| **黄** | `SCL` | 接面包板**独立空白汇流列**，与 `GPIO32` 相连 |

### 3. 秋月模块背面跳线设置

| 焊盘 / 引脚 | IMU-0 | IMU-1 | 原因说明 |
| --- | --- | --- | --- |
| `J3 (6A)` / `SA0` | **短接 `J3`（或 `SA0→GND`）** | 断开 | 设为静态 `0x6A`，PID `...0B12`，`ENTDAA` 优先获 **`0x08`** |
| `J2 (6B)` / `SA0` | 断开 | **短接 `J2`（或 `SA0→3V3`）** | 设为静态 `0x6B`，PID `...0B92`，`ENTDAA` 随后获 **`0x09`** |
| `J1 (I2C)`（10kΩ 上拉） | 保持断开 | 保持断开 | 由 ESP32-P4 内部 `2.4kΩ` 动态上拉接管 |
| `J4 (CS)` | **必须断开** | **必须断开** | 原理图 `R5 (10kΩ)` 已默认将 `CS` 上拉至 `3V3`；短接 `J4` 会拉低进入 SPI 模式 |
| `OCS`、`INT1`、`INT2` | 悬空 | 悬空 | `OCS` 是 OIS 副接口片选；I3C IBI 复用 `SDA/SCL`，无需额外中断线 |

> **面包板防踩坑**：
> - `SDA` 与 `SCL` 必须插在**空白主区域的独立两列**，绝不能插进已接 `3V3`/`GND` 的 `+`/`-` 横轨，也不要插在 ESP32-P4 排针正下方的 GPIO 列上。
> - 若面包板电源轨在列 30 左右断开，两块模块的 `3V3`/`GND` 必须与 ESP32-P4 插在**同一半边**。

## 主函数 `app_main()` 六步教学流程

1. **第 1 步（Stage 1）**：调用 `i3c_new_master_bus()` 创建 I3C 主机总线（`SDA=GPIO33`、`SCL=GPIO32`，开漏 `400 kHz` / 推挽 `1 MHz`，内部上拉 `2.4kΩ`，`entdaa_device_num=4`），并显式补开 `GPIO32 (SCL)` 的内部上拉。
2. **第 2 步（Stage 2）**：创建深度为 `16` 的共享 FreeRTOS 队列（`ibi_event_msg_t`），用于安全地把 IBI 事件从 ISR 传递到处理任务。
3. **第 3 步（Stage 3）**：广播 `I3C_CCC_RSTDAA (0x06)`，清除芯片在软复位前可能残留的动态地址。
4. **第 4 步（Stage 4）**：调用 `i3c_master_scan_devices_by_entdaa()` 自动枚举并分配动态地址；读取每颗设备的 `WHO_AM_I (0x0F) == 0x70` 确认型号，将句柄和信息存入**静态 SRAM 数组 `s_sensors[]`**（确保 ISR `user_data` 指针始终有效）。
5. **第 5 步（Stage 5）**：逐颗执行 `lsm6dsv16x_configure_tap_and_ibi()`：
   - `[1/5]` 发送定向 CCC `SETMRL_DIRECT (0x8A)`（最大读长度 `16`，最大 IBI 载荷 `9`）
   - `[2/5]` 主机侧 `i3c_master_i3c_device_ibi_config()` 使能 IBI 及载荷
   - `[3/5]` 绑定 `IRAM_ATTR` 回调 `lsm6dsv16x_ibi_isr_cb`，传入各自 `&s_sensors[i]`
   - `[4/5]` 写入 LSM6DSV16X 寄存器（`480 Hz / ±4g`、三轴脉冲敲击、`MD1_CFG=0x48`、`FUNCTIONS_ENABLE=0x80`）
   - `[5/5]` 发送定向 CCC `ENEC_DIRECT (0x80)`，数据 `0x01`，允许从设备主动发起 IBI
6. **第 6 步（Stage 6）**：启动 `ibi_event_handler_task()` 响应双芯片独立敲击 IBI 并读取 `TAP_SRC (0x46)`，主循环每 `3 秒` 读取两颗芯片温度与累计 IBI 次数。

## ESP-IDF v6.1.1 实测避坑总结

1. **ESP32-P4 芯片版本**：`WT9932P4-TINY` 实机为 **`rev v1.3`**，而 ESP-IDF v6.1.1 默认编译 `>= v3.0`。必须在 `sdkconfig.defaults` 中设置：
   ```ini
   CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y
   CONFIG_ESP32P4_REV_MIN_100=y
   ```
2. **内部上拉驱动 Bug**：ESP-IDF v6.1.1 的 `components/esp_driver_i3c/i3c_master.c`（L770–773）连续两次配置了 `sda_io_num`，漏掉了 `scl_io_num`。本工程已在 `main.c` 中通过 `i3c_master_ll_enable_internal_pullup(I3C_MASTER_SCL_IO, true)` 与 `i3c_master_ll_set_internal_pullup_value()` 补开。
3. **上拉阻值选择（`2.4kΩ` vs `0.3kΩ`）**：`0.3kΩ` 在 3.3V 下灌电流约 `11 mA`，超过 LSM6DSV16X `4 mA` 的 `I_OL` 上限，会导致从机无法拉低 SDA 产生 ACK。改为 **`2.4kΩ`（≈ `1.38 mA`）** 后通信稳定。
4. **Windows USB-Serial/JTAG 串口**：若设备管理器中 `USB\VID_303A&PID_1001&MI_00` 绑定为 `WinUSB` 而未生成 `COMx`，请将其驱动更新为 **USB 串行设备（`usbser`）**，即可使用 `COM12` 烧录与查看日志。
5. **LSM6DSV16X 与 LSM6DSOX 关键寄存器差异**：

| 寄存器 / 值 | LSM6DSV16X（本工程） | LSM6DSOX |
| --- | --- | --- |
| `WHO_AM_I` (`0x0F`) | **`0x70`** | `0x6C` |
| `TAP_SRC` | **`0x46`** | `0x1C` |
| `FUNCTIONS_ENABLE` | **`0x50`**（bit 7 必须置 1） | 无此独立总开关 |
| `CTRL5`（I3C 总线空闲时间） | **`0x14`**（`BUS_ACT_SEL`） | `0x62`（`I3C_BUS_AVB`） |
| `DCR` / `BCR` | **`0x44` / `0x07`** | 不同 |

## 构建、烧录与监视

```powershell
cmd.exe /c "call C:\Espressif\idf_cmd_init.bat esp-idf-7d0b999ebd030f34e0dd30d7fe453d66 && idf.py -p COM12 build flash monitor"
```

（按实际环境修改串口号；当前实测开发板串口为 `COM12`，按 `Ctrl-]` 退出监视器。）

## 实测串口输出示例

```text
I (1578) L050_i3c_dual: [Stage 1] Workaround applied: internal 2.4K pull-up ENABLED on SCL (GPIO32) and SDA (GPIO33)
I (1578) L050_i3c_dual: [Stage 1] Bus created! Idle pin levels / 空闲电平: SDA(GPIO33)=1, SCL(GPIO32)=1
I (1578) L050_i3c_dual: [Stage 3] Broadcast RSTDAA succeeded (ESP_OK) / 广播 RSTDAA 成功
I (1578) i3c.master: ENTDAA finds device #1: PID=0x08020B12, BCR=0x07, DCR=0x44, Dynamic Address=0x08
I (1578) i3c.master: ENTDAA finds device #2: PID=0x08020B92, BCR=0x07, DCR=0x44, Dynamic Address=0x09
I (1578) i3c.master: ENTDAA finishes, find 2 I3C devices
I (1578) L050_i3c_dual:   [0] dyn_addr=0x08 | PID=0x000008020B12 | BCR=0x07 | DCR=0x44
I (1578) L050_i3c_dual:       -> WHO_AM_I (0x0F) = 0x70 (expected 0x70, err=ESP_OK)
I (1578) L050_i3c_dual:       -> Matched IMU-0! / 识别成功: IMU-0
I (1578) L050_i3c_dual:   [1] dyn_addr=0x09 | PID=0x000008020B92 | BCR=0x07 | DCR=0x44
I (1578) L050_i3c_dual:       -> WHO_AM_I (0x0F) = 0x70 (expected 0x70, err=ESP_OK)
I (1578) L050_i3c_dual:       -> Matched IMU-1! / 识别成功: IMU-1
I (1588) L050_i3c_dual: IMU-0 (dyn_addr=0x08) Tap-to-IBI configured successfully / 敲击触发 IBI 配置成功
I (1588) L050_i3c_dual: IMU-1 (dyn_addr=0x09) Tap-to-IBI configured successfully / 敲击触发 IBI 配置成功
I (1588) L050_i3c_dual: [STATUS] IMU-0 | dyn_addr=0x08 | temp=26.85 C | ibi_count=0
I (1588) L050_i3c_dual: [STATUS] IMU-1 | dyn_addr=0x09 | temp=28.61 C | ibi_count=0
```

轻敲任一模块时，会打印对应的 `[IBI #N] IMU-0 / IMU-1`、`dyn_addr`、`ibi_id`、载荷（含 MDB）及 `TAP_SRC (0x46)` 解析结果：

```text
I (...) L050_i3c_dual: [IBI #1] IMU-0 | dyn_addr=0x08 (ibi_id>>1=0x08, raw=0x11, sts=0) | len=1 | payload=[..]
I (...) L050_i3c_dual:   -> IMU-0 event: SINGLE TAP | axis=Z | dir=positive (+) | TAP_SRC=0x..
```

## `sdkconfig.defaults` 关键项

```ini
CONFIG_IDF_TARGET="esp32p4"
CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y
CONFIG_ESP32P4_REV_MIN_100=y
CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y
CONFIG_LOG_DEFAULT_LEVEL_INFO=y
CONFIG_LOG_MAXIMUM_LEVEL_DEBUG=y
```

## 工程文件清单

- [CMakeLists.txt](CMakeLists.txt) — 工程根目录配置（`MINIMAL_BUILD ON`）
- [sdkconfig.defaults](sdkconfig.defaults) — `esp32p4 rev v1.x` 与 USB-Serial/JTAG 控制台默认配置
- [main/CMakeLists.txt](main/CMakeLists.txt) — 组件依赖（`esp_driver_i3c`、`esp_hal_i3c`、`esp_driver_gpio`）
- [main/Kconfig.projbuild](main/Kconfig.projbuild) — 可配置的 SDA/SCL 引脚与开漏/推挽频率菜单
- [main/lsm6dsv16x_defs.h](main/lsm6dsv16x_defs.h) — LSM6DSV16X 寄存器与 MIPI I3C 常量定义（英中注释）
- [main/main.c](main/main.c) — 双传感器 `ENTDAA` + 独立 `IBI` + 温度监控 + 备用自动诊断代码（英中注释）
- [L050_i3c_wiring_diagram.svg](L050_i3c_wiring_diagram.svg) / [L050_i3c_wiring_diagram.png](L050_i3c_wiring_diagram.png) — 硬件连线图（矢量源与高清位图）
