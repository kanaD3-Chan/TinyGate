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
     | `6f1a0003-7d3c-4c1e-9a7f-74696e796761` | 网关 → App（notify） | 状态 JSON：`{"state":"connecting|online|failed","ip":"a.b.c.d"}`；终端接入回执 `{"state":"terminal","result":"connecting|failed|invalid"}` |
     | `6f1a0004-7d3c-4c1e-9a7f-74696e796761` | App → 网关（写） | 终端接入指令，一行文本 `<role> <address> [public|random]`，`role` 为 `sensor` 或 `controller`，`address` 为 `AA:BB:CC:DD:EE:FF` 或 12 位十六进制；网关用已有 BLE central 连接对应终端 |
3. 网关收到凭据后调用 `tg_wifi_connect`（底层 `tg_wifi` 组件已支持），成功后屏幕退出二维码恢复状态页；
   App 可继续用同一二维码建立 BLE 会话，下发 `role=sensor|controller` 让网关连接 BLE 终端。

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
