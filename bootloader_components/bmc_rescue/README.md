# BMC 独立恢复组件

在正常应用加载前检查 RTC 启动计数和按键手势，必要时进入 ESP ROM 下载模式。
恢复入口不依赖 BLE、Wi-Fi 或 APP 文件系统；GPIO 从同一 `sdkconfig` 读取。

bootloader 与应用首次安装时需使用相同 RTC 保留配置：

```text
CONFIG_BOOTLOADER_CUSTOM_RESERVE_RTC=y
CONFIG_BOOTLOADER_CUSTOM_RESERVE_RTC_SIZE=0x10
CONFIG_BOOTLOADER_CUSTOM_RESERVE_RTC_IN_CRC=n
```

连续三次启动未获得 APP READY，第四次启动进入恢复。深睡时检测到按键立即
加载 BMC 应用并传递 RTC 按下时间，应用在提供 SPL 的同时计时。1 秒前松手切断
APP 电源，持续按满 5 秒进入 ROM 恢复。BMC 非冷启动时也可长按 5 秒请求恢复。
纯电池下继续长按可触发 BQ25601 QON 硬复位。QON 断电后的冷启动不重新判定仍
按住的键。计数仅在 APP READY 后清零。
实际进入 ROM、D1s FEL 和供电时序仍需结合具体硬件验证。

主机回归：`python3 bootloader_components/bmc_rescue/tests/test_rescue.py`。
