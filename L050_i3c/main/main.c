/**
 * @file main.c
 * @brief ESP-IDF v6.1.1 (ESP32-P4) video-tutorial demo:
 *        I3C Master mapped to SDA=GPIO33, SCL=GPIO32 driving DUAL LSM6DSV16X IMUs
 *        with automatic Dynamic Address Assignment (ENTDAA) and independent
 *        In-Band Interrupt (IBI) triggering on tap events.
 *
 *        ESP-IDF v6.1.1 (ESP32-P4) 视频教学演示代码：
 *        使用 SDA=GPIO33、SCL=GPIO32 建立 I3C 主机总线映射，挂载双 LSM6DSV16X 六轴 IMU，
 *        通过 ENTDAA 自动分配动态地址，并分别配置两颗芯片的敲击中断独立触发 IBI 带内中断。
 */

#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include "sdkconfig.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_attr.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/i3c_master.h"
#include "driver/i3c_master_i2c.h"
#include "driver/gpio.h"
#include "hal/i3c_master_ll.h"
#include "lsm6dsv16x_defs.h"

/* ============================================================================
 * Pin Mapping & Application Constants / 引脚映射与应用常量
 * ============================================================================ */

/** I3C SDA GPIO number (default: GPIO33) / I3C 数据线引脚（默认 GPIO33） */
#define I3C_MASTER_SDA_IO         ((gpio_num_t)CONFIG_I3C_MASTER_SDA_IO)
/** I3C SCL GPIO number (default: GPIO32) / I3C 时钟线引脚（默认 GPIO32） */
#define I3C_MASTER_SCL_IO         ((gpio_num_t)CONFIG_I3C_MASTER_SCL_IO)

/** Maximum number of LSM6DSV16X sensors managed in this demo / 本例程管理的 LSM6DSV16X 最大数量 */
#define MAX_LSM6DSV16X_COUNT      2
/** Maximum slots requested during ENTDAA scan / ENTDAA 自动扫描时允许发现的最大设备槽位 */
#define ENTDAA_MAX_SCAN_DEVICES   4
/** Timeout for synchronous I3C transfers (ms) / 同步 I3C 传输超时时间（毫秒） */
#define I3C_XFER_TIMEOUT_MS       1000
/** Length of FreeRTOS queue carrying IBI events from ISR to task / ISR 到任务的 IBI 事件队列深度 */
#define IBI_EVENT_QUEUE_LEN       16
/** Stack size for the IBI handler task (bytes) / IBI 事件处理任务栈大小（字节） */
#define IBI_TASK_STACK_SIZE       4096
/** Priority of the IBI handler task / IBI 事件处理任务优先级 */
#define IBI_TASK_PRIORITY         5
/** Interval for periodic temperature & status printout (ms) / 周期性打印温度与状态的间隔（毫秒） */
#define TEMP_POLL_INTERVAL_MS     3000

static const char *TAG = "L050_i3c_dual";

/* ============================================================================
 * Data Structures / 数据结构定义
 * ============================================================================ */

/**
 * @brief Lightweight snapshot passed from the I3C IBI ISR to the handler task.
 *        从 I3C IBI 中断服务函数 (ISR) 安全传递到 FreeRTOS 处理任务的事件快照。
 */
typedef struct {
    uint8_t sensor_index;                        /*!< Logical sensor index (0 or 1) / 传感器逻辑索引（0 或 1） */
    uint8_t dynamic_addr;                        /*!< Assigned 7-bit dynamic address / 已分配的 7 位动态地址 */
    uint8_t ibi_id;                              /*!< Raw IBI ID (dyn_addr << 1 | RnW) / 原始 IBI 标识符（动态地址左移1位+读写位） */
    uint8_t ibi_sts;                             /*!< Controller ACK/NACK status / 控制器对本次 IBI 的应答状态 */
    uint8_t data_len;                            /*!< Valid payload bytes (0..32) / 有效载荷字节数（包含 MDB） */
    uint8_t data[I3C_MASTER_IBI_DATA_SIZE_MAX];  /*!< Copied IBI payload bytes / 拷贝的 IBI 载荷数据 */
} ibi_event_msg_t;

/**
 * @brief Per-sensor runtime context bound as user_data to each device callback.
 *        每颗 LSM6DSV16X 独立的运行时上下文，作为 user_data 绑定到各自的中断回调。
 */
typedef struct {
    uint8_t index;                               /*!< Logical index (0 = IMU-0, 1 = IMU-1) / 逻辑索引 */
    const char *label;                           /*!< Human-readable tag for logs / 日志可读标签 */
    i3c_master_i3c_device_handle_t dev_handle;   /*!< ESP-IDF I3C device handle / ESP-IDF I3C 设备句柄 */
    i3c_device_information_t info;               /*!< Dynamic address, PID, BCR, DCR / 动态地址与设备特征信息 */
    QueueHandle_t ibi_queue;                     /*!< Shared queue for deferred IBI handling / 共享的 IBI 延迟处理队列 */
    uint32_t ibi_count;                          /*!< Total IBI events processed / 累计已处理的 IBI 次数 */
} lsm6dsv16x_sensor_t;

/*
 * Static (SRAM) storage ensures pointers passed to ISR callbacks stay valid
 * for the entire lifetime of the application (never allocate on app_main stack!).
 * 使用静态 SRAM 存储而非 app_main 栈变量，确保传入 ISR 回调的指针在整个生命周期内始终有效。
 */
static lsm6dsv16x_sensor_t s_sensors[MAX_LSM6DSV16X_COUNT];
static size_t s_sensor_count = 0;

/* ============================================================================
 * Low-Level Register Access Helpers / 底层寄存器读写辅助函数
 * ============================================================================ */

/**
 * @brief Write a single byte to an LSM6DSV16X register over I3C SDR.
 *        通过 I3C SDR 模式向 LSM6DSV16X 指定寄存器写入 1 字节。
 */
static esp_err_t lsm6dsv16x_write_reg(i3c_master_i3c_device_handle_t dev, uint8_t reg, uint8_t val)
{
    uint8_t tx_buf[2] = { reg, val };
    return i3c_master_i3c_device_transmit(dev, tx_buf, sizeof(tx_buf), I3C_XFER_TIMEOUT_MS);
}

/**
 * @brief Read one or more contiguous bytes starting at reg using Repeated START.
 *        使用重复起始条件 (Repeated START) 从指定寄存器连续读取多字节数据。
 */
static esp_err_t lsm6dsv16x_read_regs(i3c_master_i3c_device_handle_t dev, uint8_t reg, uint8_t *rx_buf, size_t len)
{
    return i3c_master_i3c_device_transmit_receive(dev, &reg, 1, rx_buf, len, I3C_XFER_TIMEOUT_MS);
}

/**
 * @brief Read the on-chip temperature sensor and convert it to Celsius.
 *        读取片内温度传感器寄存器并换算为摄氏度 (°C)。
 */
static esp_err_t lsm6dsv16x_read_temp_c(i3c_master_i3c_device_handle_t dev, float *out_temp_c)
{
    uint8_t raw[2] = { 0 };
    ESP_RETURN_ON_ERROR(lsm6dsv16x_read_regs(dev, LSM6DSV16X_REG_OUT_TEMP_L, raw, sizeof(raw)),
                        TAG, "Failed to read OUT_TEMP / 读取温度寄存器失败");

    int16_t temp_raw = (int16_t)(((uint16_t)raw[1] << 8) | raw[0]);
    *out_temp_c = ((float)temp_raw / LSM6DSV16X_TEMP_SENSITIVITY) + LSM6DSV16X_TEMP_OFFSET_C;
    return ESP_OK;
}

/* ============================================================================
 * IBI ISR Callback & Deferred Task / IBI 中断回调与延迟处理任务
 * ============================================================================ */

/**
 * @brief Per-device IBI callback executed in ISR context.
 *        每颗芯片触发 IBI 时在中断上下文 (ISR) 中执行的回调函数。
 *
 * @warning Keep ISR callbacks ultra-short! Never call ESP_LOGI or perform I3C
 *          register reads here. Copy the event data into a queue and wake the
 *          handler task instead.
 *          警告：ISR 回调必须极简！切勿在中断内打印日志或发起新的 I3C 读写传输，
 *          应仅拷贝事件数据入队并唤醒 FreeRTOS 处理任务。
 */
IRAM_ATTR static bool lsm6dsv16x_ibi_isr_cb(i3c_master_i3c_device_handle_t dev_handle,
                                            const i3c_master_ibi_info_t *evt_data,
                                            void *user_data)
{
    (void)dev_handle;
    lsm6dsv16x_sensor_t *sensor = (lsm6dsv16x_sensor_t *)user_data;
    BaseType_t high_task_woken = pdFALSE;

    if (sensor == NULL || sensor->ibi_queue == NULL || evt_data == NULL) {
        return false;
    }

    ibi_event_msg_t msg = {
        .sensor_index = sensor->index,
        .dynamic_addr = sensor->info.dynamic_addr,
        .ibi_id = evt_data->ibi_id,
        .ibi_sts = evt_data->ibi_sts,
        .data_len = evt_data->data_length,
    };

    if (msg.data_len > I3C_MASTER_IBI_DATA_SIZE_MAX) {
        msg.data_len = I3C_MASTER_IBI_DATA_SIZE_MAX;
    }
    if (msg.data_len > 0) {
        memcpy(msg.data, evt_data->ibi_data, msg.data_len);
    }

    xQueueSendFromISR(sensor->ibi_queue, &msg, &high_task_woken);
    return (high_task_woken == pdTRUE);
}

/**
 * @brief FreeRTOS task that processes IBI events from both LSM6DSV16X devices.
 *        统一处理两颗 LSM6DSV16X 发来的 IBI 事件的 FreeRTOS 任务。
 */
static void ibi_event_handler_task(void *arg)
{
    QueueHandle_t ibi_queue = (QueueHandle_t)arg;
    ibi_event_msg_t msg;

    ESP_LOGI(TAG, "IBI handler task started / IBI 处理任务已启动");

    while (true) {
        if (xQueueReceive(ibi_queue, &msg, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        if (msg.sensor_index >= s_sensor_count) {
            continue;
        }

        lsm6dsv16x_sensor_t *sensor = &s_sensors[msg.sensor_index];
        sensor->ibi_count++;

        /* Format optional IBI payload (first byte is MDB on MIPI I3C) / 格式化 IBI 载荷（首字节通常为 MDB） */
        char payload_str[3 * I3C_MASTER_IBI_DATA_SIZE_MAX + 1];
        size_t pos = 0;
        payload_str[0] = '\0';
        for (uint8_t i = 0; i < msg.data_len && pos + 4 < sizeof(payload_str); i++) {
            int n = snprintf(&payload_str[pos], sizeof(payload_str) - pos, "%02X ", msg.data[i]);
            if (n > 0) {
                pos += (size_t)n;
            }
        }

        ESP_LOGI(TAG,
                 "[IBI #%" PRIu32 "] %s | dyn_addr=0x%02X (ibi_id>>1=0x%02X, raw=0x%02X, sts=%u) | len=%u | payload=[%s]",
                 sensor->ibi_count,
                 sensor->label,
                 msg.dynamic_addr,
                 (unsigned)(msg.ibi_id >> 1),
                 msg.ibi_id,
                 msg.ibi_sts,
                 msg.data_len,
                 (msg.data_len > 0) ? payload_str : "none");

        /* Read TAP_SRC (0x46) from the EXACT sensor that triggered the IBI / 从触发本次 IBI 的那颗芯片读取 TAP_SRC (0x46) */
        uint8_t tap_src = 0;
        esp_err_t ret = lsm6dsv16x_read_regs(sensor->dev_handle, LSM6DSV16X_REG_TAP_SRC, &tap_src, 1);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "  -> %s failed to read TAP_SRC (0x46): %s / 读取敲击源寄存器失败",
                     sensor->label, esp_err_to_name(ret));
            continue;
        }

        const char *axis = "unknown";
        if (tap_src & LSM6DSV16X_TAP_SRC_X_TAP) {
            axis = "X";
        } else if (tap_src & LSM6DSV16X_TAP_SRC_Y_TAP) {
            axis = "Y";
        } else if (tap_src & LSM6DSV16X_TAP_SRC_Z_TAP) {
            axis = "Z";
        }

        const char *dir = (tap_src & LSM6DSV16X_TAP_SRC_TAP_SIGN) ? "negative (-)" : "positive (+)";
        const char *kind = "TAP";
        if (tap_src & LSM6DSV16X_TAP_SRC_DOUBLE_TAP) {
            kind = "DOUBLE TAP";
        } else if (tap_src & LSM6DSV16X_TAP_SRC_SINGLE_TAP) {
            kind = "SINGLE TAP";
        }

        if (tap_src & (LSM6DSV16X_TAP_SRC_TAP_IA | LSM6DSV16X_TAP_SRC_SINGLE_TAP | LSM6DSV16X_TAP_SRC_DOUBLE_TAP)) {
            ESP_LOGI(TAG, "  -> %s event: %s | axis=%s | dir=%s | TAP_SRC=0x%02X",
                     sensor->label, kind, axis, dir, tap_src);
        } else {
            ESP_LOGI(TAG, "  -> %s IBI acknowledged | TAP_SRC=0x%02X", sensor->label, tap_src);
        }
    }
}

/* ============================================================================
 * Per-Device I3C + Tap-to-IBI Configuration / 单颗芯片 I3C 与敲击 IBI 配置
 * ============================================================================ */

/**
 * @brief Configure SETMRL, master IBI policy, ISR callback, tap engine, and ENEC
 *        for a single LSM6DSV16X device.
 *        为单颗 LSM6DSV16X 配置 SETMRL、主机侧 IBI 策略、中断回调、敲击检测引擎及 ENEC。
 */
static esp_err_t lsm6dsv16x_configure_tap_and_ibi(i3c_master_bus_handle_t bus_handle,
                                                  lsm6dsv16x_sensor_t *sensor)
{
    uint8_t addr = sensor->info.dynamic_addr;

    ESP_LOGI(TAG, "Configuring %s (dyn_addr=0x%02X) / 开始配置 %s (动态地址=0x%02X)...",
             sensor->label, addr, sensor->label, addr);

    /* 1) Direct CCC SETMRL (0x8A): set max read length (big-endian) and max IBI payload length
     *    定向 CCC SETMRL (0x8A)：设置最大读字节数（大端序）和最大 IBI 载荷长度 */
    uint8_t mrl_data[3] = {
        (uint8_t)((LSM6DSV16X_SETMRL_MAX_READ_LEN >> 8) & 0xFF),
        (uint8_t)(LSM6DSV16X_SETMRL_MAX_READ_LEN & 0xFF),
        LSM6DSV16X_SETMRL_MAX_IBI_LEN,
    };
    i3c_master_ccc_transfer_config_t setmrl_ccc = {
        .ccc_command = I3C_CCC_SETMRL_DIRECT,
        .direction = I3C_MASTER_TRANSFER_DIRECTION_WRITE,
        .device_address = addr,
        .data = mrl_data,
        .data_size = sizeof(mrl_data),
    };
    ESP_LOGI(TAG, "  [1/5] SETMRL_DIRECT (0x8A): MRL=%u, MaxIBI=%u",
             LSM6DSV16X_SETMRL_MAX_READ_LEN, LSM6DSV16X_SETMRL_MAX_IBI_LEN);
    ESP_RETURN_ON_ERROR(i3c_master_transfer_ccc(bus_handle, &setmrl_ccc),
                        TAG, "%s SETMRL failed", sensor->label);

    /* 2) Master-side IBI policy: accept IBI & receive payload bytes (MDB + optional data)
     *    主机侧 IBI 策略：允许接收该动态地址的 IBI 并读取其载荷字节 */
    i3c_ibi_config_t ibi_cfg = {
        .enable_ibi = true,
        .enable_ibi_payload = true,
    };
    ESP_LOGI(TAG, "  [2/5] Master IBI config: enable_ibi=1, enable_ibi_payload=1");
    ESP_RETURN_ON_ERROR(i3c_master_i3c_device_ibi_config(sensor->dev_handle, &ibi_cfg),
                        TAG, "%s ibi_config failed", sensor->label);

    /* 3) Register per-device ISR callback with sensor pointer as user_data
     *    注册该设备专属的中断回调，并将对应 sensor 上下文作为 user_data 传入 */
    i3c_master_i3c_event_callbacks_t cbs = {
        .on_trans_done = NULL,
        .on_ibi = lsm6dsv16x_ibi_isr_cb,
    };
    ESP_LOGI(TAG, "  [3/5] Register ISR callback (user_data=%p, label=%s)",
             (void *)sensor, sensor->label);
    ESP_RETURN_ON_ERROR(i3c_master_i3c_device_register_event_callbacks(sensor->dev_handle, &cbs, sensor),
                        TAG, "%s register callback failed", sensor->label);

    /* 4) Configure LSM6DSV16X registers for accelerometer + tap detection -> INT1 -> IBI
     *    配置 LSM6DSV16X 内部寄存器：开启加速度计与敲击检测，并经 INT1 通道触发 I3C IBI */
    ESP_LOGI(TAG, "  [4/5] Writing LSM6DSV16X Tap/CTRL registers (480Hz, +-4g, INT1->IBI)...");
    ESP_RETURN_ON_ERROR(lsm6dsv16x_write_reg(sensor->dev_handle, LSM6DSV16X_REG_CTRL3,
                                             LSM6DSV16X_CTRL3_BDU_IF_INC), TAG, "CTRL3 failed");
    ESP_RETURN_ON_ERROR(lsm6dsv16x_write_reg(sensor->dev_handle, LSM6DSV16X_REG_INT1_CTRL, 0x00),
                        TAG, "INT1_CTRL failed");
    ESP_RETURN_ON_ERROR(lsm6dsv16x_write_reg(sensor->dev_handle, LSM6DSV16X_REG_INT2_CTRL, 0x00),
                        TAG, "INT2_CTRL failed");
    ESP_RETURN_ON_ERROR(lsm6dsv16x_write_reg(sensor->dev_handle, LSM6DSV16X_REG_CTRL1,
                                             LSM6DSV16X_CTRL1_XL_HP_480HZ), TAG, "CTRL1 failed");
    ESP_RETURN_ON_ERROR(lsm6dsv16x_write_reg(sensor->dev_handle, LSM6DSV16X_REG_CTRL2,
                                             LSM6DSV16X_CTRL2_G_POWER_DOWN), TAG, "CTRL2 failed");
    ESP_RETURN_ON_ERROR(lsm6dsv16x_write_reg(sensor->dev_handle, LSM6DSV16X_REG_CTRL8,
                                             LSM6DSV16X_CTRL8_FS_XL_4G), TAG, "CTRL8 failed");
    ESP_RETURN_ON_ERROR(lsm6dsv16x_write_reg(sensor->dev_handle, LSM6DSV16X_REG_CTRL5,
                                             LSM6DSV16X_CTRL5_BUS_AVB_50US), TAG, "CTRL5 failed");

    /* Tap thresholds, windows, and axis enable / 敲击检测轴使能、阈值与时间窗口配置 */
    ESP_RETURN_ON_ERROR(lsm6dsv16x_write_reg(sensor->dev_handle, LSM6DSV16X_REG_TAP_CFG0,
                                             LSM6DSV16X_TAP_CFG0_XYZ_PULSED), TAG, "TAP_CFG0 failed");
    ESP_RETURN_ON_ERROR(lsm6dsv16x_write_reg(sensor->dev_handle, LSM6DSV16X_REG_TAP_CFG1,
                                             LSM6DSV16X_TAP_THS_DEFAULT), TAG, "TAP_CFG1 failed");
    ESP_RETURN_ON_ERROR(lsm6dsv16x_write_reg(sensor->dev_handle, LSM6DSV16X_REG_TAP_CFG2,
                                             LSM6DSV16X_TAP_THS_DEFAULT), TAG, "TAP_CFG2 failed");
    ESP_RETURN_ON_ERROR(lsm6dsv16x_write_reg(sensor->dev_handle, LSM6DSV16X_REG_TAP_THS_6D,
                                             LSM6DSV16X_TAP_THS_DEFAULT), TAG, "TAP_THS_6D failed");
    ESP_RETURN_ON_ERROR(lsm6dsv16x_write_reg(sensor->dev_handle, LSM6DSV16X_REG_TAP_DUR,
                                             LSM6DSV16X_TAP_DUR_DEFAULT), TAG, "TAP_DUR failed");
    ESP_RETURN_ON_ERROR(lsm6dsv16x_write_reg(sensor->dev_handle, LSM6DSV16X_REG_MD1_CFG,
                                             LSM6DSV16X_MD1_SINGLE_DOUBLE_TAP), TAG, "MD1_CFG failed");
    /* Crucial on LSM6DSV16X: enable basic interrupt engine (bit 7) / 关键一步：全局开启基础中断引擎 */
    ESP_RETURN_ON_ERROR(lsm6dsv16x_write_reg(sensor->dev_handle, LSM6DSV16X_REG_FUNCTIONS_ENABLE,
                                             LSM6DSV16X_FUNC_EN_INTERRUPTS), TAG, "FUNCTIONS_ENABLE failed");

    /* 5) Target-side Direct CCC ENEC (0x80): authorize this sensor to initiate IBI
     *    从设备侧定向 CCC ENEC (0x80)：正式允许这颗芯片主动发起 IBI 中断 */
    uint8_t enec_val = I3C_CCC_ENEC_EVENT_IBI;
    i3c_master_ccc_transfer_config_t enec_ccc = {
        .ccc_command = I3C_CCC_ENEC_DIRECT,
        .direction = I3C_MASTER_TRANSFER_DIRECTION_WRITE,
        .device_address = addr,
        .data = &enec_val,
        .data_size = 1,
    };
    ESP_LOGI(TAG, "  [5/5] ENEC_DIRECT (0x80): data=0x%02X (enable target IBI)", enec_val);
    ESP_RETURN_ON_ERROR(i3c_master_transfer_ccc(bus_handle, &enec_ccc),
                        TAG, "%s ENEC failed", sensor->label);

    ESP_LOGI(TAG, "%s (dyn_addr=0x%02X) Tap-to-IBI configured successfully / 敲击触发 IBI 配置成功",
             sensor->label, addr);
    return ESP_OK;
}

/* ============================================================================
 * Automated Bus Diagnostic Helpers / 自动总线诊断辅助函数
 * ============================================================================ */

/**
 * @brief Electrical check on GPIO32 & GPIO33 using plain GPIO pulls & OD cross-check.
 *        用纯 GPIO 上下拉和开漏交叉测试检查 GPIO32/GPIO33 的外部上拉、对地短路和互短状态。
 */
static void gpio_electrical_bus_check(void)
{
    ESP_LOGI(TAG, "------------------------------------------------------------------");
    ESP_LOGI(TAG, "[ELEC] Plain GPIO electrical check on GPIO32 & GPIO33...");

    i3c_master_ll_enable_internal_pullup(GPIO_NUM_32, false);
    i3c_master_ll_enable_internal_pullup(GPIO_NUM_33, false);
    gpio_reset_pin(GPIO_NUM_32);
    gpio_reset_pin(GPIO_NUM_33);

    /* 1) Floating read / 浮空读取 */
    gpio_config_t io_cfg = {
        .pin_bit_mask = (1ULL << GPIO_NUM_32) | (1ULL << GPIO_NUM_33),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_cfg);
    esp_rom_delay_us(200);
    ESP_LOGI(TAG, "[ELEC]   FLOATING : GPIO32=%d, GPIO33=%d",
             gpio_get_level(GPIO_NUM_32), gpio_get_level(GPIO_NUM_33));

    /* 2) Weak pulldown (~45k): reads 1 ONLY if an external pull-up (e.g. Akizuki J1) is active
     *    弱下拉读取：若仍为 1 说明总线上存在有效的外部上拉电阻（例如秋月模块 J1 已短接） */
    io_cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    io_cfg.pull_down_en = GPIO_PULLDOWN_ENABLE;
    gpio_config(&io_cfg);
    esp_rom_delay_us(200);
    int pd32 = gpio_get_level(GPIO_NUM_32);
    int pd33 = gpio_get_level(GPIO_NUM_33);
    ESP_LOGI(TAG, "[ELEC]   PULLDOWN : GPIO32=%d, GPIO33=%d (1 = external pull-up present)", pd32, pd33);

    /* 3) Weak pullup (~45k): reads 0 if shorted to GND or clamped by unpowered chip
     *    弱上拉读取：若仍为 0 说明对地短路或被未上电芯片钳位拉低 */
    io_cfg.pull_up_en = GPIO_PULLUP_ENABLE;
    io_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    gpio_config(&io_cfg);
    esp_rom_delay_us(200);
    int pu32 = gpio_get_level(GPIO_NUM_32);
    int pu33 = gpio_get_level(GPIO_NUM_33);
    ESP_LOGI(TAG, "[ELEC]   PULLUP   : GPIO32=%d, GPIO33=%d (0 = shorted/clamped LOW)", pu32, pu33);

    /* 4) Cross-short check in open-drain mode / 开漏交叉短路检测 */
    io_cfg.mode = GPIO_MODE_INPUT_OUTPUT_OD;
    io_cfg.pull_up_en = GPIO_PULLUP_ENABLE;
    io_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    gpio_config(&io_cfg);
    gpio_set_level(GPIO_NUM_32, 0);
    gpio_set_level(GPIO_NUM_33, 1);
    esp_rom_delay_us(100);
    int g33_when_32_low = gpio_get_level(GPIO_NUM_33);

    gpio_set_level(GPIO_NUM_32, 1);
    gpio_set_level(GPIO_NUM_33, 0);
    esp_rom_delay_us(100);
    int g32_when_33_low = gpio_get_level(GPIO_NUM_32);

    gpio_set_level(GPIO_NUM_32, 1);
    gpio_set_level(GPIO_NUM_33, 1);
    esp_rom_delay_us(100);
    ESP_LOGI(TAG, "[ELEC]   X-SHORT  : g33_when_32_low=%d, g32_when_33_low=%d (0 = shorted together!)",
             g33_when_32_low, g32_when_33_low);

    gpio_reset_pin(GPIO_NUM_32);
    gpio_reset_pin(GPIO_NUM_33);
}

/* Minimal open-drain bit-banged I2C helpers (~50 kHz) / 简易软件开漏 I2C 辅助函数 */
static inline void bb_i2c_delay(void) { esp_rom_delay_us(10); }

static void bb_i2c_start(gpio_num_t sda, gpio_num_t scl)
{
    gpio_set_level(sda, 1);
    gpio_set_level(scl, 1);
    bb_i2c_delay();
    gpio_set_level(sda, 0);
    bb_i2c_delay();
    gpio_set_level(scl, 0);
    bb_i2c_delay();
}

static void bb_i2c_stop(gpio_num_t sda, gpio_num_t scl)
{
    gpio_set_level(sda, 0);
    bb_i2c_delay();
    gpio_set_level(scl, 1);
    bb_i2c_delay();
    gpio_set_level(sda, 1);
    bb_i2c_delay();
}

static bool bb_i2c_write_byte(gpio_num_t sda, gpio_num_t scl, uint8_t byte)
{
    for (int i = 7; i >= 0; i--) {
        gpio_set_level(sda, (byte >> i) & 1);
        bb_i2c_delay();
        gpio_set_level(scl, 1);
        bb_i2c_delay();
        gpio_set_level(scl, 0);
    }
    gpio_set_level(sda, 1);
    bb_i2c_delay();
    gpio_set_level(scl, 1);
    bb_i2c_delay();
    bool ack = (gpio_get_level(sda) == 0);
    gpio_set_level(scl, 0);
    bb_i2c_delay();
    return ack;
}

static uint8_t bb_i2c_read_byte(gpio_num_t sda, gpio_num_t scl, bool send_ack)
{
    uint8_t val = 0;
    gpio_set_level(sda, 1);
    for (int i = 7; i >= 0; i--) {
        bb_i2c_delay();
        gpio_set_level(scl, 1);
        bb_i2c_delay();
        if (gpio_get_level(sda)) {
            val |= (uint8_t)(1U << i);
        }
        gpio_set_level(scl, 0);
    }
    gpio_set_level(sda, send_ack ? 0 : 1);
    bb_i2c_delay();
    gpio_set_level(scl, 1);
    bb_i2c_delay();
    gpio_set_level(scl, 0);
    gpio_set_level(sda, 1);
    bb_i2c_delay();
    return val;
}

static bool bb_i2c_read_reg(gpio_num_t sda, gpio_num_t scl, uint8_t addr, uint8_t reg, uint8_t *out_val)
{
    bb_i2c_start(sda, scl);
    if (!bb_i2c_write_byte(sda, scl, (uint8_t)((addr << 1) | 0))) {
        bb_i2c_stop(sda, scl);
        return false;
    }
    if (!bb_i2c_write_byte(sda, scl, reg)) {
        bb_i2c_stop(sda, scl);
        return false;
    }
    bb_i2c_start(sda, scl);
    if (!bb_i2c_write_byte(sda, scl, (uint8_t)((addr << 1) | 1))) {
        bb_i2c_stop(sda, scl);
        return false;
    }
    *out_val = bb_i2c_read_byte(sda, scl, false);
    bb_i2c_stop(sda, scl);
    return true;
}

/**
 * @brief Completely bypass I3C_MST and scan I2C addresses 0x08..0x77 via bit-banging.
 *        完全绕过 I3C_MST 外设，用软件开漏 I2C (~50 kHz) 扫描 0x08..0x77。
 */
static void bb_i2c_scan(gpio_num_t sda, gpio_num_t scl, const char *label)
{
    ESP_LOGI(TAG, "------------------------------------------------------------------");
    ESP_LOGI(TAG, "[BB-I2C] Scanning %s (~50 kHz, 2.4K I3C pull-up)...", label);

    gpio_reset_pin(sda);
    gpio_reset_pin(scl);
    gpio_config_t io_cfg = {
        .pin_bit_mask = (1ULL << sda) | (1ULL << scl),
        .mode = GPIO_MODE_INPUT_OUTPUT_OD,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_cfg);
    gpio_set_level(sda, 1);
    gpio_set_level(scl, 1);
    i3c_master_ll_enable_internal_pullup(sda, true);
    i3c_master_ll_set_internal_pullup_value(sda, I3C_MASTER_INTERNAL_PULLUP_RESISTOR_2_4K);
    i3c_master_ll_enable_internal_pullup(scl, true);
    i3c_master_ll_set_internal_pullup_value(scl, I3C_MASTER_INTERNAL_PULLUP_RESISTOR_2_4K);
    esp_rom_delay_us(100);

    /* 9-clock bus recovery pulse in case a slave holds SDA low / 9 个恢复时钟脉冲 */
    for (int i = 0; i < 9; i++) {
        gpio_set_level(scl, 0);
        bb_i2c_delay();
        gpio_set_level(scl, 1);
        bb_i2c_delay();
    }
    bb_i2c_stop(sda, scl);
    ESP_LOGI(TAG, "[BB-I2C] Idle after recovery: SDA=%d, SCL=%d",
             gpio_get_level(sda), gpio_get_level(scl));

    size_t hits = 0;
    for (uint8_t addr = 0x08; addr <= 0x77; addr++) {
        bb_i2c_start(sda, scl);
        bool ack = bb_i2c_write_byte(sda, scl, (uint8_t)((addr << 1) | 0));
        bb_i2c_stop(sda, scl);
        if (ack) {
            hits++;
            uint8_t who = 0, if_cfg = 0, ctrl5 = 0;
            bool ok_w = bb_i2c_read_reg(sda, scl, addr, LSM6DSV16X_REG_WHO_AM_I, &who);
            bool ok_i = bb_i2c_read_reg(sda, scl, addr, LSM6DSV16X_REG_IF_CFG, &if_cfg);
            bool ok_c = bb_i2c_read_reg(sda, scl, addr, LSM6DSV16X_REG_CTRL5, &ctrl5);
            ESP_LOGI(TAG, "[BB-I2C]   HIT addr=0x%02X | WHO_AM_I(0x0F)=0x%02X(%d) | IF_CFG(0x03)=0x%02X(%d) | CTRL5(0x14)=0x%02X(%d)",
                     addr, who, ok_w, if_cfg, ok_i, ctrl5, ok_c);
        }
    }
    ESP_LOGI(TAG, "[BB-I2C] Scan complete (%s): %u device(s) ACKed", label, (unsigned)hits);

    i3c_master_ll_enable_internal_pullup(sda, false);
    i3c_master_ll_enable_internal_pullup(scl, false);
    gpio_reset_pin(sda);
    gpio_reset_pin(scl);
}

/**
 * @brief Probe legacy I2C static addresses (0x6A/0x6B and optional full scan)
 *        plus ENTDAA on a specific (SDA, SCL, pull-up, OD freq) combination.
 *        在指定 (SDA, SCL, 上拉阻值, 开漏频率) 组合下执行 I2C 静态地址探测
 *        （0x6A/0x6B 及可选全扫）与 ENTDAA 扫描。
 */
static void i3c_diagnostic_probe_bus(gpio_num_t sda,
                                     gpio_num_t scl,
                                     i3c_master_internal_pullup_resistor_val_t pu_val,
                                     const char *pu_name,
                                     uint32_t od_hz,
                                     bool do_full_i2c_scan)
{
    ESP_LOGI(TAG, "------------------------------------------------------------------");
    ESP_LOGI(TAG, "[DIAG] Probing SDA=GPIO%d, SCL=GPIO%d, pullup=%s, OD=%" PRIu32 " Hz",
             sda, scl, pu_name, od_hz);

    i3c_master_bus_config_t cfg = {
        .sda_io_num = sda,
        .scl_io_num = scl,
        .clock_source = I3C_MASTER_CLK_SRC_DEFAULT,
        .i3c_scl_freq_hz_od = od_hz,
        .i3c_scl_freq_hz_pp = 1000000,
        .i3c_scl_od_duty_cycle = 0.5f,
        .i3c_scl_pp_duty_cycle = 0.5f,
        .i3c_sda_od_hold_time_ns = 25,
        .i3c_sda_pp_hold_time_ns = 0,
        .entdaa_device_num = ENTDAA_MAX_SCAN_DEVICES,
        .internal_pullup_resistor_val = pu_val,
        .flags = {
            .ibi_rstart_trans_en = 1,
            .ibi_no_auto_disable = 1,
        },
    };

    i3c_master_bus_handle_t bus = NULL;
    esp_err_t ret = i3c_new_master_bus(&cfg, &bus);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "[DIAG] i3c_new_master_bus failed: %s", esp_err_to_name(ret));
        return;
    }

    if (pu_val != I3C_MASTER_INTERNAL_PULLUP_RESISTOR_DISABLED) {
        /* Apply ESP-IDF v6.1.1 SCL internal pull-up workaround / 规避 IDF v6.1.1 漏配 SCL 上拉的 bug */
        if (scl == GPIO_NUM_32 || scl == GPIO_NUM_33) {
            i3c_master_ll_enable_internal_pullup(scl, true);
            i3c_master_ll_set_internal_pullup_value(scl, pu_val);
        }
    } else {
        i3c_master_ll_enable_internal_pullup(GPIO_NUM_32, false);
        i3c_master_ll_enable_internal_pullup(GPIO_NUM_33, false);
    }

    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_LOGI(TAG, "[DIAG] Idle levels: SDA(GPIO%d)=%d, SCL(GPIO%d)=%d",
             sda, gpio_get_level(sda), scl, gpio_get_level(scl));

    /* 1) Probe expected LSM6DSV16X static I2C addresses 0x6A and 0x6B at 100 kHz */
    static const uint8_t k_static_addrs[2] = {
        LSM6DSV16X_STATIC_ADDR_SA0_LOW,
        LSM6DSV16X_STATIC_ADDR_SA0_HIGH,
    };
    bool found_expected_i2c = false;

    for (size_t i = 0; i < 2; i++) {
        uint8_t addr = k_static_addrs[i];
        i3c_device_i2c_config_t i2c_cfg = {
            .device_address = addr,
            .scl_freq_hz = 100000,
        };
        i3c_master_i2c_device_handle_t i2c_dev = NULL;
        ret = i3c_master_bus_add_i2c_device(bus, &i2c_cfg, &i2c_dev);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "[DIAG] I2C add 0x%02X failed: %s", addr, esp_err_to_name(ret));
            continue;
        }

        uint8_t reg_who = LSM6DSV16X_REG_WHO_AM_I;
        uint8_t reg_if = LSM6DSV16X_REG_IF_CFG;
        uint8_t reg_c5 = LSM6DSV16X_REG_CTRL5;
        uint8_t val_who = 0, val_if = 0, val_c5 = 0;

        esp_err_t r_who = i3c_master_i2c_device_transmit_receive(i2c_dev, &reg_who, 1, &val_who, 1, 100);
        esp_err_t r_if = i3c_master_i2c_device_transmit_receive(i2c_dev, &reg_if, 1, &val_if, 1, 100);
        esp_err_t r_c5 = i3c_master_i2c_device_transmit_receive(i2c_dev, &reg_c5, 1, &val_c5, 1, 100);

        if (r_who == ESP_OK || r_if == ESP_OK || r_c5 == ESP_OK) {
            found_expected_i2c = true;
            ESP_LOGI(TAG, "[DIAG] I2C 0x%02X ACK! WHO_AM_I(0x0F)=0x%02X (%s) | IF_CFG(0x03)=0x%02X (%s) | CTRL5(0x14)=0x%02X (%s)",
                     addr,
                     val_who, esp_err_to_name(r_who),
                     val_if, esp_err_to_name(r_if),
                     val_c5, esp_err_to_name(r_c5));
        } else {
            ESP_LOGW(TAG, "[DIAG] I2C 0x%02X NACK/err: WHO=%s", addr, esp_err_to_name(r_who));
        }

        ESP_ERROR_CHECK(i3c_master_bus_rm_i2c_device(i2c_dev));
    }

    /* 2) Optional full I2C scan 0x08..0x77 if neither 0x6A nor 0x6B answered */
    if (!found_expected_i2c && do_full_i2c_scan) {
        ESP_LOGI(TAG, "[DIAG] Neither 0x6A nor 0x6B responded; running full I2C scan 0x08..0x77...");
        size_t any_found = 0;
        for (uint8_t addr = 0x08; addr <= 0x77; addr++) {
            i3c_device_i2c_config_t i2c_cfg = {
                .device_address = addr,
                .scl_freq_hz = 100000,
            };
            i3c_master_i2c_device_handle_t i2c_dev = NULL;
            if (i3c_master_bus_add_i2c_device(bus, &i2c_cfg, &i2c_dev) != ESP_OK) {
                continue;
            }
            uint8_t reg = LSM6DSV16X_REG_WHO_AM_I;
            uint8_t val = 0;
            esp_err_t r = i3c_master_i2c_device_transmit_receive(i2c_dev, &reg, 1, &val, 1, 50);
            if (r == ESP_OK) {
                any_found++;
                ESP_LOGI(TAG, "[DIAG]   I2C scan hit: addr=0x%02X, reg(0x0F)=0x%02X", addr, val);
            }
            ESP_ERROR_CHECK(i3c_master_bus_rm_i2c_device(i2c_dev));
        }
        ESP_LOGI(TAG, "[DIAG] Full I2C scan finished, %u device(s) responded", (unsigned)any_found);
    }

    /* 3) Send RSTDAA + ENTDAA and report any discovered I3C devices.
     *    Safety guard: skip RSTDAA/ENTDAA if internal pull-up is DISABLED because
     *    ESP-IDF v6.1.1 calls xQueueReceive(..., portMAX_DELAY) and hangs on timeout. */
    if (pu_val == I3C_MASTER_INTERNAL_PULLUP_RESISTOR_DISABLED) {
        ESP_LOGW(TAG, "[DIAG] Skipping RSTDAA/ENTDAA with pullup=DISABLED to avoid IDF infinite wait");
        ESP_ERROR_CHECK(i3c_del_master_bus(bus));
        return;
    }

    i3c_master_ccc_transfer_config_t rst_ccc = {
        .ccc_command = I3C_CCC_RSTDAA,
        .direction = I3C_MASTER_TRANSFER_DIRECTION_WRITE,
        .device_address = 0,
        .data = NULL,
        .data_size = 0,
    };
    (void)i3c_master_transfer_ccc(bus, &rst_ccc);

    i3c_master_i3c_device_table_handle_t tbl = NULL;
    esp_err_t sret = i3c_master_scan_devices_by_entdaa(bus, &tbl);
    if (sret == ESP_OK && tbl != NULL) {
        size_t cnt = 0;
        ESP_ERROR_CHECK(i3c_master_get_device_count(tbl, &cnt));
        ESP_LOGI(TAG, "[DIAG] ENTDAA FOUND %u I3C device(s)!", (unsigned)cnt);
        for (size_t i = 0; i < cnt; i++) {
            i3c_master_i3c_device_handle_t dev = NULL;
            i3c_device_information_t info = { 0 };
            ESP_ERROR_CHECK(i3c_master_get_device_handle(tbl, i, &dev));
            ESP_ERROR_CHECK(i3c_master_i3c_device_get_info(dev, &info));
            ESP_LOGI(TAG, "[DIAG]   [%u] dyn_addr=0x%02X | PID=0x%012" PRIX64 " | BCR=0x%02X | DCR=0x%02X",
                     (unsigned)i, info.dynamic_addr, info.pid, info.bcr, info.dcr);
            ESP_ERROR_CHECK(i3c_master_bus_rm_i3c_device(dev));
        }
        ESP_ERROR_CHECK(i3c_master_free_device_handle_table(tbl));
    } else {
        ESP_LOGW(TAG, "[DIAG] ENTDAA found 0 devices (ret=%s)", esp_err_to_name(sret));
    }

    ESP_ERROR_CHECK(i3c_del_master_bus(bus));
}

/* ============================================================================
 * Main Application Entry / 主函数入口（教学六步流程）
 * ============================================================================ */

void app_main(void)
{
    /* Wait briefly so the USB-Serial/JTAG host monitor (COM12) captures early boot logs
     * 短暂等待，确保上位机串口监视器在复位后能完整捕获第 1~5 步日志 */
    vTaskDelay(pdMS_TO_TICKS(1500));

    /* Enable ESP-IDF I3C master driver DEBUG logs (parity, ENTDAA discovery, NACK details)
     * 开启 ESP-IDF I3C 主机驱动 DEBUG 日志，便于观察奇偶校验、ENTDAA 枚举与 NACK 详情 */
    esp_log_level_set("i3c.master", ESP_LOG_DEBUG);

    ESP_LOGI(TAG, "==================================================================");
    ESP_LOGI(TAG, "L050: ESP-IDF v6.1 I3C Dual LSM6DSV16X ENTDAA + IBI Demo");
    ESP_LOGI(TAG, "Pin mapping / 引脚映射: SDA = GPIO%d, SCL = GPIO%d",
             I3C_MASTER_SDA_IO, I3C_MASTER_SCL_IO);
    ESP_LOGI(TAG, "Clock / 时钟: OD = %d Hz, PP = %d Hz",
             CONFIG_I3C_SCL_OD_FREQ_HZ, CONFIG_I3C_SCL_PP_FREQ_HZ);
    ESP_LOGI(TAG, "==================================================================");

    /* ------------------------------------------------------------------------
     * Stage 1: Create I3C Master Bus (SDA=GPIO33, SCL=GPIO32)
     * 第 1 步：创建 I3C 主机总线，映射 SDA=GPIO33、SCL=GPIO32
     * ------------------------------------------------------------------------ */
    ESP_LOGI(TAG, "[Stage 1] Creating I3C master bus / 第 1 步：创建 I3C 主机总线...");
    i3c_master_bus_config_t bus_cfg = {
        .sda_io_num = I3C_MASTER_SDA_IO,
        .scl_io_num = I3C_MASTER_SCL_IO,
        .clock_source = I3C_MASTER_CLK_SRC_DEFAULT,
        .i3c_scl_freq_hz_od = CONFIG_I3C_SCL_OD_FREQ_HZ,
        .i3c_scl_freq_hz_pp = CONFIG_I3C_SCL_PP_FREQ_HZ,
        .i3c_scl_od_duty_cycle = 0.5f,
        .i3c_scl_pp_duty_cycle = 0.5f,
        .i3c_sda_od_hold_time_ns = 25,
        .i3c_sda_pp_hold_time_ns = 0,
        .entdaa_device_num = ENTDAA_MAX_SCAN_DEVICES,
        /* Use 2.4K internal pull-up (~1.38 mA @ 3.3V), safely within LSM6DSV16X 4 mA I_OL limit!
         * 0.3K (~11 mA @ 3.3V) exceeds the sensor's 4 mA sink rating and prevents ACK.
         * 使用 2.4K 内部上拉（3.3V 下约 1.38 mA），满足 LSM6DSV16X 最大 4 mA I_OL 拉低能力；
         * 0.3K（约 11 mA）远超传感器下拉能力，会导致从机无法把 SDA 拉低产生 ACK。 */
        .internal_pullup_resistor_val = I3C_MASTER_INTERNAL_PULLUP_RESISTOR_2_4K,
        .flags = {
            .ibi_rstart_trans_en = 1,  /* Continue interrupted transfer after IBI / IBI 处理完后继续被中断的传输 */
            .ibi_no_auto_disable = 1,  /* Do not auto-disable IBI after NACK / 不因 NACK 自动禁用 IBI */
        },
    };

    i3c_master_bus_handle_t bus_handle = NULL;
    ESP_ERROR_CHECK(i3c_new_master_bus(&bus_cfg, &bus_handle));

    /*
     * WORKAROUND for ESP-IDF v6.1.1 driver bug (esp_driver_i3c/i3c_master.c lines 770-773):
     * i3c_new_master_bus() enables the internal pull-up on bus_config->sda_io_num TWICE
     * and omits bus_config->scl_io_num! Explicitly enable it on SCL (GPIO32) here.
     *
     * ESP-IDF v6.1.1 驱动 Bug 规避（i3c_master.c 第 770~773 行）：
     * 驱动错误地将 sda_io_num 的内部上拉配置了两次而漏掉了 scl_io_num。
     * 此处显式补开 SCL（GPIO32）的硬件内部 2.4K 上拉电阻。
     */
    if (I3C_MASTER_SCL_IO == GPIO_NUM_32 || I3C_MASTER_SCL_IO == GPIO_NUM_33) {
        i3c_master_ll_enable_internal_pullup(I3C_MASTER_SCL_IO, true);
        i3c_master_ll_set_internal_pullup_value(I3C_MASTER_SCL_IO, bus_cfg.internal_pullup_resistor_val);
        ESP_LOGI(TAG, "[Stage 1] Workaround applied: internal 2.4K pull-up ENABLED on SCL (GPIO%d) and SDA (GPIO%d)",
                 I3C_MASTER_SCL_IO, I3C_MASTER_SDA_IO);
    }

    int sda_idle = gpio_get_level(I3C_MASTER_SDA_IO);
    int scl_idle = gpio_get_level(I3C_MASTER_SCL_IO);
    ESP_LOGI(TAG, "[Stage 1] Bus created! Idle pin levels / 空闲电平: SDA(GPIO%d)=%d, SCL(GPIO%d)=%d",
             I3C_MASTER_SDA_IO, sda_idle, I3C_MASTER_SCL_IO, scl_idle);

    /* ------------------------------------------------------------------------
     * Stage 2: Create Shared FreeRTOS Queue for IBI Events
     * 第 2 步：创建共享的 FreeRTOS 队列，用于将 IBI 事件从中断传递到任务
     * ------------------------------------------------------------------------ */
    QueueHandle_t ibi_queue = xQueueCreate(IBI_EVENT_QUEUE_LEN, sizeof(ibi_event_msg_t));
    if (ibi_queue == NULL) {
        ESP_LOGE(TAG, "[Stage 2] Failed to create IBI event queue / 创建 IBI 事件队列失败");
        ESP_ERROR_CHECK(i3c_del_master_bus(bus_handle));
        return;
    }
    ESP_LOGI(TAG, "[Stage 2] IBI event queue created (depth=%u, item_size=%u bytes)",
             IBI_EVENT_QUEUE_LEN, (unsigned)sizeof(ibi_event_msg_t));

    /* ------------------------------------------------------------------------
     * Stage 3: Broadcast RSTDAA (0x06) to Clear Stale Dynamic Addresses
     * 第 3 步：广播 RSTDAA (0x06) 清除可能残留的动态地址（适配软复位场景）
     * ------------------------------------------------------------------------ */
    ESP_LOGI(TAG, "[Stage 3] Broadcasting RSTDAA (0x06) / 第 3 步：广播 RSTDAA 复位动态地址...");
    i3c_master_ccc_transfer_config_t rstdaa_ccc = {
        .ccc_command = I3C_CCC_RSTDAA,
        .direction = I3C_MASTER_TRANSFER_DIRECTION_WRITE,
        .device_address = 0,
        .data = NULL,
        .data_size = 0,
    };
    esp_err_t rst_ret = i3c_master_transfer_ccc(bus_handle, &rstdaa_ccc);
    if (rst_ret != ESP_OK) {
        /* On a cold boot with unassigned targets, RSTDAA may NACK — safe to continue
         * 冷启动时若目标尚未分配地址，RSTDAA 可能收到 NACK，告警后继续 ENTDAA 即可 */
        ESP_LOGW(TAG, "[Stage 3] Broadcast RSTDAA returned %s (normal on cold boot, continuing to ENTDAA)",
                 esp_err_to_name(rst_ret));
    } else {
        ESP_LOGI(TAG, "[Stage 3] Broadcast RSTDAA succeeded (ESP_OK) / 广播 RSTDAA 成功");
    }

    /* ------------------------------------------------------------------------
     * Stage 4: Auto-Discover & Assign Dynamic Addresses via ENTDAA (0x07)
     * 第 4 步：执行 ENTDAA (0x07) 自动发现设备并分配动态地址
     * ------------------------------------------------------------------------ */
    ESP_LOGI(TAG, "[Stage 4] Starting ENTDAA (0x07) scan (max=%u) / 第 4 步：执行 ENTDAA 自动扫描...",
             ENTDAA_MAX_SCAN_DEVICES);
    i3c_master_i3c_device_table_handle_t dev_table = NULL;
    esp_err_t scan_ret = i3c_master_scan_devices_by_entdaa(bus_handle, &dev_table);
    if (scan_ret != ESP_OK || dev_table == NULL) {
        ESP_LOGE(TAG, "[Stage 4] ENTDAA scan failed or found 0 devices (ret=%s) / ENTDAA 扫描失败或未发现设备",
                 esp_err_to_name(scan_ret));
        ESP_LOGE(TAG, "  Wiring checklist / 接线排查清单:");
        ESP_LOGE(TAG, "    1) VCC (1.8V~3.6V) & GND connected to BOTH LSM6DSV16X boards");
        ESP_LOGE(TAG, "    2) SDA -> GPIO%d (idle=%d), SCL -> GPIO%d (idle=%d)",
                 I3C_MASTER_SDA_IO, gpio_get_level(I3C_MASTER_SDA_IO),
                 I3C_MASTER_SCL_IO, gpio_get_level(I3C_MASTER_SCL_IO));
        ESP_LOGE(TAG, "    3) IMU-0 SA0 -> GND (0x6A), IMU-1 SA0 -> VDD_IO (0x6B)");
        vQueueDelete(ibi_queue);
        ESP_ERROR_CHECK(i3c_del_master_bus(bus_handle));

        ESP_LOGW(TAG, "[DIAG] Running automatic electrical + bit-banged I2C + I3C diagnostic sweep...");
        gpio_electrical_bus_check();
        bb_i2c_scan(GPIO_NUM_33, GPIO_NUM_32, "SDA=33, SCL=32");
        bb_i2c_scan(GPIO_NUM_32, GPIO_NUM_33, "SWAPPED SDA=32, SCL=33");
        i3c_diagnostic_probe_bus(GPIO_NUM_33, GPIO_NUM_32, I3C_MASTER_INTERNAL_PULLUP_RESISTOR_2_4K, "2.4K", 200000, false);
        i3c_diagnostic_probe_bus(GPIO_NUM_33, GPIO_NUM_32, I3C_MASTER_INTERNAL_PULLUP_RESISTOR_0_6K, "0.6K", 200000, false);
        i3c_diagnostic_probe_bus(GPIO_NUM_32, GPIO_NUM_33, I3C_MASTER_INTERNAL_PULLUP_RESISTOR_2_4K, "2.4K (SWAPPED)", 200000, false);
        ESP_LOGW(TAG, "[DIAG] Diagnostic sweep complete.");
        return;
    }

    size_t discovered_count = 0;
    ESP_ERROR_CHECK(i3c_master_get_device_count(dev_table, &discovered_count));
    ESP_LOGI(TAG, "[Stage 4] ENTDAA discovered %u I3C device(s) / ENTDAA 共发现 %u 个 I3C 设备",
             (unsigned)discovered_count, (unsigned)discovered_count);

    static const char *const k_labels[MAX_LSM6DSV16X_COUNT] = { "IMU-0", "IMU-1" };
    s_sensor_count = 0;

    for (size_t i = 0; i < discovered_count; i++) {
        i3c_master_i3c_device_handle_t dev = NULL;
        i3c_device_information_t info = { 0 };
        ESP_ERROR_CHECK(i3c_master_get_device_handle(dev_table, i, &dev));
        ESP_ERROR_CHECK(i3c_master_i3c_device_get_info(dev, &info));

        ESP_LOGI(TAG, "  [%u] dyn_addr=0x%02X | PID=0x%012" PRIX64 " | BCR=0x%02X | DCR=0x%02X",
                 (unsigned)i, info.dynamic_addr, info.pid, info.bcr, info.dcr);

        /* Verify WHO_AM_I (0x0F == 0x70) — more reliable than PID matching alone
         * because ESP32-P4 DCT hardware folds the 48-bit PID into 32 bits in the LL driver.
         * 通过读取 WHO_AM_I (0x0F == 0x70) 确认芯片型号，比单独比对 PID 更可靠
         * （ESP32-P4 底层驱动仅保留了 PID 的部分字段）。 */
        uint8_t who_am_i = 0;
        esp_err_t id_ret = lsm6dsv16x_read_regs(dev, LSM6DSV16X_WHO_AM_I_REG, &who_am_i, 1);
        ESP_LOGI(TAG, "      -> WHO_AM_I (0x0F) = 0x%02X (expected 0x%02X, err=%s)",
                 who_am_i, LSM6DSV16X_WHO_AM_I_VAL, esp_err_to_name(id_ret));

        if (id_ret == ESP_OK && who_am_i == LSM6DSV16X_WHO_AM_I_VAL && s_sensor_count < MAX_LSM6DSV16X_COUNT) {
            lsm6dsv16x_sensor_t *sensor = &s_sensors[s_sensor_count];
            sensor->index = (uint8_t)s_sensor_count;
            sensor->label = k_labels[s_sensor_count];
            sensor->dev_handle = dev;
            sensor->info = info;
            sensor->ibi_queue = ibi_queue;
            sensor->ibi_count = 0;
            s_sensor_count++;

            ESP_LOGI(TAG, "      -> Matched %s! / 识别成功: %s", sensor->label, sensor->label);
        } else {
            ESP_LOGW(TAG, "      -> Ignored device, removing handle / 忽略非目标设备并移除句柄");
            ESP_ERROR_CHECK(i3c_master_bus_rm_i3c_device(dev));
        }
    }

    /* Free the temporary discovery table (device handles remain valid!)
     * 释放临时扫描句柄表（已保存的 dev_handle 依然保持有效！） */
    ESP_ERROR_CHECK(i3c_master_free_device_handle_table(dev_table));

    if (s_sensor_count == 0) {
        ESP_LOGE(TAG, "[Stage 4] No LSM6DSV16X found on I3C bus! Check wiring & SA0 pins. / 总线上未发现 LSM6DSV16X，请检查接线与 SA0 引脚！");
        vQueueDelete(ibi_queue);
        ESP_ERROR_CHECK(i3c_del_master_bus(bus_handle));

        ESP_LOGW(TAG, "[DIAG] Running automatic electrical + bit-banged I2C + I3C diagnostic sweep...");
        gpio_electrical_bus_check();
        bb_i2c_scan(GPIO_NUM_33, GPIO_NUM_32, "SDA=33, SCL=32");
        bb_i2c_scan(GPIO_NUM_32, GPIO_NUM_33, "SWAPPED SDA=32, SCL=33");
        i3c_diagnostic_probe_bus(GPIO_NUM_33, GPIO_NUM_32, I3C_MASTER_INTERNAL_PULLUP_RESISTOR_2_4K, "2.4K", 200000, false);
        i3c_diagnostic_probe_bus(GPIO_NUM_33, GPIO_NUM_32, I3C_MASTER_INTERNAL_PULLUP_RESISTOR_0_6K, "0.6K", 200000, false);
        i3c_diagnostic_probe_bus(GPIO_NUM_32, GPIO_NUM_33, I3C_MASTER_INTERNAL_PULLUP_RESISTOR_2_4K, "2.4K (SWAPPED)", 200000, false);
        ESP_LOGW(TAG, "[DIAG] Diagnostic sweep complete.");
        return;
    }

    /* ------------------------------------------------------------------------
     * Stage 5: Configure Each LSM6DSV16X to Trigger Independent IBIs on Tap
     * 第 5 步：分别为每颗发现的 LSM6DSV16X 配置敲击检测与独立 IBI 回调
     * ------------------------------------------------------------------------ */
    ESP_LOGI(TAG, "[Stage 5] Configuring %u LSM6DSV16X sensor(s) for Tap-to-IBI / 第 5 步：配置敲击触发 IBI...",
             (unsigned)s_sensor_count);
    for (size_t i = 0; i < s_sensor_count; i++) {
        ESP_ERROR_CHECK(lsm6dsv16x_configure_tap_and_ibi(bus_handle, &s_sensors[i]));
    }

    if (s_sensor_count < MAX_LSM6DSV16X_COUNT) {
        ESP_LOGW(TAG, "[Stage 5] Only %u LSM6DSV16X detected (expected 2). Check second chip wiring (SA0=VDD_IO). / 仅检测到 %u 颗 LSM6DSV16X（预期 2 颗），请检查第二颗接线。",
                 (unsigned)s_sensor_count, (unsigned)s_sensor_count);
    }

    /* ------------------------------------------------------------------------
     * Stage 6: Start IBI Handler Task & Enter Periodic Status/Temp Monitor Loop
     * 第 6 步：启动 IBI 事件处理任务，并在主循环中周期读取两颗芯片温度与中断计数
     * ------------------------------------------------------------------------ */
    ESP_LOGI(TAG, "[Stage 6] Creating IBI handler task & starting status loop / 第 6 步：启动任务与状态循环...");
    xTaskCreate(ibi_event_handler_task,
                "ibi_handler",
                IBI_TASK_STACK_SIZE,
                ibi_queue,
                IBI_TASK_PRIORITY,
                NULL);

    ESP_LOGI(TAG, "==================================================================");
    ESP_LOGI(TAG, "Ready! Tap IMU-0 or IMU-1 to trigger independent I3C IBIs.");
    ESP_LOGI(TAG, "就绪！轻敲 IMU-0 或 IMU-1 即可分别触发 I3C 带内中断 (IBI)。");
    ESP_LOGI(TAG, "==================================================================");

    while (true) {
        for (size_t i = 0; i < s_sensor_count; i++) {
            float temp_c = 0.0f;
            esp_err_t ret = lsm6dsv16x_read_temp_c(s_sensors[i].dev_handle, &temp_c);
            if (ret == ESP_OK) {
                ESP_LOGI(TAG, "[STATUS] %s | dyn_addr=0x%02X | temp=%.2f C | ibi_count=%" PRIu32,
                         s_sensors[i].label,
                         s_sensors[i].info.dynamic_addr,
                         temp_c,
                         s_sensors[i].ibi_count);
            } else {
                ESP_LOGW(TAG, "[STATUS] %s | dyn_addr=0x%02X | temp read failed: %s",
                         s_sensors[i].label,
                         s_sensors[i].info.dynamic_addr,
                         esp_err_to_name(ret));
            }
        }
        vTaskDelay(pdMS_TO_TICKS(TEMP_POLL_INTERVAL_MS));
    }
}
