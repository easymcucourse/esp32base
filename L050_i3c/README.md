[中文版 README](README_CN.md)

# L050 ESP-IDF v6.1 I3C Dual LSM6DSV16X Dynamic Address Assignment & IBI Demo

This project is a video-tutorial demo built with **ESP-IDF v6.1.1** and **ESP32-P4 (`WT9932P4-TINY`, silicon revision `v1.3`)**. It connects two Akizuki Denshi **`AE-LSM6DSV16X` (130950)** 6-axis IMU modules to a single 2-wire MIPI I3C bus (`SDA = GPIO33`, `SCL = GPIO32`) and demonstrates:

- Automatic discovery and dynamic address assignment (`0x08` / `0x09`) via **`RSTDAA (0x06)` + `ENTDAA (0x07)`**
- Independent **I3C In-Band Interrupt (IBI)** triggering from tap events (Single / Double Tap) routed through `INT1` on each sensor
- Distinguishing the interrupt source inside an `IRAM_ATTR` callback via each device's `user_data`, then deferring `TAP_SRC (0x46)` reads to a FreeRTOS task to decode tap type, axis, and sign
- Periodic (every 3 seconds) readout and logging of each chip's on-die temperature and cumulative IBI count
- Built-in automatic diagnostics triggered only when `ENTDAA` finds 0 devices (plain GPIO electrical check, 50 kHz bit-banged open-drain I2C scan, and multi-pull-up / swapped-pin hardware probes)

## Wiring Diagram

![I3C Dual Sensor Wiring Diagram](L050_i3c_wiring_diagram.png)

Vector source: [L050_i3c_wiring_diagram.svg](L050_i3c_wiring_diagram.svg)

## Hardware Wiring & Akizuki Module Jumpers

### 1. ESP32-P4 (`WT9932P4-TINY` J1 Left Header) Pinout

| WT9932P4-TINY Pin | Silkscreen | Signal | Target Connection | Notes |
| --- | --- | --- | --- | --- |
| **Pin 25** | `3V3` | 3.3V power output | `3V3` on IMU-0 & IMU-1 | Output only; do not back-feed externally |
| **Pin 26** | `GND` | Ground | `GND` on IMU-0 & IMU-1 | Common ground |
| **Pin 16** | `33` | `GPIO33` (`I3C SDA`) | `SDA` on IMU-0 & IMU-1 | Internal `2.4kΩ` pull-up (hardware supported) |
| **Pin 17** | `32` | `GPIO32` (`I3C SCL`) | `SCL` on IMU-0 & IMU-1 | Internal `2.4kΩ` pull-up (with IDF v6.1 workaround) |

> Quick check: `IO33` sits between `34` (Pin 15) and `32` (Pin 17) — don't confuse it with `3V3` near `GND`/`5V`.

### 2. Akizuki `AE-LSM6DSV16X` (130950) Qwiic (`CN1`) Wire Colors

| Wire Color | Signal | Wiring Notes |
| --- | --- | --- |
| **Red** | `3V3` | Connect to breadboard `+` power rail (**never connect to 5V**) |
| **Black** | `GND` | Connect to breadboard `-` ground rail |
| **Blue** | `SDA` | Connect to a **dedicated empty breadboard column** wired to `GPIO33` |
| **Yellow** | `SCL` | Connect to a **dedicated empty breadboard column** wired to `GPIO32` |

### 3. Back-Side Jumper Settings on the Akizuki Modules

| Pad / Pin | IMU-0 | IMU-1 | Reason |
| --- | --- | --- | --- |
| `J3 (6A)` / `SA0` | **Short `J3` (or `SA0→GND`)** | Open | Sets static addr `0x6A`, PID `...0B12`; wins `ENTDAA` first as **`0x08`** |
| `J2 (6B)` / `SA0` | Open | **Short `J2` (or `SA0→3V3`)** | Sets static addr `0x6B`, PID `...0B92`; assigned second as **`0x09`** |
| `J1 (I2C)` (10kΩ pull-ups) | Leave open | Leave open | Handled by ESP32-P4 internal `2.4kΩ` pull-ups |
| `J4 (CS)` | **Must be open** | **Must be open** | `R5 (10kΩ)` pulls `CS` up to `3V3` by default; shorting `J4` forces SPI mode |
| `OCS`, `INT1`, `INT2` | Unconnected | Unconnected | `OCS` is the OIS auxiliary CS; I3C IBI shares `SDA/SCL` so no extra IRQ line is needed |

> **Breadboard pitfalls to avoid**:
> - Plug `SDA` and `SCL` into **two separate empty columns** in the main area — never into the `+`/`-` power rails or directly into GPIO columns underneath the ESP32-P4 header.
> - If your breadboard power rails are split around column 30, make sure both IMU modules and the ESP32-P4 share the **same half**.

## Six-Stage `app_main()` Teaching Flow

1. **Stage 1**: Call `i3c_new_master_bus()` to create the I3C master bus (`SDA=GPIO33`, `SCL=GPIO32`, OD `400 kHz` / PP `1 MHz`, internal `2.4kΩ` pull-up, `entdaa_device_num=4`), and explicitly enable the internal pull-up on `GPIO32 (SCL)` as a workaround for the IDF v6.1.1 driver bug.
2. **Stage 2**: Create a shared FreeRTOS queue (depth `16`, item `ibi_event_msg_t`) to safely pass IBI events from ISR context to the handler task.
3. **Stage 3**: Broadcast `I3C_CCC_RSTDAA (0x06)` to clear any stale dynamic addresses left over from a soft reset.
4. **Stage 4**: Call `i3c_master_scan_devices_by_entdaa()` to discover devices and assign dynamic addresses; verify `WHO_AM_I (0x0F) == 0x70` on each device, and store handles/info in the **static SRAM array `s_sensors[]`** so ISR `user_data` pointers stay valid for the lifetime of the app.
5. **Stage 5**: For each sensor, run `lsm6dsv16x_configure_tap_and_ibi()`:
   - `[1/5]` Send Direct CCC `SETMRL_DIRECT (0x8A)` (max read length `16`, max IBI payload `9`)
   - `[2/5]` Enable master-side IBI & payload reception via `i3c_master_i3c_device_ibi_config()`
   - `[3/5]` Register the `IRAM_ATTR` callback `lsm6dsv16x_ibi_isr_cb` with `&s_sensors[i]` as `user_data`
   - `[4/5]` Write LSM6DSV16X registers (`480 Hz / ±4g`, 3-axis pulsed tap, `MD1_CFG=0x48`, `FUNCTIONS_ENABLE=0x80`)
   - `[5/5]` Send Direct CCC `ENEC_DIRECT (0x80)` with data `0x01` to authorize target-initiated IBIs
6. **Stage 6**: Start `ibi_event_handler_task()` to handle independent tap IBIs and read `TAP_SRC (0x46)`. The main loop reads and logs each chip's temperature and cumulative IBI count every `3 seconds`.

## ESP-IDF v6.1.1 Practical Gotchas

1. **ESP32-P4 silicon revision**: `WT9932P4-TINY` ships with **`rev v1.3`**, while ESP-IDF v6.1.1 defaults to `>= v3.0`. Add the following to `sdkconfig.defaults`:
   ```ini
   CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y
   CONFIG_ESP32P4_REV_MIN_100=y
   ```
2. **Internal pull-up driver bug**: In ESP-IDF v6.1.1, `components/esp_driver_i3c/i3c_master.c` (L770–773) configures `sda_io_num` twice and omits `scl_io_num`. `main.c` works around this by calling `i3c_master_ll_enable_internal_pullup(I3C_MASTER_SCL_IO, true)` and `i3c_master_ll_set_internal_pullup_value()`.
3. **Pull-up value (`2.4kΩ` vs `0.3kΩ`)**: `0.3kΩ` sinks ~`11 mA` at 3.3V, exceeding the LSM6DSV16X `4 mA` `I_OL` limit and preventing the target from pulling SDA low for ACK. Switching to **`2.4kΩ` (≈ `1.38 mA`)** gives reliable communication.
4. **Windows USB-Serial/JTAG port**: If `USB\VID_303A&PID_1001&MI_00` binds to `WinUSB` in Device Manager with no `COMx` port, update its driver to **USB Serial Device (`usbser`)** so flashing and monitoring work on `COM12`.
5. **Key register differences between LSM6DSV16X and LSM6DSOX**:

| Register / Value | LSM6DSV16X (this project) | LSM6DSOX |
| --- | --- | --- |
| `WHO_AM_I` (`0x0F`) | **`0x70`** | `0x6C` |
| `TAP_SRC` | **`0x46`** | `0x1C` |
| `FUNCTIONS_ENABLE` | **`0x50`** (bit 7 must be 1) | No separate master enable |
| `CTRL5` (I3C bus available time) | **`0x14`** (`BUS_ACT_SEL`) | `0x62` (`I3C_BUS_AVB`) |
| `DCR` / `BCR` | **`0x44` / `0x07`** | Different |

## Build, Flash & Monitor

```powershell
cmd.exe /c "call C:\Espressif\idf_cmd_init.bat esp-idf-7d0b999ebd030f34e0dd30d7fe453d66 && idf.py -p COM12 build flash monitor"
```

(Adjust the serial port as needed; the tested board enumerates as `COM12`. Press `Ctrl-]` to exit the monitor.)

## Sample Serial Output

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

Tapping either module logs the corresponding `[IBI #N] IMU-0 / IMU-1`, `dyn_addr`, `ibi_id`, payload (including MDB), and decoded `TAP_SRC (0x46)` result:

```text
I (...) L050_i3c_dual: [IBI #1] IMU-0 | dyn_addr=0x08 (ibi_id>>1=0x08, raw=0x11, sts=0) | len=1 | payload=[..]
I (...) L050_i3c_dual:   -> IMU-0 event: SINGLE TAP | axis=Z | dir=positive (+) | TAP_SRC=0x..
```

## Key `sdkconfig.defaults` Options

```ini
CONFIG_IDF_TARGET="esp32p4"
CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y
CONFIG_ESP32P4_REV_MIN_100=y
CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y
CONFIG_LOG_DEFAULT_LEVEL_INFO=y
CONFIG_LOG_MAXIMUM_LEVEL_DEBUG=y
```

## Project Files

- [CMakeLists.txt](CMakeLists.txt) — Root project configuration (`MINIMAL_BUILD ON`)
- [sdkconfig.defaults](sdkconfig.defaults) — Defaults for `esp32p4 rev v1.x` and USB-Serial/JTAG console
- [main/CMakeLists.txt](main/CMakeLists.txt) — Component requirements (`esp_driver_i3c`, `esp_hal_i3c`, `esp_driver_gpio`)
- [main/Kconfig.projbuild](main/Kconfig.projbuild) — Menuconfig options for SDA/SCL pins and OD/PP clock frequencies
- [main/lsm6dsv16x_defs.h](main/lsm6dsv16x_defs.h) — LSM6DSV16X register map and MIPI I3C constants (bilingual comments)
- [main/main.c](main/main.c) — Dual-sensor `ENTDAA` + independent `IBI` + temperature monitoring + fallback auto-diagnostics (bilingual comments)
- [L050_i3c_wiring_diagram.svg](L050_i3c_wiring_diagram.svg) / [L050_i3c_wiring_diagram.png](L050_i3c_wiring_diagram.png) — Hardware wiring diagram (vector source & PNG)
