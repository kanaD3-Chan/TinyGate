# 配网与 BLE 终端接入契约 v0

## 显示条件

网关屏幕显示配网二维码的条件（`gateway/provisioning.rs::needs_provisioning`）：

```
!wifi_has_ip && ble_links == 0
```

- `wifi_has_ip`：`tg_wifi_get_status().has_ip`（Wi-Fi STA 已连上并拿到 IP）
- `ble_links`：`tg_ble_get_links().links`（已连接的 BLE 终端数，0 表示没有传感器/控制器终端）
- 任一满足（有网或已有 BLE 终端连接）都不显示二维码。当前主线未启动 Wi-Fi/BLE，
  因此开机必显示；待配网与 BLE 里程碑接入后该条件变为动态。

## 二维码内容

```
tg://prov?v=1&gw=<gateway_id>&t=<token>
```

| 字段 | 说明 |
| --- | --- |
| `v` | 协议版本，当前 `1` |
| `gw` | 网关持久身份 `gateway_id`（`[A-Za-z0-9_-]`，当前占位 `tinygate-dev`） |
| `t` | 会话令牌：MAC 后两字节十六进制 + `-` + `boot_counter`，例如 `fe0b-29`；只用于把扫码绑定到本次启动，不是安全密钥 |

- 载荷保持 ≤ 53 字节：128×64 屏幕以 ECC Low、1 模块静区、2 倍缩放渲染（29 模块，58×58 px）。
- 二维码不含任何 Wi-Fi 密码或其他秘密。

## App 流程

1. 相机扫描屏幕二维码，解析出 `gateway_id` 与 `t`。
2. 手机通过 BLE 连接网关的配网服务（网关作为 BLE 外设）：
   - 广播名：`TinyGate-<MAC 后四字节>`，例如 `TinyGate-fe0b`
   - 服务 UUID：`6f1a0001-7d3c-4c1e-9a7f-74696e796761`
   - 特征：
     | 特征 UUID | 方向 | 内容 |
     | --- | --- | --- |
     | `6f1a0002-7d3c-4c1e-9a7f-74696e796761` | App → 网关（写） | Wi-Fi 凭据，两行 UTF-8 文本：第一行 SSID，换行后为密码（开放网络为空），总长 ≤128 字节；SSID 1–32 字节，密码 0 或 8–63 字节 |
     | `6f1a0003-7d3c-4c1e-9a7f-74696e796761` | 网关 → App（notify） | 状态 JSON：`{"state":"connecting|online|failed","ip":"a.b.c.d"}`；终端接入回执与扫描结果见“BLE 终端扫描与连接” |
     | `6f1a0004-7d3c-4c1e-9a7f-74696e796761` | App → 网关（写） | 终端指令，一行文本：`scan` 扫描附近兼容终端；或 `<role> <address> [public|random]` 让网关连接指定终端（`role` 为 `sensor` 或 `controller`，`address` 为 `AA:BB:CC:DD:EE:FF` 或 12 位十六进制） |
3. 网关收到凭据后调用 `tg_wifi_connect`（底层 `tg_wifi` 组件已支持），成功后屏幕退出二维码恢复状态页；
   App 可继续用同一 BLE 会话。

### BLE 终端扫描与连接（便捷接入，v0 扩展）

- App 向 `...0004` 写入 `scan`；网关启动一次约 3 秒的有限 BLE 扫描，只保留兼容的 TinyGate 终端并合并广播/扫描响应中的名称与 RSSI。兼容设备为：
  - 控制器：广播名以 `TinyGate-LED-`、`TinyGate-Controller-`、`TinyGate-Ctrl-` 开头，或广播 128-bit 控制器服务 UUID `6f1a1001-7d3c-4c1e-9a7f-74696e796761`；
  - 传感器：广播名以 `TinyGate-Sensor-`、`TinyGate-SNS-`、`TinyGate-Env-` 开头；
  - 网关注册自身 `TinyGate-<4 位 MAC>` 不属于兼容终端；最多返回 8 个，按 RSSI 从强到弱。
- `...0003` 扫描通知（单条 ≤128 字节 UTF-8）：
  - `{"state":"scan","result":"started"}`
  - 每个设备一条 `{"state":"scan_device","name":"TinyGate-LED-3ee4","address":"AA:BB:CC:DD:EE:FF","type":"public|random","role":"controller|sensor","rssi":-52}`；名称过长时截断以适配 128 字节。
  - `{"state":"scan","result":"complete","devices":N}`
  - `{"state":"scan","result":"failed","reason":"busy|start|reset"}`
- App 展示扫描结果，用户点选后向 `...0004` 写入 `<role> <address> <public|random>`；网关以 BLE Central 连接该终端，并继续通过 `...0003` 通知：
  - `{"state":"terminal","result":"connecting","address":"..."}`
  - `{"state":"terminal","result":"connected","address":"...","connection":N}`
  - `{"state":"terminal","result":"failed","address":"..."}` 或 `{"state":"terminal","result":"invalid"}`
  - 链路断开时 `{"state":"terminal","result":"disconnected","address":"...","connection":N}`
  - 同一地址已连接时重复点选直接回 `connected`，不重复建立链路。`address`/`connection` 为新增可选字段，旧客户端忽略未知字段仍可工作。
- BLE 控制器连接建立后，网关自动发现服务 `6f1a1001-...` 与亮度特征 `6f1a1002-...`，订阅 CCCD `0x2902` 的 Indicate 并读取一次初始亮度；随后 App 可向 `...0004` 写入 `brightness <address> <0..100>` 控制亮度。网关通过 `...0003` 通知：
  - `{"state":"brightness","result":"reported","address":"...","value":N}`：初始亮度读取、Indicate 上报或重复连接时的当前值。
  - `{"state":"brightness","result":"applied","address":"...","value":N}`：已向亮度特征写入 `N`，并收到设备 Indicate 回执确认。
  - `{"state":"brightness","result":"failed","address":"...","value":N,"reason":"not_connected|unsupported|discover|subscribe|read|write|confirm"}`：控制失败；`value` 仅在写入失败时出现。

## 实现状态

| 能力 | 状态 | 位置 |
| --- | --- | --- |
| 无网/无 BLE 状态判定 | Implemented / Hardware Verified | `src/gateway/provisioning.rs`、`src/drivers/radio/connectivity.rs` |
| OLED 二维码渲染 | Implemented / Hardware Verified | `src/ui/mod.rs::draw_qr`、`src/drivers/board/display.rs` |
| 二维码载荷/TTL 与布局测试 | Host Tested | `tests/zigbee-host` |
| BLE 外设配网服务 | Hardware Verified（广播 `TinyGate-fe0b`、GATT 服务/三特征发现、写入与 notify 已在 COM6 实测） | `components/tg_ble/src/tg_ble_prov.c` |
| 配网任务（BLE→Wi-Fi，终端绑定） | Hardware Verified（真实 AP `Reacher_net` 拿到 IP 后 notify `online` 并撤掉二维码；终端绑定→notify `terminal connecting`→`tg_ble_connect` 已实测） | `src/gateway/provisioning_service.rs` |
| 状态页连接指示与 SNTP 校时 | Hardware Verified（拿到 IP 后 Wi-Fi 图标转正常，SNTP 同步后顶栏由开机时长切换为 UTC+8 `HH:MM` 墙钟） | `src/drivers/sys/clock.rs`、`src/ui/mod.rs`、`src/gateway/bus.rs` |
| App 端扫码与 BLE 客户端 | Hardware Verified（独立 Flutter 工程 `../TinyGate-App`；Android 7.1.1 与 Android 16 实机验证：扫码/手动输入 → BLE 连接 → Wi-Fi 写入并显示 `online`/IP → 终端绑定显示“指令已下发”）；`tools/ble_prov_test.py` 是主机冒烟脚本 | `../TinyGate-App` |
| 网关 BLE 终端扫描与点选连接 | Implemented / Hardware Verified（COM6 + S3 `TinyGate-LED-3ee4`：BLE 客户端连接网关后写 `scan` 收到 1 个兼容设备；写 `controller 3C:DC:75:72:3E:E6 public` 收到 `connected`；重复连接直接回 `connected`；`tools/ble_terminal_scan_test.py` 主机冒烟已实测） | `src/gateway/ble_scan.rs`、`src/gateway/provisioning_service.rs`、`src/drivers/radio/ble_provision.rs` |
| 网关 BLE 控制器亮度控制 | Implemented / Hardware Verified（COM6 + S3：连接后读回 `reported 0`；写入 50/0/100 均收到 `applied`，S3 串口确认 duty 2048/0/4096） | `src/gateway/provisioning_service.rs`、`tools/ble_terminal_scan_test.py` |
| App 端扫描列表、点选连接与亮度滑块 | Implemented / Build Verified（`flutter analyze`、`flutter test` 17 项、release APK 构建通过；待手机实机复测） | `../TinyGate-App` |
| 配网凭据与 BLE 绑定持久化 | Implemented / Hardware Verified（Wi-Fi 凭据保存在 `tg_wifi` NVS；BLE 绑定保存在 `tg_ble` NVS；复位后日志出现 Wi-Fi 自动重连、BLE 自动重连 `TinyGate-LED-3ee4` 并读回 brightness 42） | `src/gateway/settings.rs`、`src/drivers/radio/wifi.rs`、`src/gateway/provisioning_service.rs` |
| BLE 设备事件接入管理/上云 | Implemented / Hardware Verified（`/api/v1/devices` 出现 `ble_3cdc75723ee6` / brightness 42；MQTT 事件使本地后端自动登记 `protocol=ble` 设备） | `src/gateway/model.rs`、`src/gateway/provisioning_service.rs` |
| 三模共存优先级（Zigbee 让出时间） | Implemented / Hardware Verified（启动日志 `Coexistence: WiFi/BLE balanced, 802.15.4 TX/RX low priority`；BLE 扫描窗口降为 25 ms/100 ms；复位后 Wi-Fi 自动连接、BLE 自动重连与 Zigbee 上报均可工作） | `src/gateway/provisioning_service.rs`、`src/drivers/radio/ble_provision.rs` |
