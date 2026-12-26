# Register the main component / 注册 main 组件
# Require esp_driver_i3c for I3C Master APIs, esp_hal_i3c for the SCL internal pull-up
# workaround (hal/i3c_master_ll.h), and esp_driver_gpio for GPIO support.
# 依赖 esp_driver_i3c（I3C 主机驱动）、esp_hal_i3c（用于 SCL 内部上拉 workaround）
# 和 esp_driver_gpio（GPIO 驱动）。
idf_component_register(
    SRCS "main.c"
    PRIV_REQUIRES esp_driver_i3c esp_hal_i3c esp_driver_gpio
    INCLUDE_DIRS "."
)
