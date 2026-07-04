# L040 ESP32-S3 PSRAM 最小插件系统

本例演示一个最小的“插件系统”：把一段 Xtensa LX7 机器码当作插件 blob，运行时复制到 PSRAM，再通过 ESP32-S3 MMU 建立的执行映射跳转执行。

核心流程来自 JIT 调试计划里的 PSRAM 执行池方案：

1. 从 PSRAM 分配一页对齐的 data/write 缓冲区。
2. 用 `esp_mmu_vaddr_to_paddr()` 找到这块 PSRAM 的物理页。
3. 用 `esp_mmu_map(..., MMU_MEM_CAP_EXEC, ESP_MMU_MMAP_FLAG_PADDR_SHARED, ...)` 为同一物理页建立 exec alias。
4. 只向 data alias 写机器码。
5. 先 `esp_cache_msync(... DIR_C2M ... TYPE_DATA ...)` 写回 D-cache。
6. 再对 exec alias 做 `esp_cache_msync(... DIR_M2C ... TYPE_INST ...)`，并执行 `isync`。
7. 把 exec alias 转成函数指针调用。

内置插件只有 7 字节：

```text
36 41 00 2c a2 1d f0
```

反汇编为：

```asm
entry a1, 32
movi.n a2, 42
retw.n
```

所以串口看到 `plugin returned 42` 就表示动态加载的机器码已经从 PSRAM 取指并执行。

## sdkconfig 必开项

本工程已经把这些配置写进 `sdkconfig.defaults`。如果把代码移植到别的 ESP-IDF 工程，需要确认下列项目已经开启：

```ini
# Flash / target board
CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y

# PSRAM base support
CONFIG_SPIRAM=y
CONFIG_SPIRAM_MODE_OCT=y
CONFIG_SPIRAM_SPEED_80M=y
CONFIG_SPIRAM_BOOT_INIT=y
CONFIG_SPIRAM_USE_MALLOC=y

# XIP from PSRAM
CONFIG_SPIRAM_FETCH_INSTRUCTIONS=y
CONFIG_SPIRAM_RODATA=y
CONFIG_SPIRAM_XIP_FROM_PSRAM=y

# MMU page size used by the plugin pool
CONFIG_MMU_PAGE_SIZE_64KB=y
CONFIG_MMU_PAGE_SIZE=0x10000

# Cache line size used when invalidating I-cache
CONFIG_ESP32S3_INSTRUCTION_CACHE_LINE_32B=y
CONFIG_ESP32S3_INSTRUCTION_CACHE_LINE_SIZE=32
CONFIG_ESP32S3_DATA_CACHE_LINE_32B=y
CONFIG_ESP32S3_DATA_CACHE_LINE_SIZE=32
```

其中最关键的是 `CONFIG_SPIRAM_XIP_FROM_PSRAM`、`CONFIG_SPIRAM_FETCH_INSTRUCTIONS`、`CONFIG_SPIRAM_RODATA` 和 64KB MMU page。没有这些配置，PSRAM exec alias 可能无法建立，或者 cache 同步和地址对齐逻辑不匹配。

## 构建和烧录

在 ESP-IDF PowerShell 中执行：

```powershell
C:\Espressif\frameworks\esp-idf-v5.5.1\export.ps1
cd C:\Users\atkio2\Documents\esp32base\L040_psram_plugin_idf
idf.py set-target esp32s3
idf.py -p COM18 build flash monitor
```

如果你的开发板串口不是 `COM18`，把命令里的端口改成实际端口。

## 预期输出

```text
I (...) L040_PLUGIN: ESP32-S3 PSRAM minimal plugin demo
I (...) L040_PLUGIN: pool write=0x3c...... exec=0x428..... paddr=...
I (...) L040_PLUGIN: plugin loaded: write=0x3c...... exec=0x428..... len=7
I (...) L040_PLUGIN: plugin returned 42
I (...) L040_PLUGIN: PASS: code was written through PSRAM data alias and executed through exec alias
```

## 关键注意点

- `write=0x3c...` 是 DBUS / D-cache 侧地址，用来 `memcpy`、校验、打印字节。
- `exec=0x428...` 是 IBUS / I-cache 侧地址，只用来取指执行。
- 不要用 C 指针读取 `exec` 地址上的字节；在 ESP32-S3 上这可能触发 `LoadStoreError`。
- 修改机器码后必须按顺序执行 D-cache writeback、I-cache invalidate、`isync`。
