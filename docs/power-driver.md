# 超级电容掉电保持驱动 (tg_power)

本文档定义 TinyGate Rev A 载板（含 Board3 定稿）超级电容掉电保持驱动的硬件接口、实板冲突核对结论、责任边界与 C 驱动开发实现规范，供 C 侧驱动开发、Rust 门面联调与后续维护参考。

---

## 1. 硬件规格与原理（对齐 Board3 / Rev A 载板）

演示外壳只露出载板 Type-C 作为外部供电入口（`VBUS_5V`），外部供电断开后，超级电容为系统争取短暂的数据保存窗口，用于紧急日志刷盘并卸载 TF 卡。

```text
VBUS_5V (5V) ──┬──> [ D1: PMEG3010ER ] ──> SYS_RAW ──> [ U1: TPS61023DRLR (5.0V, 732kΩ/100kΩ) ] ──> SYS_5V
               ├──> [ D2: PMEG3010ER ] ──> R3 (22Ω/2W) ──> VCAP (C1: 5.5V/0.47F)
               │                                              │
               │                                         [ D5: PMEG3020ER ]
               │                                              │
               │                                              v
               │                                           SYS_RAW
               │
               ├──> Q1 (BSS138 NMOS 栅极, 10kΩ 下拉) ──> GPIO14 (POWER_FAIL, R12 10kΩ 上拉到 CORE_3V3)
               │
               └──> [ D4: BAT54C 线或 ] <── GPIO18 (PWR_HOLD 供电保持推挽输出, R9 100kΩ 下拉)
                         │
                         v
                    U1 EN (BOOST_EN, R10 4.7kΩ 下拉)
```

### 引脚定义与实板核对结果

| 信号名称 | ESP32-C6 引脚 | 模式 | 逻辑电平、工作说明与 Board3 实板核对 |
| :--- | :--- | :--- | :--- |
| **POWER_FAIL** | **GPIO14** | GPIO 输入（双边沿中断） | **外电检测**（经 `Q1` BSS138 NMOS 反相）：<br>• 外电正常（`VBUS_5V ≈ 5V`）：NMOS 导通，Drain 拉低 $\to$ **低电平 (0)**<br>• 外电丢失（`VBUS_5V ≈ 0V`）：NMOS 截止，`R12` 10kΩ 上拉生效 $\to$ **高电平 (1)** |
| **PWR_HOLD** | **GPIO18** | GPIO 推挽输出 | **升压供电保持**（经 `D4` BAT54C 线或控制 `BOOST_EN`）：<br>• 开机初始化后必须立即拉高为 **高电平 (1)**，确保拔掉外电后超级电容仍维持升压输出。<br>• 紧急刷盘完成准备关机时，拉低为 **低电平 (0)**，在无外电时彻底切断升压供电。 |
| **CAP_SENSE** *(默认禁用)* | **GPIO6** *(仅作可选规划)* | **ADC1_CH6** *(可选)* | **与 Board3 实板存在冲突，默认固件禁用 ADC**：<br>1. 通道修正：依据 [ESP32‑C6 数据手册](https://documentation.espressif.com/esp32-c6_datasheet_en.pdf)，`GPIO6` 对应 **`ADC1_CH6`**（`ADC_CHANNEL_6`），而非 `ADC1_CH5`。<br>2. **Board3 实板冲突**：在 Board3 原理图（`Schematic3` / `PCB3`）中，**`GPIO6`（`HDR1-9`）已实际连接载板侧视绿灯 `U4`（`APA3010CGCK-GX` 阴极，低电平点亮）**，且超级电容 `VCAP` **未接入任何分压采样电阻到 MCU**（保留为测试点测量）。<br>3. **策略确认**：由于载板分压比尚未确认且 `GPIO6` 已被 `U4` 占用，**默认固件只启用掉电检测（GPIO14）和供电保持（GPIO18），绝不初始化 `GPIO6` 为 ADC**；仅当后续硬件改版确认接入分压电路至空闲 ADC 脚并**显式配置分压比**后才启用 ADC。 |

### 附：Board3 载板全部外设引脚分配备忘（防冲突）

| ESP32-C6 引脚 | 排针位 | Board3 实板功能 | 备注 |
| :--- | :--- | :--- | :--- |
| `GPIO0 ~ GPIO3` | `HDR1-3 ~ 6` | TF 卡 SPI2（CS/SCK/MOSI/MISO） | 独立 3.3V LDO (`3V3_PERIPH`) 供电 |
| `GPIO4 / GPIO5` | `HDR1-7 / 8` | OLED I²C（`OLED_SDA` / `OLED_SCL`） | 从早期 `GPIO20/19` 迁至 `GPIO4/5` |
| `GPIO6` | `HDR1-9` | 载板侧视绿灯 `U4` 阴极 | 低电平点亮（灌电流）；不可与默认 ADC 冲突 |
| `GPIO7` | `HDR1-10` | 载板侧按功能键 `SW1` | 外部 `2.2kΩ` 上拉，按下接地为低电平 |
| `GPIO14` | `HDR2-8` | **`POWER_FAIL`（外电掉电检测）** | 反相逻辑：断电为高电平 |
| `GPIO18` | `HDR2-6` | **`PWR_HOLD`（升压供电保持）** | 高电平维持，拉低关机 |

---

## 2. 代码归属与责任边界

依据主线 Commit `410cb0c` 划定的《Rust / C 责任边界》与 `.github/CODEOWNERS`：

- **C 驱动职责范围**：
  - `components/tg_power/CMakeLists.txt`
  - `components/tg_power/include/tg_power.h`
  - `components/tg_power/src/tg_power.c`
  - `docs/power-driver.md`
  - `components/tg_power/test/` 下的 C 驱动宿主测试
- **严禁修改的范围**：
  - **严禁修改 `src/**` 下的任何 Rust 代码**（Rust 门面 `src/drivers/board/power.rs` 与掉电编排归属队友 `@kanaD3-Chan`）。
  - **交付原则**：纯净 C 提交，不夹带临时 Rust 联调代码，且不得破坏已有 Rust 门面对 `tg_power.h` 既有 ABI 的绑定编译。

---

## 3. C ABI 接口规范 (`include/tg_power.h`)

必须保持既有 Rust 门面（`src/drivers/board/power.rs`）已绑定的前 3 个 API 签名完全兼容；新增 `tg_power_hold()` 与 `tg_power_shutdown()` 供后续 Rust 侧在独立 PR 中按需接入（当前分支不修改 `src/**`）：

```c
#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化超级电容掉电保持与电源检测驱动
 * - 配置 GPIO14 掉电检测双边沿中断（GPIO_INTR_ANYEDGE）与初始电平读取
 * - 配置 GPIO18 为推挽输出并默认拉高（使能 TPS61023 供电保持）
 * - 默认禁用 ADC 采样。仅当显式配置引脚和已验证的分压比时才初始化 ADC1
 *
 * @return esp_err_t ESP_OK 表示成功，其它表示初始化失败
 */
esp_err_t tg_power_init(void);

/**
 * @brief 查询外部供电是否已掉电
 * @return true: 外电已断开 (GPIO14 == 1)
 *         false: 外部供电正常 (GPIO14 == 0)
 */
bool tg_power_mains_lost(void);

/**
 * @brief 读取超级电容当前端电压（单位: 伏特 V）
 * @return float 实测电压。采样未启用、未就绪、失败或输入饱和时返回 0.0f
 */
float tg_power_rail_voltage(void);

/**
 * @brief 控制供电维持引脚 (GPIO18)
 * @param hold true: 维持供电（高电平）; false: 释放供电（低电平）
 */
esp_err_t tg_power_hold(bool hold);

/**
 * @brief 紧急关闭系统电源
 * 释放 GPIO18 为低电平，在 VBUS_5V 已断开时彻底切断超级电容对系统的升压供电
 */
void tg_power_shutdown(void);

#ifdef __cplusplus
}
#endif
```

---

## 4. 驱动实现规范 (`src/tg_power.c`)

### 4.1 CMake 依赖声明 (`CMakeLists.txt`)
驱动需要调用 GPIO、FreeRTOS（以及在显式启用 ADC 时调用 `esp_adc`）基础库，`components/tg_power/CMakeLists.txt` 应声明：
```cmake
idf_component_register(
    SRCS "src/tg_power.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_common esp_driver_gpio esp_hw_support freertos log
    PRIV_REQUIRES esp_hal_gpio # 启用采样时另加入 esp_adc
)
```

### 4.2 关键实现逻辑

1. **外电掉电检测 (`GPIO14`)**：
   - 内部维护静态易失状态：`static volatile bool s_mains_lost = false;`
   - GPIO 配置要点：
     - `mode = GPIO_MODE_INPUT`
     - `pull_up_en = GPIO_PULLUP_DISABLE`、`pull_down_en = GPIO_PULLDOWN_DISABLE`（外部已有 `R12` 10kΩ 上拉至 `CORE_3V3`，禁用内部上下拉以免分压）
     - `intr_type = GPIO_INTR_ANYEDGE`（双边沿触发：拔电上升沿置 `true`，外电恢复下降沿回 `false`）
   - ISR 使用 `IRAM_ATTR` 和 GPIO HAL 的内联电平读取，兼容其他驱动已经安装的 IRAM 中断服务。初始采样和 ISR 更新通过同一临界区保护。
   - 在 `tg_power_init()` 中调用 `gpio_install_isr_service(0)`，若返回 `ESP_ERR_INVALID_STATE` 表示其他驱动已安装全局 GPIO ISR 服务，应视为正常并继续调用 `gpio_isr_handler_add(GPIO_NUM_14, mains_isr, NULL)`。
   - 注册中断后、初始化结束前，主动执行一次 `s_mains_lost = (gpio_get_level(GPIO_NUM_14) == 1);` 确立上电初始状态。

2. **供电保持 (`GPIO18`)**：
   - 先设置输出电平再或同步配置为推挽输出（`GPIO_MODE_OUTPUT`，禁用上下拉），避免切换瞬间毛刺：
     - `tg_power_init()` 中配置 `GPIO_NUM_18` 并立即执行 `gpio_set_level(GPIO_NUM_18, 1)` 完成自锁。
     - `tg_power_hold(bool hold)` 设置对应电平（`hold ? 1 : 0`）。
     - `tg_power_shutdown()` 调用 `gpio_set_level(GPIO_NUM_18, 0)`；当 `VBUS_5V` 已断开时，`D4` 共阴极通过 `R10` (4.7kΩ) 下拉至 0V，关断 `U1` (TPS61023)。

3. **ADC 电压采样（默认关闭，显式配置空闲引脚和分压比后才启用）**：
   - **默认行为（未配置 ADC）**：
     - 不创建 ADC oneshot 句柄，**不触碰 `GPIO6`**（避免与 Board3 侧视绿灯 `U4` 冲突）。
     - `tg_power_rail_voltage()` 直接返回 `0.0f`。
   - **显式启用条件**
     仅用于已确认 VCAP 分压硬件并有空闲 ADC 引脚的载板改版。构建时必须同时提供 `TG_POWER_ADC_GPIO` 和 `TG_POWER_DIVIDER_RATIO`，其中比值为 `VCAP / ADC 输入电压`。只提供其中一项会导致配置失败。ESP32-C6 的 12 dB 校准有效范围为 0–3.3 V，硬件分压必须在 5.5 V 额定电压及元件容差下留足裕量。不要把 VCAP 直接接到 ADC。 [Espressif ESP32-C6 数据手册](https://documentation.espressif.com/esp32-c6_datasheet_en.pdf)
     - 依据 [ESP32‑C6 数据手册](https://documentation.espressif.com/esp32-c6_datasheet_en.pdf)，ADC1 引脚映射为：`GPIO0=CH0`、`GPIO1=CH1`、`GPIO2=CH2`、`GPIO3=CH3`、`GPIO4=CH4`、`GPIO5=CH5`、`GPIO6=CH6`（`ADC_CHANNEL_6`）。
     - 使用 ESP-IDF v6.1 的 `esp_adc/adc_oneshot.h` 与 `esp_adc/adc_cali.h`：
       - `adc_oneshot_io_to_channel()` 解析所配置的 GPIO，并确认其属于 `ADC_UNIT_1`
       - `atten = ADC_ATTEN_DB_12`
       - 校准方案：优先尝试 `adc_cali_create_scheme_curve_fitting()`，若曲线不可用，则记录告警并使用 12 位原始值作近似线性换算。
     - 换算公式：$V_{\text{rail}} = \frac{V_{\text{mV}}}{1000.0\text{f}} \times \text{TG\_POWER\_DIVIDER\_RATIO}$。

---

## 5. 验证与交付流程

### 5.1 编译检查（无侵入式验证）
依据 `.cargo/config.toml`（默认 target 已固定为 `riscv32imac-esp-espidf`），在 Linux 交叉编译机（`192.168.5.11 ~/code`）执行：
```bash
cargo check
# 或显式指定目标：
cargo check --target riscv32imac-esp-espidf
```
*(注意：本工程为 `esp-idf-svc` `std` 工程，不可使用 `riscv32imac-unknown-none-elf`。)*
如修改了 `components/tg_power/include/tg_power.h` 导致绑定缓存需要刷新，先执行：
```bash
cargo clean -p esp-idf-sys && cargo check
sh components/tg_power/test/run-host-tests.sh
```

变更 ADC 配置前重新生成 CMake 缓存。以下配置只用于验证开发板上的可选 ADC 编译路径，GPIO4 在 Board3 上已分配给 OLED。

```bash
cargo clean -p esp-idf-sys
TG_POWER_ADC_GPIO=4 TG_POWER_DIVIDER_RATIO=2.0 cargo check --target riscv32imac-esp-espidf
```
确保 C 驱动改动在 ESP-IDF CMake 与 Rust `esp-idf-sys` 绑定阶段一次编译通过，无符号丢失。

### 5.2 Git 提交与 PR 规范
- **分支名**：`fix/c-power-supercap`
- **Commit 规范**：
  ```text
  feat(tg_power): implement mains loss interrupt and boost power hold

  - Add GPIO14 any-edge ISR to detect external power loss (active high via NMOS)
  - Assert GPIO18 high on init and add tg_power_hold/tg_power_shutdown controls
  - Disable supercap ADC sampling by default until board divider ratio is explicitly configured (ADC1_CH6 on GPIO6)
  - Keep existing C ABI compatible with Rust board power facade
  ```
- **PR 交付**：提交 PR 合入 `main`，并在 PR 中说明 C 侧已就绪（以及默认未启用 ADC 的原因），提醒 Rust 侧 `@kanaD3-Chan` 在上层接入 `tg_power_hold` / `tg_power_shutdown` 与掉电刷盘业务逻辑。
