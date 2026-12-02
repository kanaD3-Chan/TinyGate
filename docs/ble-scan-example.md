# BLE 扫描驱动示例

> 2026-11-16 已新增双连接 Central/GATT、读写与通知订阅接口，见
> [Wi-Fi / BLE / RGB 串口联调](connectivity-and-rgb.md)。下文描述扫描子功能。

> 2026-11-14：BLE 已迁入独立 `components/tg_ble` 组件。
> 扫描示例见[历史联调快照](https://github.com/SivRoua/TinyGate/tree/c3bdc2274f8eb0f3d6e7c7619528029b77e7f36f)。`main` 是网关产品主线。
> 完整目录与新接口见 [板上资源驱动说明](onboard-drivers.md)。

本例实现 ESP32-C6 的传统 BLE 广播扫描，不需要外接排针、SD 或 OLED。
不包含 GATT 连接、控制两台 S3 或 Wi-Fi/Zigbee 共存验证。

## 代码归属

| 文件 | 职责 | 分工 |
| --- | --- | --- |
| `components/tg_ble/include/tg_ble.h` | C ABI、扫描配置、事件与错误约定 | 硬件/驱动成员 |
| `components/tg_ble/src/tg_ble.c` | NimBLE 生命周期、GAP 扫描、回调与事件缓存 | 硬件/驱动成员 |
| `components/tg_ble/CMakeLists.txt` | C 源文件、bt/nvs_flash 依赖 | 硬件/驱动成员 |
| `sdkconfig.defaults` | 启用 NimBLE 与扫描角色 | 双方协作 |
| `src/drivers/radio/ble.rs` | 生成绑定的安全封装、资源所有权 | Rust 核心成员 |
| `src/drivers/radio/ble_ad.rs` | 广播名称解析 | Rust 核心成员 |
| 历史联调快照 | 示例业务：等待就绪、扫描、打印、退出 BLE | Rust 核心成员 |

Cargo extra_components 使用 `components/platform_bindings.h` 汇总公开头文件，
各 C 组件保持独立；Rust 不手写 BLE extern 声明。

## 驱动方式

```text
Rust Scanner::new()
  -> C tg_ble_init()
  -> NVS 初始化（不自动擦除）+ NimBLE Host 启动
  -> Host sync 回调将 ready 设为 true

Rust Scanner::start(15000)
  -> C tg_ble_scan_start()
  -> NimBLE GAP 主动扫描
  -> GAP 广播回调复制报告到固定 32 项环形缓存

Rust Scanner::poll()
  -> C tg_ble_poll_event() 非阻塞读取值副本
  -> Rust 解析名称、反转地址字节用于显示、输出日志
```

协议栈在自己的任务中接收广播；Rust 每次无事件时休眠 10 ms。
回调不调用 Rust、不分配业务对象、不写 SD、不打印广播日志。
回调与读取任务通过短临界区保护状态和定长复制。

## 接口与生命周期

所有公开 C 调用必须由同一个应用任务串行执行，禁止 ISR/Host 回调调用。
此组件独占 NimBLE 初始化与销毁，不可与另一套 BLE 管理代码同时使用。
Rust 包装通过进程级所有权标记防止重复创建，且 Scanner 不可跨线程传递或共享。

| 接口 | 说明 |
| --- | --- |
| `tg_ble_init` | 检查 Host 任务创建结果，成功后等待 ready |
| `tg_ble_get_status` | 查询 initialized/ready/scanning、累计丢弃数、最近 Host 错误 |
| `tg_ble_scan_start` | 有限时扫描，时长 `1` 至 `INT32_MAX - 1` ms，间隔和窗口单位为 0.625 ms |
| `tg_ble_poll_event` | 返回报告、扫描完成或 Host reset；暂无事件返回 ESP_ERR_NOT_FOUND |
| `tg_ble_scan_stop` | 取消当前扫描，已停止时返回成功 |
| `tg_ble_deinit` | 应用任务停止 Host，确认任务退出后释放 BLE port 和控制器，保留共享 NVS |

空指针或参数越界返回 `ESP_ERR_INVALID_ARG`，其中 `INT32_MAX` 是 NimBLE 的无限扫描保留值。
未就绪、重复初始化或扫描中再次启动返回 `ESP_ERR_INVALID_STATE`。扫描 SDK 调用失败返回 `ESP_FAIL`，
最近的底层扫描或 reset 错误可从 `last_host_error` 查询。普通 GATT 写按连接当前协商的 ATT MTU 限长，
详见 [BLE Central 写入与事件契约](connectivity-and-rgb.md#ble)。

Host 保留 ESP-IDF 的任务名、栈、核和优先级。创建失败时直接释放已初始化的 port 和控制器，
清理成功返回 `ESP_ERR_NO_MEM`。停止前等待 SDK 启用 Host，停止成功后等待 Host 退出运行循环并挂起，
两处等待各有 1 秒上限。等待超时返回 `ESP_ERR_TIMEOUT`，后续 `deinit` 从未完成的阶段继续。
SDK 的 `nimble_port_stop()` 自身仍为阻塞调用。SDK 初始化、停止或拆除若留下无法确定的状态，
驱动保留所有权并拒绝复用，直到重启。`deinit` 的 `ESP_ERR_INVALID_STATE` 表示组件已无待清理资源。

扫描配置默认 100 ms 间隔、50 ms 窗口、主动扫描、控制器重复过滤。
仅支持传统广播，每个报告最大 31 字节。扫描响应作为独立报告保留，
advertising_type=4（Rust 的 scan_response=true）；不自动拼接广播与响应。
地址按 NimBLE 原始顺序保存，显示时反序；地址类型一起传递。
随机地址不等于稳定设备 ID；扫描报告数量也不等于独立设备数量。

报告缓冲满时丢弃新报告并累计 `dropped_reports`。每个扫描会话只发布一次完成事件，
排在该会话的报告之后。手工取消成功或 SDK 返回 `BLE_HS_EALREADY` 时，会补发 `reason=0` 的完成事件，
如果自然完成已发布则保留它的 SDK 原因码。开始下一轮前须消费上一轮的报告及完成事件。

Host reset 清退旧报告、扫描完成、GATT 链路、队列和在途请求，随后优先发布带 NimBLE 原因码的
`TG_BLE_EVENT_RESET`。旧 SDK 回调无法更新新会话。累计丢弃数跨 reset 保留，同一次初始化期间持续累计。
多次未消费的 reset 合并为最近一次。收到 reset 后等待 `ready` 再扫描，GATT 调用方重新连接和发现句柄。

## 构建与运行

沿用项目 `.cargo/config.toml`、ESP-IDF v6.1 和 Rust esp 工具链。
未配置的机器先参考 `.cargo/config.toml.example` 设置本机工具路径。

```powershell
cargo build
# 接板并选择正确串口后执行；此步骤将烧录固件：
cargo run
```

程序等待 Host 就绪最多 10 秒，扫描 15 秒，消费剩余报告后打印统计并关闭 BLE。
关闭后保持空闲，按板上 RESET 可重新运行。示例不会初始化其他外设占位驱动。
名称仅在对应报告含本地名称字段时出现，None 是正常情况。
附近设备必须实际发送 BLE 广播，仅打开手机蓝牙不保证可被发现。

以下是预期格式，并非实测日志：

```text
TinyGate C6 BLE scan example: C driver -> Rust events
Scanning for 15 seconds (active scan, duplicate filter enabled)
AA:BB:CC:DD:EE:FF type=1 RSSI=-60 dBm response=true name=Some("S3-A") data=[...]
Scan complete: native reason=...
Reports=... dropped=... host_error=0
BLE stopped and deinitialized. Reset board to scan again.
```

## 验证

在仓库根目录运行 C 驱动宿主故障注入测试。

```sh
components/tg_ble/test/run-host-tests.sh
```

无需硬件的名称解析测试：

```powershell
rustc --test src/drivers/radio/ble_ad.rs -o target/ble-ad-tests.exe
./target/ble-ad-tests.exe
```

上板检查：

1. 开启一个已知名称的 BLE 广播源，检查地址、RSSI、名称和扫描响应。
2. 无广播源时仍应按时正常完成，不把“零报告”当作错误。
3. 临时在调用端将扫描时长加长、提前调用 stop，验证完成事件后可以销毁。
4. 消费完上一轮报告与完成事件后再次 start，验证重复扫描。
5. 临时放慢消费或关闭重复过滤，检查缓存满时 dropped_reports 增长、完成仍可读。
6. 测试非法窗口、重复 init/start、shutdown 后调用应返回错误，不能访问失效对象。

若 NVS 初始化报空间或版本问题，本例返回错误，不自动擦除已有配置。
构建成功不等于射频验证成功；Wi-Fi/BLE/Zigbee 共存应另行测量。

参考：
- https://github.com/espressif/esp-idf/tree/v6.1/examples/bluetooth/nimble/blecent
- https://github.com/esp-rs/esp-idf-sys/blob/master/BUILD-OPTIONS.md
