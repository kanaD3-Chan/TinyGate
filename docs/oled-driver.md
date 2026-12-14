# OLED SSD1306 驱动

> 主线固件运行 Zigbee 联调，OLED 显示节点温度与开关状态。下述 Wi-Fi/BLE 页面属于早期演示。

## 启动冲突排查（2026-11-16）

上板日志曾出现 `i2c: CONFLICT! driver_ng is not allowed to be used with this old driver`，
随后 abort 并循环重启，发生在 Rust main/OLED 初始化之前。
链接映射表确认旧 `i2c.c.obj` 由 esp-idf-hal 的未使用 `i2c_driver_delete` 引用带入。
Cargo 的 dev/release 均启用 fat LTO 与单 codegen unit，在链接原生库之前消除未使用的 Rust I2C 代码。
不通过关闭 SDK 的驱动冲突检查掩盖问题，也不要在业务里同时调用新/旧 I2C API。

后续改动构建配置或升级依赖时，除编译成功外，还需检查最终 ELF：
旧构造函数 `check_i2c_driver_conflict` 不应存在，新 API `i2c_new_master_bus` 应存在。
启动应能到达 `tg_display` 的地址探测日志，而非只看到启动器日志和重启。
驱动同时将 VCOMH 参数从数据手册未定义的 0x40 改为标准 0x20；该参数不是上述启动崩溃原因。

修复版本已通过 COM8 烧录并重启验证：0x3C 收到 ACK、SSD1306 初始化及亮屏命令成功，
Wi-Fi/BLE 示例完成，运行时间持续递增且未再次出现启动冲突。串口验证不等于目视确认屏幕内容。

## Board3 接线

| Board3 OLED 排针 | 接线 |
| --- | --- |
| H1-1 GND | GND |
| H1-2 VCC | `3V3_PERIPH` |
| H1-3 SCL | ESP32-C6 `GPIO5` |
| H1-4 SDA | ESP32-C6 `GPIO4` |

使用支持 3.3 V 的四线 I²C SSD1306 模块，分辨率为 128×64，使用内置电荷泵，无独立 RESET。
Board3 PCB 上没有 OLED 的外接上拉电阻。驱动保留 ESP32-C6 内部弱上拉，稳定通信还依赖模块上合适的上拉和实测的 SDA/SCL 上升沿。外加上拉时应接到 `3V3_PERIPH`，并计入模块已有上拉的并联电阻。

默认设备时钟为 100 kHz，先探测 7 位地址 `0x3C`。仅在收到 `ESP_ERR_NOT_FOUND` 时再探测 `0x3D`，超时等其他错误直接中止初始化。I²C ACK 只能确认设备应答，需另行核对控制器与分辨率。

旧板仍可在 `TinyGate OLED` Kconfig 菜单中将 `TG_DISPLAY_SDA_GPIO` 和 `TG_DISPLAY_SCL_GPIO` 分别设为 `20`、`19`。使用 Cargo 时，可用板型专用的 defaults 文件覆盖这两个值，并随项目默认配置一起加载：

```ini
# sdkconfig.oled-legacy.defaults
CONFIG_TG_DISPLAY_SDA_GPIO=20
CONFIG_TG_DISPLAY_SCL_GPIO=19
```

```sh
ESP_IDF_SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.oled-legacy.defaults" \
  CARGO_TARGET_DIR=target/oled-legacy cargo build
```

C 调用者也可通过 `tg_display_init_with_config()` 显式传入旧板引脚。

## 代码与职责

```text
components/tg_display/
  Kconfig                   默认引脚与地址
  include/tg_display.h       公开 C 接口
  src/tg_display.c           I2C 总线、地址探测、SSD1306 初始化、刷屏与资源释放
  src/display_canvas.c       可独立测试的页面布局、像素和小字体渲染
  test/                     注入 SDK 故障的驱动宿主测试
src/drivers/board/display.rs Rust 安全封装和独占生命周期
src/ui/                     页面内容与刷新时机（唯一屏幕写者）
tests/display_canvas_test.c  无硬件渲染测试
```

旧 c_drivers 中仅打印日志的显示函数已经移除；同名真实接口由 tg_display 提供。
旧 C 调用者需改为包含 `tg_display.h` 并声明组件依赖，Rust 使用新 `Display` 封装。
不调用旧 init_all，避免显示驱动与电源/SD 占位实现绑定。

## C 接口

| 接口 | 行为 |
| --- | --- |
| `tg_display_init` | Kconfig 默认接线，100kHz，探测地址 |
| `tg_display_init_with_config` | 显式指定 SDA、SCL、时钟和地址 |
| `tg_display_get_address` | 返回实际探测到的地址 |
| `tg_display_clear` | 清空 RAM 和屏幕 |
| `tg_display_write_line` | 覆盖一行 RAM，短文本会擦掉旧尾部，不自动刷屏 |
| `tg_display_set_pixel` | 修改 RAM 中单个像素，不自动刷屏 |
| `tg_display_flush` | 同步发送完整 1024 字节帧缓冲 |
| `tg_display_flush_page` | 只刷新一个文本行（行号与 SSD1306 页 1:1），状态页局部更新用 |
| `tg_display_show_status` | 清屏，在第 0、2、4 行写三段文字并刷新 |
| `tg_display_set_power` | 亮屏/熄屏，保留 RAM 内容 |
| `tg_display_set_contrast` | 对比度 0..255 |
| `tg_display_deinit` | 尽力熄屏，先移除设备，再释放总线 |

行号 0..7；一行 21 字符；像素坐标 x=0..127、y=0..63。
字体为 5×7 大写英文字母、数字与基本标点，小写转大写，其余字节显示 `?`。
无中文字库；长文本裁剪，不自动换行。所有 I2C 事务同步，有 100ms 单次超时。
完整帧会执行多次事务，因此 100ms 不是整个 flush 的总超时。
初始化失败尝试回收资源，重复初始化和未就绪访问返回状态错误。
`tg_display_deinit()` 仅在无设备和总线句柄时返回 `ESP_ERR_INVALID_STATE`。SDK 移除设备或删除总线失败时，驱动记录原错误并返回 `ESP_FAIL`，保留尚未释放的句柄供原持有者重试。Rust 门面据此保留 `Lease`，避免第二个所有者接管残留资源。

当前组件独占一个自动分配的 I2C 主机及 SDA/SCL，不与其他组件共享句柄。
将来在同一总线上增加传感器时，应由板级总线管理者统一分配设备。
所有调用由持有者串行执行，禁止从无线回调或 ISR 调用。
Rust 门面用 `Lease` 限制为单一所有者，装配完成后由 UI 任务独占调用。驱动本身没有刷新线程。

## Rust 使用

主线 UI 通过 `Display::write_line()` 和 `Display::flush_page()` 更新状态页。三行便捷接口 `tg_display_show_status()` 继续供 C 调用者使用。初始化失败时网关继续运行。当前 Rust UI 日志仍写有旧板引脚，联调时以 `tg_display` 的 `SSD1306 init` 日志打印的实际 SDA/SCL 为准。

## 验证与运行

Board3 实物（2026-12-15）：`SDA=GPIO4`、`SCL=GPIO5`、地址 `0x3C`，`tg_display` 探测、初始化、亮屏与页面刷新均正常。旧构建目录残留 `CONFIG_TG_DISPLAY_SDA_GPIO=20` / `SCL=19` 会导致 `OLED probe failed: ESP_ERR_NOT_FOUND`，按上文重新生成配置即可。`src/bin/oled_scan.rs` 是可选的接线核对固件：它会依次探测 `20/19` 与 `4/5` 两对引脚（先试 `0x3C/0x3D`，再扫描全部 7 位地址），并在找到屏幕后显示一行测试文字。

```sh
# 使用此前未使用的构建目录，重新生成 ESP-IDF 配置并重新链接固件
CARGO_TARGET_DIR=target/board3 cargo build

# Debian 宿主测试，含既有 display_canvas_test.c
components/tg_display/test/run-host-tests.sh
```

旧构建目录生成的 `sdkconfig` 可能仍保存 `20/19`，仅修改 Kconfig 默认值可能继续沿用旧值。
如需复用旧目录，先在生成的 `sdkconfig` 中更新这两个引脚值，或清理该构建目录中的 `esp-idf-sys` 产物以重新生成配置，然后重新构建。验收时检查 `esp-idf-sys` 的 `out/build/config/sdkconfig.h` 中 `CONFIG_TG_DISPLAY_SDA_GPIO=4`、`CONFIG_TG_DISPLAY_SCL_GPIO=5` 对应的宏值，并确认最终固件 ELF 已重新链接。

上板前后检查以下项目：

- 宿主测试覆盖默认引脚与内部上拉、地址回退、探测超时、初始化回滚、释放失败重试，以及画布的像素、裁剪和图标。
- 上板检查 `0x3C` 或 `0x3D` 应答、屏幕方向、字体、四角像素、清屏与亮灭。检查断开 I²C 后的错误反馈，以及释放后重新初始化。
- 测量实际模块的 SDA/SCL 上升沿，并在正常供电和仅 SuperMini USB 供电时检查 `3V3_PERIPH` 与核心电源的时序，确认有无钳位或反向供电。核查冷启动和 USB 下载正常。

若 NACK：检查供电、共地、SDA/SCL 顺序及实际模块地址；若 ACK 但黑屏/偏移，
检查控制器与分辨率，再检查电荷泵、复位和初始化参数。

实现采用 ESP-IDF v6.1 新 I2C master API；SSD1306 指令直接发送，未引入 LVGL 等 UI 依赖。
参考：https://docs.espressif.com/projects/esp-idf/en/stable/esp32c6/api-reference/peripherals/i2c.html
