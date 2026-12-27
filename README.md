# ePass BMC

运行期 Wi-Fi 文件原语已接入 HTTP → SPI → Linux `epnfiles`，支持按路径读写、
目录操作和文件信息查询。构建、命令行用法、协议及验证范围见
[wifi-files.md](docs/wifi-files.md)。

`file-bench-status` 中的 `cleanup_unknown=1` 表示未收到有效的独占创建回执。
此时 `cleanup_error` 非零，样本可能仍在。请在再次启动测试前记录 `path`，
核实文件归属后再清理。已确认独占创建的样本在测试结束或取消时仍会自动清理。

APP→BMC 控制扩展：运行期 SPI op 4 接收最多 200 字节的控制命令，并在
回复偏移 96 返回对应命令的文本状态。
op 5 用于正常 Linux 重启期间请求 FEL。控制请求都校验 boot epoch、CRC、
保留字段及 OTA/关机状态。FEL 在主机实际读取成功 ACK 后延迟一秒执行，
未读取 ACK 的请求三秒后取消；复位会清除待执行请求。
Linux 补丁 0025 与设备端 epnbmc 提供 USB 配网和 APP 请求 FEL 入口；需要
同时更新内核、设备端工具与 BMC，不能直接用于旧固件。协议与主机测试通过
不代表实板 SPI 链路、正常重启或 Wi-Fi 联通已经验收。

基于 ESP32-C3 / ESP-IDF 6.0.2 的板级管理固件，负责 D1s 启动服务、
电源与电池管理、串口调试和固件更新。

## USB 蓝牙适配器

先部署本版 BMC 和支持 SPI op 10 的 D1s 内核，再启用配套的 USB 应用。
Linux 进入 APP READY 后，应用通过 `/dev/epass-bmc-hci` 独占 BLE 控制器。
请先断开手机管理器、结束蓝牙 HID 会话、关闭飞行模式并等固件更新完成。
若本地连接与接管同时发生，优先保留本地连接。接管暂停本地管理广播、
调试、HID、擦身收发，电源和电池查询仍走原 SPI 接口。
关闭设备、退出 APP READY、启用飞行模式或连续 5 秒没有有效轮询会释放控制器，
BMC 随后重新同步 NimBLE，按原策略恢复广播。正在恢复时，打开请求可重试。

默认透传标准 BLE HCI。兼容模式需在首次收发前选择，限本次会话。
C3 只对列出的经典蓝牙初始化命令生成应答，并在成功的 `Read Local Supported
Features` 结果中清除 BR/EDR 不支持位。实际 LE 操作、配对、加密及控制器
错误仍按真实结果转发。该模式供兼容性测试，硬件仅支持 BLE，无经典蓝牙或音频。

SPI op 10 沿用 2052 字节帧、启动 epoch 和 CRC。请求字 5 和回复字 11 表示
从偏移 96 开始的载荷长度。载荷头为小端 `u32 session, u32 id, u8 op,
u8 status, u16 length`，其后最多一个含类型字节的 H4 包。子命令为
`1 OPEN / 2 COMPAT / 3 TX / 4 RX / 5 CLOSE`。会话号非零，TX、RX 分别从
1 编号，成功后递增并跳过 0，其他命令使用 0。重试上一笔成功的 TX 或 RX
不会重复发送或消费数据。请求状态为 0，回复状态 0 至 4 依次表示成功、
稍后重试、拒绝、故障、会话或序号过期。TX 支持 Command 和 LE ACL，RX 支持
Event 和 LE ACL，ACL 数据上限 251 字节。扫描拥塞时优先舍弃广播报告，
丢失控制事件或 ACL 时结束本次接管。主机回归运行 `python3 tests/test_bmc_runtime.py`。

## USB 维护结束

D1s 处于 FEL 维护状态时，BMC 识别 UART3 上由 STX 和 ETX 包围的两种帧。仅更新 NAND 时，srgnboot 发送 `EPASS-DFU-DONE` 请求冷启动。组合更新通过 `EPASS-DFU-NEXT` 把下一次上电改回正常启动，但不立即复位，D1s 继续运行外设桥。主机完成 ESP 写入和回读后才请求重启 BMC。首次从未支持 NEXT 的固件升级时，复位后仍可能再进入 FEL 一次，主机按原端口完成启动。

## 功能与接口

- **SPI**：在 D1s SPI0 上提供正常 SPL，并承担 APP 电量、版本、READY、关机
  握手和 OTA 数据传输；D1s 的系统镜像存放在独立 SPI1 NAND。
- **UART**：转发 D1s 控制台，BLE 可分别读取 APP 串口与 BMC 日志。
- **I²C / GPIO**：连接 BQ25601、采样电池电压，控制 APP 复位、电源和实体按键。
- **BLE GATT**：默认广播名 `EPASS-<末4位HEX>`（支持通过 `ble-name-set` 配置最多 32 字节 UTF-8 自定义名并存于 NVS `"ble_cfg"`），主广播携带公司 ID `0xE9A5` 的 4 字节状态/尾号载荷，服务 UUID
  `6e400001-b5a3-f393-e0a9-e50e24dcca9e`。同一 UUID 模板的 `000a` 为应用层认证特征（ECDH P-256 + HKDF-SHA256 + HMAC-SHA256，支持扫码 `MODE_QR`、6 位比对码 `MODE_NC`、统一齿轮救援按键确认 `MODE_RESCUE` 与前向保密 `RESUME`，NVS 维护 8 槽 LRU 绑定表，不依赖系统 BLE SMP）；认证后 `0002/0003`（UART 写入/通知）、`0004`（控制）、`0005`（日志）、`0006/0007`（OTA 上传/状态）、`0008/0009`（文件与菜单设置）全通道执行 AES-128-GCM AEAD 加密，未认证返回 ATT `0x80`，校验失败返回 `0x81`。协议细则见 [docs/ble-pairing.md](docs/ble-pairing.md)。
- **BLE 擦身通信（纯离线）**：NimBLE 实例 0 保持 Legacy 可连接管理广播（`0xE9A5` 子类型 `0x01`），实例 1 使用独立随机地址发送不可连接 BLE 5.0 扩展广播（`0xE9A5` 子类型 `0x02`/续片 `0x82`，次级信道 `2M PHY`，最多 480 字节两包封顶，外层明文 8 字节匿名去重 ID + 内层自适应裸 DEFLATE 压缩的 `32×32` 四色 RGB565 图标、16 汉字昵称与 51 汉字签名）并配合被动扫描（`passive=1`）。开机态按 L1（常态高频）/ L2（手机 GATT 已连接降频）/ L3（Wi-Fi、副屏投屏、OTA 或配对窗口期间自动挂起）三级退避；`auto` 模式下关机后保持 `APP_CORE_DIS`/`MAINSYS_DIS` 断电，按 `25..31s` 随机抖动定时唤醒执行 ~260 ms 收发脉冲，收到的压缩帧优先存入 6 KiB `RTC_NOINIT_ATTR` 变长环（30 分钟同人冷却累加计数，满额溢写至 `storage` 分区 4 KiB 裸页），满 24 小时或电量低于 15%（无 VBUS）自动退回纯 Deep-sleep。SPI `reply[13]` 回报未读条数（内核 `ble_pass_unread`）。
  冷启动扫描擦身记录时，已识别的记录页校验失败会立即重读一次。若仍失败，
  暂停接收新记录、导出和确认，直到重新扫描成功。请先重试读取，避免丢失未读记录。
  仅在确定要丢弃全部记录时使用 `ble-pass-clear`，它也会清除校验失败的记录页。
- **Wi-Fi HTTP**：经已认证 BLE 控制通道配置 STA/AP 后，使用会话 Bearer token 访问
  `/v1/control`、`/v1/channels/ota`、`/v1/status`；
  `/v1/bmc/firmware` 用于查询或上传 ESP 应用。ESP 重启后需重新配网获取 token。

控制命令包括 `status`、`power-status`、`boot`、`reset`、`hold`、`fel`、`rescue-bridge`、
`wifi-sta`、`wifi-ap`、`wifi-stop`、`ota-status`、`ota-finish`、`ota-reboot`、`ble-bonds`、`ble-unpair`、`ble-name`、`ble-name-set`、`ble-pass-status`、`ble-pass-get`、`ble-pass-enable`、`ble-pass-mode`、`ble-pass-put`、`ble-pass-commit`、`ble-pass-pop`、`ble-pass-clear`、`ble-pass-block`、`ble-pass-unblock`、`ble-pass-reset`（SPI `op 4` 另支持 `ble-pair-open`/`ble-pair-status`/`ble-pair-confirm`/`ble-pair-close`）。
BLE 调试为单连接加密服务。引脚配置见
[board_pins.h](main/board_pins.h) 和 [Kconfig](main/Kconfig.projbuild)。

OTA 支持 D1s `boot/rootfs/opensbi` 和 ESP `bmc`。系统分区由内嵌的 srgnboot 直接更新。首级以 HELLO 1 探测请求，HELLO 2 就绪后客户端直接上传系统镜像。首次切换协议先单独升级 ESP 并重启。CH32 固件与 srgnboot 同属 ESP 应用。首级在 APP READY 前经 SPI0 op 8 按偏移取最多 1952 字节，校验完整摘要后刷写。独立目标 6 已停用。
ESP 应用写入备用槽，校验后暂存，`ota-finish` 提交，`ota-reboot` 重启。
分帧升级准备、分区传输或提交失败后请检查 `ota-status` 的 `guard_error`。非零表示保护状态仍待恢复，
请保持供电并按[分帧升级与中断恢复](docs/ota-recovery.md)处理。
保护状态已确认、分帧自更新未完成且连续 120 秒没有进度时，BMC 保持 pending 并重启进救援。ESP OTA 保留 bootloader 和分区表。

## 日期和时间

BLE 控制特征与 D1s SPI 接受 `date <Unix 秒> <UTC 偏移分钟>` 进行手动校时。
`tools/bmc_ble.py clock` 会从主机获取这两个值。`time` 使用相同参数，供客户端
连接时自动校时，也接受携带会话令牌的 Wi-Fi HTTP `/v1/control` 请求。自动校时默认关闭，
`time-policy 0`、`time-policy 1` 和 `time-policy toggle` 修改存于 C3 NVS 的设置。
关闭时，自动请求成功返回 `disabled`，时钟保持原值。

`time-status` 依次返回有效位、自动校时开关、UTC 偏移分钟、校时版本号和当前 Unix 秒。
D1s 启动及收到新一版时间时更新系统时钟。普通 Deep Sleep 保留已校时状态，C3 完全
掉电后必须重新设时。RTC 慢钟当前使用内部 RC，漂移无法由本机独立测量。

## 电池充电

BMC 在启动 BLE 和 APP 前配置 BQ25601：输入限流 500 mA、充电电流
480 mA、恒压 4.208 V、预充 120 mA、终止 60 mA，开启充电终止及
10 小时安全定时器，关闭芯片 I²C 看门狗。此配置用于首次充电验证，
不代表 4.5 V 电池的满充配置，也不代表已完成实测电流或温升验证。

配置过程先禁止充电，写入并回读后才开启充电；每两秒检查配置，修复
芯片复位或 PSEL 检测导致的参数变化。I²C 错误时尝试禁止充电并回读，
无法确认关闭时明确记录 `charge disable UNCONFIRMED`。ADC 初始化不影响
充电配置。芯片冷启动到 BMC 执行之间仍可能使用硬件默认参数。

`tools/bmc_ble.py charger-status` 通过现有 BLE 控制通道读取实时配置及
充电/故障状态；`verified=1` 表示配置寄存器匹配，`enabled` 表示软件充电
使能位，实际是否充电还取决于 CE、输入及保护条件。电流字段是设定值，
不是实测电流。`fault` 是当前故障，`latched` 是本次首次读取的历史故障。

台架测试可用 `bmc_ble.py --address <地址> charger-input 1000` 临时把
BQ25601 输入限流设为 1 A，`charger-input 500` 恢复默认值。成功回复包含
寄存器回读的 `verified` 和 `input_ma`。该操作直接设置充电芯片，供电源
需能提供所选电流；USB 描述符和电池充电电流目标由各自的配置决定。
BMC 在重启、轮询到输入无效或充电完成后使用 500 mA 配置。

Web 控制台现已接入充电状态、节能和广播设置。`power-status` 增加
`bat_valid`、`bat_mv`（原始毫伏）、`bat_filt_mv`（滤波毫伏）、`bat_soc`
（估算百分比）、`bat_age_ms`（采样年龄，未采样为 -1）。无效、超范围或
满 6 秒的样本令 `bat_valid=0` 并清零电压/电量；客户端必须先检查有效位。
电池采样与 APP SPI 查询使用相同快照，不额外采 ADC 或推进滤波器。
BQ25601 只能回报 TS 温度档位和芯片热调节，无法读取实际电流或摄氏温度。

Linux 在 SPI GET 请求的 `request[4]` 传入背光 PWM 加 1（1～256）。纯电池放电时，[电量估算](main/bat_gauge.c)按[负载模型](main/bat_load.c)估算电流并累计耗电，用 3 档和 9 档之间的插值电压曲线缓慢校正。亮度未知、APP 复位或上报满 6 秒后使用平均曲线。放电目标在 8% 以上时，同方向偏差持续 20 秒才变化 1 个百分点。8% 及以下直接使用统一低电量曲线。外电切换时重置电压滤波，拔线后一分钟内抑制电量回升，充电时只在芯片报告完成、供电有效且没有当前故障时显示 100%。

`power-status` 的 `bat_est_ma` 是整机估算放电电流，0 表示不可用。`bat_load` 的位 0～6 依次代表 AP、STA、BLE 连接、擦身扫描、投屏传输、文件传输、APP 断电。`bat_adj_mv` 是学习后对估算曲线额外施加的毫伏修正，`bat_mv` 和 `bat_filt_mv` 仍是端电压。稳定的亮度或无线负载变化可用于学习，校准值仅跨深睡保留。

`bat_tte_s` 按当前负载估算至 0% 的剩余秒数，低电量自动关机可能更早。SPI `reply[14]` 传秒数加 1，Linux 通过 `/sys/class/power_supply/epass-bmc/time_to_empty_now` 暴露秒数。无法估算时 BLE 返回 -1，SPI 返回 0，Linux 返回 ENODATA。

BLE `power-status` 的 `bat_ttf_s` 为预计充满秒数。配套 APP 内核通过
`/sys/class/power_supply/epass-bmc/time_to_full_now` 提供同一结果。
500 mA 档或低于 3.70 V 时，先观察至少 15 分钟的
电压进展再外推，收尾时间使用 1 A 档的估算参数。已充满返回 0；未充电、样本失效、
升压过慢而无法外推、从恒压平台冷启动或预计时间耗尽仍未完成时，
BLE 返回 -1，Linux 返回 ENODATA。切换输入档位后重新建立估算。

首次升级优先在电量充足时使用纯电池供电进行 BLE OTA；确认新固件运行
且配置回读正确后再接 USB。电量不足时先断开电池，USB 供电升级。

## APP 供电交接

APP 断电时板级供电交接会短暂降低 BMC 电压。当前配置关闭 ESP32-C3 brownout，
应用入口同时关闭 detector、analog reset 和 interrupt，避免 bootloader 遗留的
模拟复位位在正常交接中触发复位。此改动配合现有板级时序使用，不表示低电压下
所有外设与 Flash 操作均已验证；日志会回读三项开关状态。

## APP 关机与 BMC 深睡

APP READY/epoch 和 Linux poweroff 协议不变。正常关机或五秒强制关机完成后，
等电源键释放稳定 40 ms，停止 BLE/Wi-Fi 并进入 ESP32-C3 Deep-sleep，
不保留调试窗口。关机采样周期与无线收尾会带来数秒以内的正常入睡延迟。
OTA 未完成、BMC 自身升级及救援状态不自动入睡。

APP_CORE_DIS/MAINSYS_DIS 保持高电平切断 APP 电源（旧板 GPIO18/19，R0.4 GPIO4/5）；APP_RESET 保持有效，跨域 SPI/UART/IRQ
置为无上下拉输入并 hold。深睡期间 BLE 不可连接。纯电池供电时，关机后按下电源键立即开始给
APP 上电并提供 SPL，跳过 BMC 的调试等待。srgnboot 打开开机图背光后通过 SPI
通知 BMC，此时松手即可继续启动。BMC 在松键消抖完成时仍未收到通知就切断
APP 电源并回到深睡。如果 srgnboot 报告无法显示开机图，则按满 1 秒可以松手。
保持按压到 5 秒即进入统一齿轮救援态。纯电池供电时继续按住，QON 仍可按 BQ25601
自身的 8–12 秒阈值触发硬复位。关机后尚未入睡也使用这套判定。

### 关机充电显示

关机时 C3 记录 BQ25601 的外电状态。GPIO2 是充电中断，插线、拔线、充满和故障
都可能触发。C3 读取 REG08 的 PG 位并排除 OTG，只有确认从无外电变为有外电时
才自动给 D1s 上电。已经插线关机、同一根线持续供电、充满或定时擦身唤醒均不重复点亮。
拔线后重新插入可再次点亮。GPIO2 持续为低且未启用擦身时保留 60 秒定时重查。
未能核验充电状态时继续重试。冷上电、普通重启和系统运行中的插线不切换启动入口。

充电时短按 GPIO0 电源键可重新查看电量。即使按键在 C3 应用启动前已松开，
仍通过 GPIO 唤醒记录或已有的 RTC 按键标记识别短按。关机后尚未深睡时也检查
外电和按键。亮屏期间由 D1s 的 srgnboot 处理按键。短按松开后重新计时 10 秒，
长按满 1.5 秒后，首级保持面板运行并切换到开机画面，沿用本轮 epoch
继续启动 Linux。C3 收到开机画面状态后，等本次按键松开再接受下一次长按。

充电启动跳过调试等待和普通按键启动的松键取消判定。BMC 仅在本轮 SPI NAND
首页的 BI01 槽（偏移 `0x80`，768 字节）内，在原 bootinfo 末尾追加独立一行
`charge=1\n`，并同步更新 eGON 校验和。`extracmd` 原样保留，NVS、普通启动
首页和 Logo 分区不变。BootROM 读取备份副本时沿用本轮标记，进入运行期通信
或下一次正常复位后恢复普通首页。FEL、未完成 OTA 和启动失败救援保留原来的优先级。

部署时将支持充电显示的 srgnboot 作为 `EPASS_SRGNBOOT_IMAGE` 嵌入 BMC 应用。
srgnboot 识别 `charge=1` 后直接显示充电动画。该字段独立于 Linux 启动参数。
显示超时或确认拔线后，首级先关屏，通过普通 GET 获取本轮 epoch，再发送
`CHARGE_DONE`（SPI0 运行协议 op 9）。请求的第 4 号字为 epoch，第 5 至 511 号字
均为零，沿用原有序号、CRC 和响应格式。C3 只在本轮充电显示阶段接受该命令，
直接进入 STOPPING，留出 300 ms 回应后切断 D1s 电源。同一 epoch 重发不会推迟断电。
在这 300 ms 内，即使 D1s 自行复位，C3 也会在新 epoch 保留 STOPPING 和原断电期限。
该流程不置位 APP READY，保留启动失败计数。首级报告正常启动画面状态后，
即使 Linux 尚未 READY，C3 也会拒绝该命令。正常系统仍使用 READY 和 POWEROFF。

充电显示期间，srgnboot 每 250 ms 通过 SPI0 GET（op 1）读取电量，
并在 `request[4]` 写入 `0x47524843`（小端 `CHRG`）作为心跳。仅在充电启动且
仍在显示充电画面时，有效心跳才将等待期限延至当前时刻后 30 秒。普通 GET 和无效帧
不续时。在充电显示阶段，等待期满且没有进入维护模式时，C3 断电回睡。
首次收到本轮有效的 `boot-screen-lit` 或 `boot-screen-unavailable` 后，C3 撤销充电
倒计时，开始普通开机的 30 秒 READY 等待。重复上报不会重新计时。
只有主界面发出 READY 才确认启动成功。

### 用户卷扩容

Linux 的 preinit 在迁移旧 UBIFS 前通过 SPI0 控制请求发送 `boot-grow-start`，
将本轮等待 APP READY 的时限设为从请求起 5 分钟。结束时发送 `boot-grow-done`，
恢复从当前时刻起 30 秒的等待。仅普通启动、epoch 匹配、未 READY 且未进入 FEL 时受理。
这两个请求均不确认启动成功，也不清除恢复计数。需要配套的 Linux 控制命令和 preinit。

### 休眠与恢复

bootloader 与应用共享 16 字节 custom RTC 区域：两层恢复计数（低 4 位记录 C3 自身早期崩溃，满 3 次由 bootloader 兜底进入 ESP ROM 下载；高 4 位记录 D1s 未达 `APP READY` 的连续启动失败，满 3 次由 BMC 应用进入统一齿轮救援态）、休眠标记及反码、
每次启动的能力标记。充电维护唤醒不增加任何失败计数；真实开机重新
生成 epoch 并等待 READY。bootloader 记录按键唤醒时间，BMC 应用在 APP 启动期间
继续判定按键。因松键过早而取消开机时，不累计启动失败次数。
`power-status` 增加 `sleep`、`sleep_error`、`wake`（唤醒原因位图）、
`wake_pins` 和 `sleep_block`；它们是软件状态，不能替代电源波形和功耗测量。

首次启用必须一起部署本次的 `build/bootloader/bootloader.bin` 和
`build/epass_bmc.bin`。应用 OTA 不会更新 bootloader；检测不到新版 bootloader
时显示 `sleep=bootloader_required`，保留原来的清醒关机模式。
使用现有 ROM 烧录链路更新 bootloader 和确认过的应用槽位即可，不需要重分区
或重置 otadata、SPL 分区。后续仅修改应用时可继续使用现有 OTA。

可在 BMC 项目根目录运行主机回归。指定 `EPASS_SRGNBOOT_IMAGE` 后，SPI 测试还会
使用实际的首级文件验证普通、充电与救援首页，以及开机图分块读取和备用副本。

```sh
uv run --project tools python -m unittest discover -s tests -p 'test_*.py'
python3 bootloader_components/bmc_rescue/tests/test_rescue.py
```

实板验收需覆盖关机插线首帧、充满后不反复亮屏、短按重亮、拔插重亮、长按进入正常
系统且串口只有一次内核启动，以及纯电池开机、已连接 BLE 时关机和救援入口。
用示波器确认仅维护充电状态时 APP 保持断电，亮屏超时后两条电源轨均关闭，并检查
跨域倒灌。比较电池侧原关机与深睡的稳态电流、唤醒峰值和平均电流。
固件构建和主机测试不代表这些实测已经通过。

## srgncity 平台与设备型号

启动平台固定为 `srgncity`，面板由平台决定。生产刷写时将完整机型字符串写入 BMC NVS 的 `bootinfo/model`。未写入或型号异常时使用 `ArkEPassNext`。允许 1 至 48 字节可打印 ASCII，首尾不能为空格。型号不会改变 BLE 设备标识、用户别名、绑定或软件兼容判断。

Linux 可用 `epnbmc control 'bootinfo-set model=ArkEPassNext R0.6'` 修改该键。提交后会回读校验，重启 BMC 才会重新生成 bootinfo 与 eGON 校验和。型号可通过 BLE 的 HELLO、`device-info` 和 Linux 的 `/proc/device-tree/model` 核对。普通 OTA 保留 NVS。

## srgncity 统一齿轮救援（有线 + 无线）

新版 BMC 只嵌入一份 D1s 首级 `srgnboot.bin`。CMake 核对首级偏移
`0x30` 的 `SC8S` 和偏移 `0x40` 的 `RVB1`，救援桥已压缩在首级内。
普通、关机充电与齿轮救援共用这份程序，各自有独立的 BootInfo 和 eGON 校验和。
默认高速 SPI 后端在进入原生 FEL 时暂停模拟 NAND，由 BootROM 自行进入 FEL。
仅慢速 SPI 后端保留单独的 1 KiB FEL 跳板。

进入统一齿轮救援态（关机/未就绪长按 5 秒、未完成 OTA、D1s 连续 3 次启动失败或 `rescue-bridge` 命令）时，BMC 通过 `BI01` 槽位向救援首级注入板级信息、BLE 标识与 `rescue_reason`/`boot_attempts`。D1s 绘制纯英文仿 BIOS 硬件/原因/恢复指引与黄色齿轮并枚举 `uopbridge` USB 桥，随后由 PG11 拉低 `BMC_TO_APP_IRQ`。此时 BMC 被动预置 `serve_fel = true`，保持 BLE 在线并广播 `RESCUE | PAIRABLE`。FEL 注入的桥也拉低该信号。BMC 在桥运行期间允许长按电源键 2 秒关机，BLE 配对短按和空闲关机计时沿用 BMC 齿轮救援状态。

- **有线恢复**：`epntool flash` 通过齿轮桥 USB 控制请求将 D1s 复位切至原生 FEL 刷写系统；刷 ESP 时由 `uopbridge` 通过 `PE12`/`PE13` 按需拉入 ESP ROM 下载。显示初始化失败或 2.5 秒就绪超时时，BMC 回退让 D1s 进入原生 FEL，同时自身保持 BLE 救援在线。
- **无线恢复**：已配对客户端直接 `RESUME` 连入运行 `ota-ble`/`ota-wifi` 或 `boot`；未配对客户端可发起 `MODE_RESCUE` 配对，用户在 15 秒内短按 1 次电源键确认后完成绑定。
- **退出保护**：救援画面下再长按电源键 2 秒，或纯电池无活跃连接/维护活动满 10 分钟，BMC 切断 D1s 供电并进入 Deep Sleep。详细协议见 [docs/ble-pairing.md](docs/ble-pairing.md)。

## 构建与使用

当前仓库的 `sdkconfig` 选择 R0.4 主板：SPI SCLK/CS 为 GPIO19/18，
APP_CORE_DIS/MAINSYS_DIS 为 GPIO4/5。Kconfig 和 `board_pins.h` 的默认值仍为
旧板，不能删除 `sdkconfig` 后直接把默认构建刷到 R0.4。启动日志会打印实际引脚。
救援 bootloader 从同一个 `sdkconfig` 取得引脚，首次适配必须与应用一起更新。

R0.4 调试构建使用 `idf.py -B build-n0.4 build`，避免与旧构建产物混淆。
板上 Q3 的 EN/BOOT 两路控制需按实际接线确认，不能仅按网络名推断。

启用 ESP-IDF 6.0.2 环境，使用仓库内完整 `sdkconfig` 直接构建：

```sh
make -C ../../buildroot-next -j"$(nproc)" srgnboot uopbridge ch32-touch-firmware
idf.py build
uv sync --project tools
uv run --project tools python tools/bmc_ble.py scan
uv run --project tools python tools/bmc_ota.py --address <BLE地址> bmc build/epass_bmc.bin --boot
```

`tools/bmc-terminal` 提供交互终端；可用 `BMC_ADDRESS` 指定设备，否则自动发现。
`web/index.html` 是离线控制台，`web/ota.html` 是升级页面，使用方法见
[网页说明](web/README.md)。初次安装通过 USB 写入 ESP 应用和启动布局。
应用内嵌统一首级和触控固件，随 ESP 应用的 A/B 槽一起切换。独立
构建默认读取 `../../buildroot-next/output/images/srgnboot.bin`，可用
`-DEPASS_SRGNBOOT_IMAGE=/path/to/srgnboot.bin` 指定正常首级。同目录还须提供
`ch32-touch.bin`。替换普通首级后增量构建会重新计算 BootInfo 版本摘要。
仅兼容旧 `SC8L` 首级时额外嵌入 `uopbridge/d1s-recovery-spl.bin`。
可用 `-DEPASS_UOPBRIDGE_IMAGE=<文件>` 指定旧救援镜像，或用
`-DEPASS_UOPBRIDGE_SOURCE=<目录>` 和 `-DEPASS_D1S_CROSS_COMPILE=<前缀>` 指定源码和工具链。

### 可替换的启动 Logo

Wi-Fi 会话的 Bearer token 也适用于 `/v1/boot-logo`。GET 查询当前选择，PUT
以原始请求体上传一个 gzip 成员，DELETE 恢复默认启动界面。三种请求返回
`source`、压缩字节数和 CRC32、eGON 长度和 checksum，以及本版可用容量。
压缩数据最多 65,536 字节；解压内容依次为 256 个小端 ARGB8888 调色板项
和 480×480 个 C8 索引。BMC 在提交前遍历 DEFLATE 流核对实际展开长度；srgnboot
解压时核对 gzip 校验、尺寸与调色板透明度，再将图居中放到面板上。

新版 [4 MiB 分区表](partitions.csv) 在 `0x30000` 保存一份 64 KiB 开机图。
`0x2f000` 的记录独占一个扇区。替换时先撤下旧图，回读校验通过后提交记录，
中断时由首级绘制默认启动界面，无需另存一张图片。旧表仍使用 `0x320000..0x39ffff` 内的两个 256 KiB 槽，
兼容同址的 `d1s_spl` 或未分配区域。IDF 会拒绝注册与其他分区重叠的空洞。

在 `SC8S` 模式下，BootROM 的八个虚拟副本都只提供首级和 BootInfo。
HTTP 返回的 eGON 长度和校验和只对应带 BootInfo 的普通首级，换图不再影响这两个字段。
srgnboot 按需通过 SPI0 使用与 ROM 相同的 `0x13`、`0x0f`、`0x0b` 序列取图。
行 `0x200` 的数据区以 `LOG1` 开头，后接两个小端 32 位字，依次为 gzip 字节数和
CRC32。长度为零时使用默认启动界面。行 `0x201..0x220` 每行提供 2048 字节，末页空余位置为
`0xff`。BMC 在读取元数据时选定图片，沿用 ROM 的预取缓存。最后一页传完、
回到运行协议或重新启动时释放图片。读取中不能擦写所选图片。

仅在上述图片行，`0x0b` 读出的前四字节用于逐页校验。字节 0、1 是整个
2048 字节数据区 CRC32 的低 16 位，按小端存储并计入末页填充。字节 2 为零，
兼容就绪轮询。字节 3 是 `0x80 | (行号 - 0x200)`。重读先重新选取元数据页，
再检查长度及整图 CRC32 是否仍匹配。整图 CRC32 只覆盖有效的 gzip 字节。

旧 `SC8L` 模式继续使用前六个带图副本和最后两个裸首级副本。
两种模式共用同一份图片记录，更换首级时复核压缩内容的 CRC32。

### BMC 分区升级

新版 `storage` 从 `0x12000` 起共 29 个 4 KiB 页，用于擦身通信。
`ota_1` 位于 `0x40000`，`ota_0` 位于 `0x220000`，各 1920 KiB。
按子类型选槽。常规更新不改表，新版布局只接收带 `EPN-LAY2` 标识的正式镜像。
手机端「设备 → 系统更新」使用独立的过渡固件和官方迁移清单。
Buildroot 的 `package/epass-bmc-firmware/build.py migration` 单独构建该镜像，
检查旧版引导程序和分区表、1536 KiB 上限及 `EPN-MIG2` 标识。
只有该镜像包含 [迁移逻辑](main/bmc_migrate.c)。

接入外电并等待擦身记录同步，手机会核对原设备、安装过渡固件、改表并安装整包。
迁移保留 NVS 和当前有效的开机图。改写 `0x8000` 的单份分区表时断电可能无法启动。
如无法继续且已进入原生 FEL，可在电脑网页端「工具 → 首次刷机」清空系统盘和 BMC 后重装。

bootloader 和应用的 RTC 保留配置必须一致，见
[恢复组件](bootloader_components/bmc_rescue/README.md)。

## 运行功耗与实验接口

运行态默认使用 `modem`：BLE 事件间 modem sleep，CPU 固定 160 MHz。
SPI/GDMA 的 APB 保持 80 MHz；BootROM 启动至收到有效 APP READY 期间锁定
CPU 160 MHz。UART 使用 XTAL 时钟，所有模式均禁用 light sleep，因为 APP
SPI 请求和 UART 字节没有提前唤醒握手。BLE 低功耗时钟使用主晶振，不依赖外部 32 kHz。

可通过 BLE 或 HTTP 控制接口进行同一固件的功耗 A/B：

```sh
uv run --project tools python tools/bmc_ble.py --address <BLE地址> pm performance
uv run --project tools python tools/bmc_ble.py --address <BLE地址> pm modem
uv run --project tools python tools/bmc_ble.py --address <BLE地址> pm balanced
uv run --project tools python tools/bmc_ble.py --address <BLE地址> pm-status
```

`performance` 为 CPU 160 MHz、BLE modem sleep 关闭；`modem` 仅开启 BLE
modem sleep；`balanced` 再允许 CPU 空闲降频。模式不写入 NVS，重启恢复
`modem`。`pm-status` 中 `cpu_mhz` 是处理查询当时的频率，不是空闲占比。
每次切换后等稳定再用独立电池端仪表测量，固件配置本身不代表节电实测。

无 BLE 连接时默认按热点状态调整可连接广播。开启热点后的前 30 秒使用 30–60 ms，
随后切到 250–500 ms；热点期间已有 BLE 连接断开时，重新提供 30 秒快广播以便重连。
热点关闭后持续使用 30–60 ms。
`ble-adv fast` 和 `ble-adv slow` 分别锁定快、慢间隔，下一次开始广播时生效，
跨热点启停保留。`ble-adv auto` 恢复自动调整，重启后也进入自动模式。
`ble-adv-status` 的 `policy` 表示自动或手动，`mode` 表示目标间隔。
实际和目标间隔均以微秒报告，连接期间实际广播间隔为零。

## 测试

```sh
uv run --project tools python -m unittest discover -s tests -p 'test_*.py'
python3 bootloader_components/bmc_rescue/tests/test_rescue.py
```

主机测试中的 BLE/HTTP/寄存器模拟不替代实板验证。可选的 FEL/uopbridge 恢复
下载需要另行提供 uopbridge，并通过工具的 `--uopbridge` 指定路径。

## Buildroot 集成与提交顺序

本仓库、`rhodesepass/tp_fw` 与 `rhodesepass/buildroot-next` 是独立仓库。
Buildroot 的 `epass-bmc-firmware` 使用独立的 ESP-IDF 6.0.2 环境。
先验证固件并推送到 `master`，再将完整提交号写入 Buildroot 的
`package/epass-bmc-firmware/epass-bmc-firmware.mk`。协议改动还要同步 OTA 客户端。

在已配置的 Buildroot 目录中可按配方锁定的版本构建，跳过本地源码覆盖。

```sh
make -j16 BR2_PACKAGE_OVERRIDE_FILE= epass-bmc-firmware
```

核对 `output/images/esp/manifest.json` 中的 `source_revision` 和 `srgnboot_sha256`，
确认固件提交与内嵌首级均符合预期。
首次部署深睡功能仍须升级配套 bootloader，单独应用 OTA 不会完成此步骤。
