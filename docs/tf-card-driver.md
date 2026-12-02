# TF 卡驱动

ESP32-C6 使用 SPI2 访问 TF 卡，驱动将 SPI 时钟上限设为 4 MHz。模块与核心板需共地。

| 模块信号 | ESP32-C6 引脚 |
| --- | --- |
| CS | GPIO0 |
| SCK | GPIO1 |
| MOSI | GPIO2 |
| MISO | GPIO3 |

C 组件 [tg_sdcard](../components/tg_sdcard/include/tg_sdcard.h) 负责初始化总线、识别卡片和挂载已有的 FAT 卷，挂载路径为 `/sdcard`。驱动只在应用显式调用时挂载，挂载流程不格式化卡。

### C 驱动挂载与清理

挂载前验证 SDK 报告的扇区数为正，且扇区大小在 FatFs 配置范围内并为 2 的幂。
`capacity_bytes` 用 64 位乘法计算卡的原始容量。当前固件的 FatFs 未启用 exFAT。
出厂为 exFAT 的卡可以通过 SPI 探测。若 FatFs 返回 `FR_NO_FILESYSTEM`，驱动报告
`ESP_ERR_NOT_SUPPORTED`。

FatFs 卷、VFS 注册、diskio 盘号、SDSPI 设备和 SPI2 总线分别跟踪。调用者须在卸载前
关闭该卷的文件。如果卸载中断，可用 `tg_sdcard_deinit()` 重试。ESP-IDF v6.1 的
`esp_vfs_fat_unregister_path()` 即使返回错误也可能已经释放 FAT 上下文。本组件记录
该错误，继续释放 diskio 和 SPI 资源，重试时跳过已释放的上下文。挂载失败使用同一清理
路径，有残余资源时须先完成清理。释放阶段的底层 `ESP_ERR_INVALID_STATE` 映射为
`ESP_FAIL`。FAT 盘号与注册表由进程共享。如有其他 FAT 挂载者，所有挂载者须共同串行化
卷控制操作。v6.1 的 diskio 注册内部仍有内存分配断言。

### C 侧 P0 写入风险

固定 SDK 的 `sdmmc_write_sectors_dma()` 在多块写命令失败后会执行 ACMD22（SPI
路径也适用）。ACMD22 成功时会覆盖原写入错误。即使卡报告的已写块数少于请求数，
FatFs diskio 仍可能收到成功。M4 持久化验收前须在 SDK 层验证该错误能传到调用方，
并用真卡验证失败后的读回结果。

`components/tg_sdcard/test/run-host-tests.sh` 覆盖挂载阶段故障、释放副作用、重试及
64 位容量计算。ACMD22 错误传播需要独立的 SDK 层验证。

Rust 的 [SdCard](../src/drivers/board/sdcard.rs) 封装 `mount()`、`info()`、`path()` 和 `unmount()`。挂载后可通过 `std::fs` 访问文件。由一个应用任务持有挂载实例，卸载前先关闭该卷上的文件。
