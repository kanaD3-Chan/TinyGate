# Known Issues

更新：2026-12-15

范围：`main`（7a7958b）+ `audit/agents-compliance`。本清单只记录**尚未解决**的问题；已修正项见文末。

责任边界按 `docs/architecture.md`：C 组件问题由 C 侧处理，Rust 主线问题由 Rust 侧处理。不要为了让本清单变短而跨边界改对方的文件。

## C / `components/tg_zigbee`（owner：C 组件侧）

### 已修复并通过宿主测试

| 项目 | C 侧处理 |
| --- | --- |
| P0 SDK 锁与表访问 | SDK 主循环派发回调与应用入口共用 SDK 锁。应用取锁后复查 `ready`，`s_lock` 只保护状态与计数。宿主桩覆盖取锁时就绪状态变化。 |
| P1 IEEE 查询与换址 | 8 个查询槽通过 token、30 秒有效期和提交时的路由序号关联。查询成功后核对回显、IEEE、SDK 正反向映射及期间发生的路由变更。换址响应可替换旧 proof。同一设备刷新沿用原槽。16 条变更历史覆盖已清理或已淘汰的 proof，历史满后无法判定新鲜度的查询会被拒绝。 |
| P1 Bind 身份与回调关联 | SDK 锁内复用 OnOff 的身份检查。8 个槽先保存请求快照再提交，SDK 回调用独立 token 取走快照，应用 ID 沿用既有 ABI。重复、过期回调和提交失败都按 token 处理，两个请求表使用 64 位单调毫秒时间。 |
| P2 Active Endpoints / Simple Descriptor | 保留原始 ZDO status，日志区分 SDK、ZDO 和本地校验。成功响应核对短地址、端点、列表及描述符长度。每次发现最多提交 8 个不同的有效端点。 |
| P2 地址与事件 | 扩展地址事件仅在身份一致时补短地址，否则保留 IEEE 与 `0xffff`。`tg_zigbee_address_for()` 校验双向映射及本地 proof。TX_CONFIRM 按地址模式读取对应字段并限频记录异常。缓存命中的 `resolve()` 遇队列满返回 `ESP_ERR_NO_MEM`，同时累计丢弃量。 |

**Host Tested**。`components/tg_zigbee/test/run-host-tests.sh`（`zigbee_state_test` 与 `tg_zigbee_adapter_test`）及 `tests/zigbee-host`（21 项宿主测试）全部通过。**Build Verified**。`cargo build --target riscv32imac-esp-espidf` 完整固件构建与增量重编链接通过（已确认 `zigbee_state.c` 符号链接进 `tiny-gate` ELF）。

### 待上板验证

- 配网（`feat/ble-provisioning` 分支）：已用真实 AP 验证完整链路——BLE 写 Wi-Fi 凭据 → `tg_wifi_connect` 拿到 IP（`192.168.5.227`）→ notify `online` 并撤掉二维码；状态页 Wi-Fi 图标随 `has_ip` 点亮，SNTP 同步后顶栏显示 UTC+8 墙钟（实测 `09:58`）；终端写入 → notify `terminal connecting` → `tg_ble_connect`。release 固件分区 93.97%（1,847,488/1,966,080），debug 98.3%，后续加功能前需精简或调整分区表。待做：真实 BLE 传感器/控制器终端的连接与数据上报、掉线/重配流程、凭据持久化。
- 用两台可独立控制的节点检查回调内查表、真实换址、短地址复用、Announce/Leave 与迟到 IEEE 响应的先后关系。确认 Leave 后 SDK 旧映射的失效时序。
- 验证 Bind 迟到回调和实际绑定上报。选择依赖绑定才上报的设备，检查 Bind 和 Configure Reporting 回执及实际报告。
- 抓取 OnOff 成功及失败的 TX_CONFIRM，核对地址模式、目标地址与端点、Cluster（OnOff 为 `0x0006`）、TSN、request ID 和 status。typed OnOff 的发送 Cluster 已由本地 SDK 2.1.0 库核实。
- 用多端点及属性突发测试队列溢出和恢复，记录取锁超时、SDK 任务栈余量及实机长时间运行情况。核对 SDK 对异常变长属性和描述符的解析。
- 观察异步启动或主循环失败后的就绪状态与重启恢复。Read、Configure Reporting 和 Discover 的现有入口只接收短地址，设备身份验证受公开 ABI 限制。

## Rust 主线（owner：Rust 侧）

### P1 MQTT 上云尚未实现持久断网补传

- 位置：`gateway/uplink/mod.rs` 的 `OUTBOX`（内存 VecDeque，上限 16 条，满时丢弃最旧事件并计数）。
- 现状：events 翻译、status/LWT、15 秒心跳、commands 接收与 command_results 发布已在本地
  Mosquitto + Go 后端联调通过；断网期间事件只保留最近 16 条内存记录，重启或长时间断网会丢事件，
  尚未实现契约中的持久队列与 `replayed=true` 限速补传。
- 建议：后续在 `gateway/uplink/` 增加有界持久队列（NVS/SD）与补传调度，再宣称 M3 完整。

### P1 远端 MQTT 网关凭据与 ACL 待部署

- 远端 Broker `39.107.159.76:8883`（TLS，证书由 TinyGate-CA 签发）已放行并实机验证握手成功；
  默认构建使用 `TG_MQTT_HOST/PORT/TLS/USER/PASS` 编译期覆盖，当前默认用户 `tinygate-dev` 尚无密码。
- 需要服务端为每个 gateway_id 配置独立 MQTT 用户/ACL（publish events/status/command_results，
  subscribe commands）；`backend` 账号只读，无法代发网关上行。
- 服务端自动登记边缘子设备的改动见 TinyGate-Server PR（待部署）；当前远端目录仍只有种子设备。

### P2 BLE 通用传感器协议与云端 BLE 命令仍待落地

- 网关直连的 TinyGate BLE LED 控制器已通过 `ble_<12 hex>` `DeviceId` 发布 `device_presence`
  与 `brightness` 属性，可被本地管理与后端自动登记；App 可通过 BLE 会话控制亮度。
- 其他 BLE 传感器/执行器的 GATT 协议尚未实现；`.ieee()` 仅对 Zigbee 有效，云端/局域网命令
  目前仍只支持 Zigbee `set_power`，BLE 亮度尚未开放 `set_brightness` 命令动作。

### P2 命令终态落盘失败后的阻塞

- 位置：`gateway/zigbee/service.rs` 的 `RESULT_RETRY_LIMIT`。
- 现状：终态重试 30 次后停止；`completion` 仍保留，命令流水线保持阻塞，不会误报成功。
- 建议：上板观察 NVS 故障恢复策略；若需要降级，明确“结果只在内存、重启丢失”的产品语义后再改。

### P2 宿主测试不覆盖真实 C 协议栈

- 位置：`tests/zigbee-host`。
- 现状：fake `Radio` + 内存 `Store`，覆盖策略层；C 的路由/bind/队列行为不在其中。
- 建议：C 侧补 `components/tg_zigbee/test` 或主机 C 测试；上板验收按 `docs/zigbee-bringup.md` 执行。

## 已修正（不在本清单）

- 全新 `zb_nvs` 首次组网与 NimBLE 配网同时启动导致 BDB formation 卡住：`provisioning_service` 先等待 `zigbee_ready`（15 秒上限）再启动 BLE 广播；实机验证空 NVS 下约 0.75 秒完成组网并打开 60 秒入网窗口。
- 4MB Flash 分区升级：`sdkconfig.defaults` 选择 4MB，factory 0x10000/0x3E0000，zb_nvs 0x3F0000/0x10000；固件含 TLS 后镜像约 2.02MB（49.7%）。
- 非阻塞 lwIP socket 忽略 `SO_RCVTIMEO` 导致 MQTT 心跳停止：`uplink/client.rs` 的 TCP/TLS 传输统一改为 non-blocking + 显式轮询截止时间。
- 新增 Zigbee 光照/温湿度传感器接入：协调器端点登记 `0x0400`/`0x0405` client cluster；Rust 以标准簇注册表把发现的 `0x0400`/`0x0402`/`0x0405` 映射为 `illuminance`/`temperature`/`humidity`（含单位与换算）；2026-12-14 实机验证入网 → Read/Bind/Configure Reporting → 上报全链路。
- `build.rs` 不再把增量 C 构建失败降级为 warning。
- `Display` 收窄为 crate 私有，UI 是唯一构造者。
- 生产路径的 `unwrap()` 已清理；UI 私有区 `expect` 注明不变量。
- 入网窗口、端点表、终态落盘重试已加上限。
- `AGENTS.md` / PR 模板的图标路径已同步到 `src/ui/mod.rs`。
- peer/pending 的粒度测试已恢复。

## 验证状态

- Build Verified：`cargo build` 通过。
- Host Tested：`tests/zigbee-host` 33 个测试通过（含 MQTT 编解码、翻译、命令校验与 mock broker 往返）。
- Static：`cargo clippy --all-targets` 无警告；两个 crate 的 `cargo fmt --check` 通过。
- Hardware Verified：照度 + 温湿度节点（`0x0400`/`0x0402`/`0x0405`）入网、Bind/Configure Reporting 与变化/周期上报已实机验证；MQTT 翻译层已在本地 Mosquitto + Go 后端验证 events/status/commands/results 与 Web 设备展示，远端 8883 TLS 握手/连接已验证；本清单其余 C 行为仍待上板确认。
