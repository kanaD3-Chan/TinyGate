# TinyGate Rev A 载板

本目录保存嘉立创 EDA 专业版的 TinyGate 载板工程。当前工程入口为 [TinyGate.eprj3](TinyGate/TinyGate.eprj3)。需要打包时可另存为 `TinyGate-RevA.epro2`。仓库里的核心板复用块供导入时参考。 [嘉立创 EDA 工程本地导出说明](https://prodocs.lceda.cn/cn/project/file-save-as-local/)

## 首板范围

采用一块可插拔的 ESP32-C6 SuperMini，沿用核心板的天线、RGB 和复位键。演示外壳只露出载板 Type‑C，作为整机外部电源入口。SuperMini 自带 USB‑C 用于开发烧录与串口日志，装壳后位于内部。载板接 0.96 寸 I²C OLED、microSD 卡座、一个外接按键和一颗超级电容。外电断开后，超级电容给网关争取一个短暂的保存窗口。来电自动启动。

开发时开盖，通过 SuperMini 自带 USB‑C 烧录和查看 USB Serial/JTAG 日志。GPIO16/17 留作 UART 扩展焊盘。电源驱动等首板焊接完成后再写。 [Espressif 烧录指南](https://docs.espressif.com/projects/esp-hardware-design-guidelines/en/latest/esp32c6/download-guidelines.html)

## 原理图分块

| 部分 | 接口 | 元件与连接 |
| --- | --- | --- |
| 核心板 | 两排排针、SuperMini USB‑C | 载板 `SYS_5V` 经 `JP_CORE_5V` 跳线接核心板 5V 脚。烧录和日志走外壳内部的 SuperMini USB‑C。 |
| 载板 Type‑C | 5 V 电源输入 | `CC1`、`CC2` 分别用 5.1 kΩ 下拉到 GND，VBUS 接 `VBUS_5V`，数据脚悬空。 |
| OLED | SDA=GPIO20、SCL=GPIO19 | 3.3 V 四线口。SDA/SCL 各预留 4.7 kΩ 上拉位，按 OLED 模块已有上拉决定是否装配。 |
| microSD | CS=GPIO0、SCK=GPIO1、MOSI=GPIO2、MISO=GPIO3 | 3.3 V 裸卡座，沿用 SPI 4 MHz。CMD、DAT0–DAT3 各用 10 kΩ 上拉到卡座电源，DAT1/2 只接上拉。卡座旁放去耦。 |
| 功能键与 RGB | GPIO9、GPIO8 | GPIO9 接常开按键到地，丝印 `BOOT/USER`。GPIO8 沿用板载 RGB。上电和复位时松开功能键。 |
| 掉电保持 | GPIO14、GPIO18，可选 GPIO6 | GPIO14 读外电状态，GPIO18 保持升压级使能。GPIO6 可用于监测电容电压，首板可先用测试点测量。以实物可用引脚为准。 |

[现有引脚表](../../materials/pinout-and-usage.md) · [OLED 驱动](../../docs/oled-driver.md) · [TF 卡驱动](../../docs/tf-card-driver.md) · [Espressif SD 上拉要求](https://docs.espressif.com/projects/esp-idf/en/stable/esp32c6/api-reference/peripherals/sd_pullup_requirements.html) · [ESP32-C6 GPIO 表](https://docs.espressif.com/projects/esp-idf/en/stable/esp32c6/api-reference/peripherals/gpio.html)

## 超级电容掉电保持

```text
VBUS_5V → D1 肖特基 → SYS_RAW
VBUS_5V → D2 肖特基 → R_CHG（22 Ω / 2 W）→ VCAP
VCAP    → D3 肖特基 → SYS_RAW
VCAP    → C1（SP-5R5-Z474VYA，正极接 VCAP）→ GND

SYS_RAW → 带 EN 和关断隔离的升压模块 → SYS_5V
                                         ├→ JP_CORE_5V → SuperMini 5V
                                         └→ 3.3 V 稳压 → OLED、microSD
```

### 原理图接线

- D1 从 `VBUS_5V` 向 `SYS_RAW` 供电。D2 和 `R_CHG` 串联给超级电容充电，电容负极接地。D3 从 `VCAP` 向 `SYS_RAW` 接管供电。D1、D2 的方向阻止电容向 Type‑C 口反送电。D1、D2、D3 统一用 MDD SS34（SMA），带色环的一端是阴极。 [MDD SS34 数据手册](https://datasheet.lcsc.com/lcsc/2303141100_MDD-Microdiode-Electronics--SS34_C8678.pdf)
- 储能器件为 KAMCAP `SP-5R5-Z474VYA`，单颗额定 **5.5 V / 0.47 F**，厂家产品表列出 DC ESR 约 **1.2 Ω**。首板只装一颗，正极接 `VCAP`、负极接 GND。 [KAMCAP 产品参数表](https://kamcap.en.made-in-china.com/product/hKHxkSsGnRpw/China-Super-Capacitor-5-5V-0-1f-Entire-Sealing-Sp-Series-Waterproof-High-Quality-with-RAM-Car-Recorder-Intelligent-Instrumentation-UPS-Toy-Vacuum-Switch.html)
- `R_CHG` 先用 **22 Ω / 2 W**。空电容接入 5.25 V 时，若忽略 D2 压降，充电支路初始电流约 240 mA，电阻初始功耗约 1.25 W。单颗电容的标称 RC 时间常数约 10 秒，实测前用 `VCAP` 测试点确认已充好。放电走 D3 支路，绕过 `R_CHG`。
- 首板升压级用 Adafruit MiniBoost 4654 小板，芯片为 TPS61023，输出约 5.2 V，带 EN 和关断隔离。模块接线为 `IN → SYS_RAW`、`OUT → SYS_5V`、`GND → GND`、`EN → BOOST_EN`。外设 3.3 V 由 TLV1117LV33DCYR 提供。 [Adafruit 4654](https://www.adafruit.com/product/4654) · [TI TLV1117LV 数据手册](https://www.ti.com/lit/ds/symlink/tlv1117lv.pdf)
- GPIO14 在 **D1 前的 `VBUS_5V`** 检测外电。Q1 用 2N7002，G 接 `VBUS_5V`、S 接地、D 接 GPIO14，D 用 10 kΩ 拉到核心板 3.3 V。给 `VBUS_5V` 加 10 kΩ 对地泄放，插电时 GPIO14 为低，拔电后变高。 [2N7002 数据手册](https://assets.nexperia.com/documents/data-sheet/2N7002.pdf)
- 升压使能为 `外电有效 OR PWR_HOLD`。BAT54C 的两个阳极分别接 `VBUS_5V` 和 GPIO18，共阴极接 `BOOST_EN`。4654 模块内置 100 kΩ 上拉到 VIN，载板用 **4.7 kΩ** 将 `BOOST_EN` 下拉到地。GPIO18 另外用 100 kΩ 下拉到地，上电后拉高保持供电，保存结束后拉低。 [Adafruit 4654 原理图](https://github.com/adafruit/Adafruit-TPS61023-PCB/blob/master/Adafruit%20TPS61023.sch) · [TI EN 门限](https://www.ti.com/lit/ds/symlink/tps61023.pdf)
- SuperMini 的电池焊盘留空。演示时合上 `JP_CORE_5V`，外壳只露出载板供电 Type‑C。开盖烧录时断开跳线、拔掉载板 Type‑C，再接核心板 USB‑C。烧录和日志沿用 USB Serial/JTAG。

### 保存窗口

首板按单颗装配。以 2.5 W 负载、80% 升压效率和 4.7 V 到 3.2 V 的电压窗估算，忽略电容内阻与二极管压降时约 0.9 秒。实际窗口会随负载和压降变化。以拔电后保存并能读回的数据量作为首板验收依据。 [TI 保持时间设计说明](https://www.ti.com/lit/an/slvag21/slvag21.pdf)

运行中分批同步日志，掉电后停止接收新写入，尽快同步最后一小批数据并卸载 TF 卡，然后拉低 GPIO18。若首板实测窗口较短，先缩小未同步的数据量。关机前若外电已恢复，软件完成本轮保存后恢复运行。掉电流程留到首板焊好后实现。

### 首板电源 BOM

| 位号 | 数量 | 器件与订货型号 | 封装或规格 | 料号或来源 |
| --- | ---: | --- | --- | --- |
| J1 | 1 | 首韩 TYPE-C 6PIN | 侧插，双 CC 引出 | [C7507406](https://www.lcsc.com/product-detail/C7507406.html) |
| R_CC1、R_CC2 | 2 | Yageo RC0805FR-075K1L | 5.1 kΩ / 1%，0805 | [C84375](https://www.lcsc.com/product-detail/C84375.html) |
| D1、D2、D3 | 3 | MDD SS34 | 3 A / 40 V，SMA（DO-214AC） | [C8678](https://www.lcsc.com/product-detail/C8678.html) |
| C1 | 1 | KAMCAP SP-5R5-Z474VYA | 5.5 V / 0.47 F，直插脚距 12 mm | [KAMCAP 数据手册](https://www.piekarz.pl/pdf/23752/) |
| R_CHG | 1 | Yageo MFR2WSFTE73-22R | 22 Ω / 2 W，轴向直插 | [C173081](https://www.lcsc.com/product-detail/C173081.html) |
| U1 | 1 | Adafruit MiniBoost 4654（TPS61023） | 约 5.2 V，带 EN，四针小板 | [Adafruit 4654](https://www.adafruit.com/product/4654) |
| D4 | 1 | Nexperia BAT54C,215 | 共阴极双肖特基，SOT-23 | [C37704](https://www.lcsc.com/product-detail/C37704.html) |
| R_EN | 1 | Yageo RC0805FR-074K7L | 4.7 kΩ，0805 | [C60816](https://www.lcsc.com/product-detail/C60816.html) |
| Q1 | 1 | Nexperia 2N7002,215 | 掉电检测，SOT-23 | [C65189](https://www.lcsc.com/product-detail/C65189.html) |
| R_PF、R_VBUS | 2 | Yageo RC0805FR-0710KL | 10 kΩ，GPIO14 上拉和 VBUS 泄放，0805 | [C84376](https://www.lcsc.com/product-detail/C84376.html) |
| R_HOLD | 1 | Yageo RC0805FR-07100KL | 100 kΩ，GPIO18 下拉，0805 | [C96346](https://www.lcsc.com/product-detail/C96346.html) |
| U2 | 1 | TI TLV1117LV33DCYR | 3.3 V LDO，SOT-223 | [C15578](https://www.lcsc.com/product-detail/C15578.html) |
| C2、C3 | 2 | Murata GRM31CR71C106KA12L | 10 µF / 16 V，X7R，1206，U2 输入和输出旁各一颗 | [C97954](https://www.lcsc.com/product-detail/C97954.html) |
| C4 | 1 | Murata GRM21BR71H104KA01L | 100 nF / 50 V，X7R，0805，卡座电源去耦 | [C77082](https://www.lcsc.com/product-detail/C77082.html) |
| JP_CORE_5V | 各 1 | XFCN PZ254V-11-02P + BOOMELE 2.54 短路帽 | 1×2，2.54 mm 直插 | [排针 C492401](https://www.lcsc.com/product-detail/C492401.html) · [短路帽 C100114](https://www.lcsc.com/product-detail/C100114.html) |

## 布局与首板调通

1. 先核对核心板实物的两排孔距、焊盘顺序和天线端。两张参考图的排针标注不同，复用块导入后以手头的实物逐脚核对。给 SuperMini USB 插头保留开盖后的插拔空间，演示外壳只给载板供电 Type‑C 开孔。 [C6 引脚图](<../../materials/ESP32-C6 super mini_pinout.png>) · [尺寸参考图](../../materials/核心板引脚间距定义.png) · [现有 EDA 复用块](../../materials/ReuseBlock_esp32c6_2026-11-11.epro2)
2. 首版按两层载板布局，底层尽量保持完整地。天线放在板边并伸出载板或在下方开缺口，远离超级电容、卡座金属和升压电感。超级电容靠近升压输入，预留 `VBUS_5V`、`VCAP`、`SYS_5V` 和 GND 测试点。载板供电 Type‑C、OLED 和卡口先按实际安装方向摆放。 [Espressif 模组天线布局指南](https://docs.espressif.com/projects/esp-hardware-design-guidelines/en/latest/esp32c6/pcb-layout-design.html#general-principles-of-pcb-layout-for-modules-positioning-a-module-on-a-base-board)
3. 首板先确认外电供电和 TF 读写。超级电容充好后，在写入已知内容时拔掉载板 Type‑C。确认短保存流程是否完成，再插电重启，读回已保存的内容。
