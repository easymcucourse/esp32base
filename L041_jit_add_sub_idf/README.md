# L041 ESP32-S3 加减法解释器和 JIT

这个例子用于 YouTube 教学视频，目标是用最少概念说明：

- 解释运行：提前准备好 `add_func()` 和 `sub_func()`，解析表达式后逐步调用函数计算。
- JIT 运行：把同一个表达式翻译成几条 Xtensa LX7 机器码，复制到 PSRAM 执行区后直接调用。

串口终端输入：

```text
5-3+9
```

程序会输出解释器步骤、JIT 生成的机器码字节，以及两个结果是否一致。

也可以输入 benchmark 命令：

```text
bench:1+3+6
```

程序会先生成一次 JIT 代码，然后让解释器和 JIT 各运行 1000 次，显示总耗时和平均每次耗时。这个计时只比较“执行时间”，不把 JIT 编译时间算进去。

## 英文图示

![Static Compilation vs Interpretation vs JIT](compile-interpret-jit.svg)

## 教学重点

输入 `5-3+9` 后，解释器做的是：

```text
start = 5
sub(5, 3) = 2
add(2, 9) = 11
```

JIT 生成的代码做的是：

```asm
entry a1, 32
movi.n a2, 5
addi   a2, a2, -3
addi   a2, a2, 9
retw.n
```

`a2` 是 ESP32-S3 Xtensa windowed ABI 的返回值寄存器，所以 C 代码调用这个函数指针后会得到结果 `11`。

## benchmark 输出示例

输入：

```text
bench:1+3+6
```

输出会类似：

```text
JIT bytes: 36 41 00 ...
Benchmark loops = 1000
Expected result = 10
Interpreter total = ... us, avg = ... us/run
JIT total         = ... us, avg = ... us/run
PASS: benchmark results match
```

注意：这个例子为了教学简单，没有做完整表达式优化。解释器每次都会解析好的表达式并调用 `add_func()` / `sub_func()`；JIT 每次直接执行已经生成好的机器码。

## 构建和烧录

```powershell
C:\Espressif\frameworks\esp-idf-v5.5.1\export.ps1
cd C:\Users\atkio2\Documents\esp32base\L041_jit_add_sub_idf
idf.py set-target esp32s3
idf.py -p COM12 build flash monitor
```

端口按实际情况修改。之前实测开发板实际可用端口是 `COM12`。

## sdkconfig 必开项

JIT 代码放在 PSRAM 并通过 exec alias 执行，所以需要启用：

```ini
CONFIG_SPIRAM=y
CONFIG_SPIRAM_MODE_OCT=y
CONFIG_SPIRAM_SPEED_80M=y
CONFIG_SPIRAM_BOOT_INIT=y
CONFIG_SPIRAM_USE_MALLOC=y

CONFIG_SPIRAM_FETCH_INSTRUCTIONS=y
CONFIG_SPIRAM_RODATA=y
CONFIG_SPIRAM_XIP_FROM_PSRAM=y

CONFIG_MMU_PAGE_SIZE_64KB=y
CONFIG_MMU_PAGE_SIZE=0x10000

CONFIG_ESP32S3_INSTRUCTION_CACHE_LINE_32B=y
CONFIG_ESP32S3_INSTRUCTION_CACHE_LINE_SIZE=32
CONFIG_ESP32S3_DATA_CACHE_LINE_32B=y
CONFIG_ESP32S3_DATA_CACHE_LINE_SIZE=32
```

这些配置已经写在本工程的 `sdkconfig.defaults` 中。

## 简化限制

为了教学清楚，JIT 只支持小整数：

- 第一个数字：`0..95`
- 后续数字：`0..127`
- 后续 `+n` / `-n` 会变成 `addi a2,a2,imm`
- 表达式只支持数字、`+`、`-` 和空格

这不是完整脚本语言，只是一个最小 JIT 演示。
