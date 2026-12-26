/**
 * @file lsm6dsv16x_defs.h
 * @brief Register map and MIPI I3C constants for STMicroelectronics LSM6DSV16X.
 *        STMicroelectronics LSM6DSV16X 六轴 IMU 寄存器映射与 MIPI I3C 常量定义。
 *
 * @note All register addresses are verified against the LSM6DSV16X datasheet.
 *       Do NOT confuse with LSM6DSOX (for example, TAP_SRC is 0x46 on LSM6DSV16X,
 *       whereas it is 0x1C on LSM6DSOX).
 *       注意：所有寄存器地址均基于 LSM6DSV16X 官方数据手册，切勿与 LSM6DSOX 混淆
 *       （例如 LSM6DSV16X 的 TAP_SRC 寄存器位于 0x46，而 LSM6DSOX 位于 0x1C）。
 */

#pragma once

#include <stdint.h>

/* ============================================================================
 * 1. Device Identification & MIPI I3C Constants / 器件标识与 MIPI I3C 常量
 * ============================================================================ */

/** WHO_AM_I register address (read-only) / WHO_AM_I 芯片 ID 寄存器地址（只读） */
#define LSM6DSV16X_WHO_AM_I_REG           0x0F
/** Expected fixed WHO_AM_I value for LSM6DSV16X / LSM6DSV16X 固定芯片 ID 值 */
#define LSM6DSV16X_WHO_AM_I_VAL           0x70

/**
 * 7-bit static address when SA0/SDO pin is tied LOW (GND).
 * Corresponding 48-bit Provisional ID (PID): 02 08 00 70 12 0B.
 * Wins ENTDAA arbitration FIRST because its PID is numerically smaller.
 * SA0/SDO 引脚接 GND 时的 7 位静态地址（0x6A）。
 * 对应的 48 位临时 ID (PID) 为 02 08 00 70 12 0B，数值较小，在 ENTDAA 仲裁中先胜出。
 */
#define LSM6DSV16X_STATIC_ADDR_SA0_LOW    0x6A

/**
 * 7-bit static address when SA0/SDO pin is tied HIGH (VDD_IO).
 * Corresponding 48-bit Provisional ID (PID): 02 08 00 70 92 0B.
 * Wins ENTDAA arbitration SECOND after the SA0=LOW device gets its address.
 * SA0/SDO 引脚接 VDD_IO 时的 7 位静态地址（0x6B）。
 * 对应的 48 位临时 ID (PID) 为 02 08 00 70 92 0B，在 ENTDAA 仲裁中第二个获得动态地址。
 */
#define LSM6DSV16X_STATIC_ADDR_SA0_HIGH   0x6B

/** Expected DCR (Device Characteristics Register): 0x44 = 6-axis IMU / 预期 DCR 值：0x44 表示六轴 IMU */
#define LSM6DSV16X_DCR_EXPECTED           0x44
/**
 * Expected BCR (Bus Characteristics Register): 0x07
 * SDR mode, IBI capable, and IBI payload (MDB) included.
 * 预期 BCR 值：0x07，表示支持 SDR 模式、支持带内中断 (IBI) 且 IBI 携带载荷 (MDB)。
 */
#define LSM6DSV16X_BCR_EXPECTED           0x07

/**
 * ENEC Direct CCC data byte: bit 0 (ENINT) = 1 enables Target-Initiated IBI.
 * ENEC 定向命令数据字节：bit 0 (ENINT) = 1，允许从设备主动发起带内中断 (IBI)。
 */
#define I3C_CCC_ENEC_EVENT_IBI            0x01

/** SETMRL (0x8A) max read length in bytes (16 = 0x0010 big-endian) / SETMRL 最大读长度（16 字节，大端序） */
#define LSM6DSV16X_SETMRL_MAX_READ_LEN    16
/** SETMRL (0x8A) max IBI payload length in bytes (9 bytes) / SETMRL 最大 IBI 载荷长度（9 字节） */
#define LSM6DSV16X_SETMRL_MAX_IBI_LEN     9

/* ============================================================================
 * 2. LSM6DSV16X Register Addresses / LSM6DSV16X 寄存器地址映射
 * ============================================================================ */

/** Serial interface configuration register / 串行接口配置寄存器 */
#define LSM6DSV16X_REG_IF_CFG             0x03
/** INT1 pin / IBI routing control register / INT1 引脚与 IBI 事件映射控制寄存器 */
#define LSM6DSV16X_REG_INT1_CTRL          0x0D
/** INT2 pin routing control register / INT2 引脚事件映射控制寄存器 */
#define LSM6DSV16X_REG_INT2_CTRL          0x0E
/** Chip identification register (returns 0x70) / 芯片 ID 寄存器（返回值固定 0x70） */
#define LSM6DSV16X_REG_WHO_AM_I           0x0F
/** Accelerometer control register 1 (OP_MODE_XL, ODR_XL) / 加速度计控制寄存器 1（工作模式与输出速率） */
#define LSM6DSV16X_REG_CTRL1              0x10
/** Gyroscope control register 2 (OP_MODE_G, ODR_G) / 陀螺仪控制寄存器 2（工作模式与输出速率） */
#define LSM6DSV16X_REG_CTRL2              0x11
/** Control register 3 (BDU, IF_INC, SW_RESET) / 控制寄存器 3（块数据更新、地址自增、软复位） */
#define LSM6DSV16X_REG_CTRL3              0x12
/** Control register 5 (BUS_ACT_SEL[1:0], INT_EN_I3C) / 控制寄存器 5（I3C 总线可用时间与物理 INT 引脚开关） */
#define LSM6DSV16X_REG_CTRL5              0x14
/** Control register 8 (FS_XL[1:0] full-scale range) / 控制寄存器 8（加速度计量程配置） */
#define LSM6DSV16X_REG_CTRL8              0x17
/** Temperature output low byte / 内部温度输出低字节寄存器 */
#define LSM6DSV16X_REG_OUT_TEMP_L         0x20
/** Temperature output high byte / 内部温度输出高字节寄存器 */
#define LSM6DSV16X_REG_OUT_TEMP_H         0x21
/** Tap detection source register (NOTE: 0x46 on LSM6DSV16X!) / 敲击检测事件源寄存器（注意：LSM6DSV16X 为 0x46！） */
#define LSM6DSV16X_REG_TAP_SRC            0x46
/** Global embedded/basic interrupt enable register (bit 7 = INTERRUPTS_ENABLE) / 全局中断功能使能寄存器 */
#define LSM6DSV16X_REG_FUNCTIONS_ENABLE   0x50
/** Tap config register 0 (axis enable, LIR, filter) / 敲击配置寄存器 0（轴使能、锁存模式与滤波） */
#define LSM6DSV16X_REG_TAP_CFG0           0x56
/** Tap config register 1 (priority and X threshold) / 敲击配置寄存器 1（轴优先级与 X 轴阈值） */
#define LSM6DSV16X_REG_TAP_CFG1           0x57
/** Tap config register 2 (Y threshold) / 敲击配置寄存器 2（Y 轴阈值） */
#define LSM6DSV16X_REG_TAP_CFG2           0x58
/** 6D orientation & Z-axis tap threshold register / 6D 姿态与 Z 轴敲击阈值寄存器 */
#define LSM6DSV16X_REG_TAP_THS_6D         0x59
/** Tap duration, quiet, and shock window register / 敲击持续时间、静默窗口与冲击时间寄存器 */
#define LSM6DSV16X_REG_TAP_DUR            0x5A
/** Functions routing to INT1 (and I3C IBI) register / 基础事件路由至 INT1（及 I3C IBI）的寄存器 */
#define LSM6DSV16X_REG_MD1_CFG            0x5E

/* ============================================================================
 * 3. Register Configuration Values / 常用寄存器配置值
 * ============================================================================ */

/** CTRL1: High-performance mode (000), ODR_XL = 480 Hz (1000) / 高性能模式，加速度计输出速率 480 Hz */
#define LSM6DSV16X_CTRL1_XL_HP_480HZ      0x08
/** CTRL2: Gyroscope power-down mode (not needed for tap demo) / 陀螺仪掉电（敲击实验无需开启） */
#define LSM6DSV16X_CTRL2_G_POWER_DOWN     0x00
/** CTRL3: BDU=1 (bit 6) | IF_INC=1 (bit 2) / 开启块数据更新 (BDU) 与多字节地址自增 (IF_INC) */
#define LSM6DSV16X_CTRL3_BDU_IF_INC       0x44
/**
 * CTRL5: BUS_ACT_SEL = 01 (50 us bus available time for IBI),
 *        INT_EN_I3C = 0 (physical INT1/INT2 pads disabled in I3C mode).
 * BUS_ACT_SEL = 01（I3C IBI 总线空闲等待时间 50 us），关闭物理 INT 引脚仅走带内中断。
 */
#define LSM6DSV16X_CTRL5_BUS_AVB_50US     0x01
/** CTRL8: FS_XL = 01 (±4g accelerometer full scale) / 加速度计量程 ±4g */
#define LSM6DSV16X_CTRL8_FS_XL_4G         0x01
/** FUNCTIONS_ENABLE: bit 7 INTERRUPTS_ENABLE = 1 (required for tap/6D/WU/FF) / 全局使能基础中断功能（必须置 1） */
#define LSM6DSV16X_FUNC_EN_INTERRUPTS     0x80
/**
 * TAP_CFG0: TAP_X_EN(bit3) | TAP_Y_EN(bit2) | TAP_Z_EN(bit1) = 1, LIR(bit0) = 0 (pulsed).
 * 使能 X/Y/Z 三轴敲击检测，LIR = 0 采用脉冲模式（避免未及时读取源寄存器导致中断一直卡死）。
 */
#define LSM6DSV16X_TAP_CFG0_XYZ_PULSED    0x0E
/** Tap threshold ~1.28g at ±4g FS (8 * 4g / 25) / ±4g 量程下敲击阈值约 1.28g */
#define LSM6DSV16X_TAP_THS_DEFAULT        0x08
/** TAP_DUR: DUR=3 (double-tap gap), QUIET=1, SHOCK=2 / 双击间隔、静默窗与冲击窗参数 */
#define LSM6DSV16X_TAP_DUR_DEFAULT        0x36
/**
 * MD1_CFG: INT1_SINGLE_TAP (bit 6) | INT1_DOUBLE_TAP (bit 3) = 0x48.
 * Routes both single-tap and double-tap events to INT1, triggering I3C IBI.
 * 将单击与双击事件同时路由至 INT1 通道，从而在 I3C 模式下自动触发 IBI。
 */
#define LSM6DSV16X_MD1_SINGLE_DOUBLE_TAP  0x48

/* ============================================================================
 * 4. TAP_SRC (0x46) Bit Masks / 敲击事件源寄存器 (0x46) 位掩码
 * ============================================================================ */

/** Bit 0: Tap detected on Z-axis / Z 轴检测到敲击 */
#define LSM6DSV16X_TAP_SRC_Z_TAP          (1U << 0)
/** Bit 1: Tap detected on Y-axis / Y 轴检测到敲击 */
#define LSM6DSV16X_TAP_SRC_Y_TAP          (1U << 1)
/** Bit 2: Tap detected on X-axis / X 轴检测到敲击 */
#define LSM6DSV16X_TAP_SRC_X_TAP          (1U << 2)
/** Bit 3: Tap direction sign (0 = positive, 1 = negative) / 敲击方向符号（0 正向，1 负向） */
#define LSM6DSV16X_TAP_SRC_TAP_SIGN       (1U << 3)
/** Bit 4: Double-tap event detected / 检测到双击事件 */
#define LSM6DSV16X_TAP_SRC_DOUBLE_TAP     (1U << 4)
/** Bit 5: Single-tap event detected / 检测到单击事件 */
#define LSM6DSV16X_TAP_SRC_SINGLE_TAP     (1U << 5)
/** Bit 6: Tap interrupt active flag / 敲击中断激活总标志 */
#define LSM6DSV16X_TAP_SRC_TAP_IA         (1U << 6)

/* ============================================================================
 * 5. Temperature Conversion Constants / 温度换算常量
 * ============================================================================ */

/** Temperature sensitivity: 256 LSB / °C / 温度灵敏度：256 LSB/°C */
#define LSM6DSV16X_TEMP_SENSITIVITY       256.0f
/** Temperature zero-code offset: 25.0 °C / 温度零点偏移：25.0 °C */
#define LSM6DSV16X_TEMP_OFFSET_C          25.0f
