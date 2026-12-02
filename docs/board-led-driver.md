# Board3 侧视绿灯驱动

`tg_board_led` 是 Board3 载板上 U4 的 C 驱动。组件依赖 ESP-IDF 的 `esp_driver_gpio`，Rust 门面和任务装配在后续接入阶段交付。

## 硬件与引脚占用

U4 是 `APA3010CGCK-GX` 侧视绿灯，电流路径为 `CORE_3V3 → R5（680 Ω）→ U4 → GPIO6（HDR1-9）`。GPIO6 接 U4 阴极，低电平灌电流点亮，高电平熄灭。核心板 GPIO8 的 RGB 灯由 `tg_rgb` 独立驱动。

Board3 的 GPIO6 由 U4 独占，不能用于 `tg_power` 的 `ADC1_CH6`。该板没有把 `VCAP` 通过分压电路接入 MCU，Board3 构建应保持 `TG_POWER_ADC_GPIO` 和 `TG_POWER_DIVIDER_RATIO` 未配置。复用旧构建时也需检查这两个 CMake 缓存项。 [电源驱动说明](power-driver.md)

## C ABI 与生命周期

公开头文件为 `components/tg_board_led/include/tg_board_led.h`。所有接口返回 `esp_err_t`，由同一个应用任务串行调用，禁止从 ISR 调用。驱动只保存占用与逻辑亮灭状态，无后台任务、定时器或动态分配。

| 接口 | 行为 |
| --- | --- |
| `tg_board_led_init(void)` | 先将输出锁存预置为高，再配置推挽输出并关闭内部上下拉和中断。两步均成功后取得所有权，初始状态为熄灭。重复初始化返回 `ESP_ERR_INVALID_STATE`，初始化失败后可以重试。 |
| `tg_board_led_set(bool on)` | `true` 输出低，`false` 输出高。GPIO 写成功后才更新逻辑状态。未初始化时返回 `ESP_ERR_INVALID_STATE`。 |
| `tg_board_led_is_on(bool *on)` | 返回最近一次成功写入的逻辑状态。`on` 为 `NULL` 时返回 `ESP_ERR_INVALID_ARG`，其余未初始化调用返回 `ESP_ERR_INVALID_STATE`。 |
| `tg_board_led_deinit(void)` | 先输出高电平熄灯，再调用 `gpio_reset_pin(GPIO_NUM_6)`。任一步失败均返回 SDK 错误并保留占用，由原持有者重试。若已成功熄灯但复位失败，查询结果为熄灭。未初始化时返回 `ESP_ERR_INVALID_STATE`。 |

## 验证

在 Debian 运行 `components/tg_board_led/test/run-host-tests.sh`。GPIO 桩检查预置高电平与配置的顺序、输出模式与极性、查询参数校验、初始化和设置失败，以及释放失败后重试并重新初始化。

全新固件构建应生成 `libtg_board_led.a`。上板验证需要使用由单一任务调用上述 API 的测试固件，逐项检查：

- 核对 U4 实贴料号和极性，测量 GPIO6，确认初始化后熄灭、低电平点亮、高电平熄灭。
- 在冷启动、软复位和 USB 下载时观察 GPIO6 波形与 U4 是否短暂闪亮。初始化顺序只控制驱动接管时的输出，复位瞬态需实测。
- 多轮切换亮灭，验证先熄灭再释放，并确认释放后重新初始化仍从熄灭开始。
- 核查 GPIO8 RGB 独立运行，并确认 Board3 的 `tg_power` ADC 未启用。
