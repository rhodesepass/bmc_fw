# 运行期 Wi-Fi 文件原语

手机/电脑 HTTP → ESP32-C3 BMC → SPI0 运行期协议 → Linux `epnfiles` → 文件系统。
不进入 OTA，不复位 D1s。首版没有图形入口、目录白名单、文件权限策略或路径映射；
路径直接交给 Linux，命令行示例使用绝对路径。保留现有 Wi-Fi 会话 Bearer token。

提供 `stat/read/write/list/mkdir/remove/rename/truncate`。读写按路径和 64 位偏移执行，
每次操作自行打开并关闭文件，不向客户端暴露长期句柄。文件读写仅接受普通文件，
防止 FIFO 等设备把唯一的文件服务线程卡住。`stat` 使用 lstat，返回链接本身的信息。

## 构建与启用

在 `buildroot-next` 目录，不先 source host environment：

```sh
make epass-tools-rebuild
make epass-bmc-firmware-rebuild
make linux-rebuild
```

Linux 必须包含板级补丁 `0025`、`0027` 至 `0030`，BMC 必须包含 `bmc_files.c`
以及批量 HTTP handler。n0.4 Linux 设备树的 BMC SPI 频率现为 24 MHz。
`linux-rebuild` 不会给已解包的内核重新打新补丁；首次接入现有构建目录时，
先对 `output/build/linux-7.1.6` 应用尚未接入的 `0027` 至 `0030`，或使用
`make linux-dirclean` 后重新构建。
只执行这些 rebuild 不会重新打包可刷写的
boot/rootfs 镜像；按正常整包流程构建后再部署，不能直接刷旧的 `boot.itb`。

产物：`output/images/esp/epass_bmc.bin`、`output/images/Image`、
`output/target/usr/bin/epnfiles`。整包构建会把 `S98epnfiles` 加入系统启动流程。
临时部署时，安装服务后在设备运行：

```sh
/usr/bin/epnfiles >/tmp/epnfiles.log 2>&1 &
epnbmc control wifi-ap
epnbmc wifi-status
```

服务有单实例锁；持续轮询 `/sys/class/power_supply/epass-bmc/file_request`，
没有请求时休眠 20 ms，驱动不可用时休眠 100 ms。它不会主动打开无线。
配网也可沿用 BLE 的 `wifi-ap` / `wifi-sta`。

电脑连接返回的热点，用状态里的 URL 和 token：

```sh
export EPASS_WIFI_TOKEN='设备状态返回的token'
python3 epass_bmc/tools/wifi_files.py --url http://192.168.4.1 ls /tmp
python3 epass_bmc/tools/wifi_files.py --url http://192.168.4.1 mkdir /tmp/wifi-test
python3 epass_bmc/tools/wifi_files.py --url http://192.168.4.1 put ./test.bin /tmp/wifi-test/test.bin
python3 epass_bmc/tools/wifi_files.py --url http://192.168.4.1 stat /tmp/wifi-test/test.bin
python3 epass_bmc/tools/wifi_files.py --url http://192.168.4.1 get /tmp/wifi-test/test.bin ./received.bin
cmp ./test.bin ./received.bin
python3 epass_bmc/tools/wifi_files.py --url http://192.168.4.1 mv /tmp/wifi-test/test.bin /tmp/wifi-test/renamed.bin
python3 epass_bmc/tools/wifi_files.py --url http://192.168.4.1 truncate /tmp/wifi-test/renamed.bin 10
python3 epass_bmc/tools/wifi_files.py --url http://192.168.4.1 rm /tmp/wifi-test/renamed.bin
python3 epass_bmc/tools/wifi_files.py --url http://192.168.4.1 rm /tmp/wifi-test
```

`put` 会先截断远端文件；失败会留下已写入的部分。`get` 会覆盖本地目标。
客户端不自动重试请求，网络异常、HTTP 504 或重启后的操作结果可能未知。
需要上层自行查询状态，再决定是否重传。

## HTTP 协议

`POST /v1/files`，请求和回复均为二进制，最多 1948 字节。
鉴权沿用现有 HTTP API，`/v1/capabilities` 增加 `files:true`，表示 BMC 已实现
文件转发协议，不代表 Linux 服务已经运行。文件系统错误通过 HTTP 200 的
回复头 `status` 返回正的 Linux errno；HTTP 504 表示等待文件服务超时，结果未知。

32 字节小端头，对应 Python `struct.Struct('<IHHIIQII')`，字段依次为：

- `magic:u32`：`0x31534645`（EFS1）。
- `version:u16`：1。
- `op:u16`：1 stat，2 read，3 write，4 list，5 mkdir，6 remove，7 rename，8 truncate，9 devinfo，10 reload_assets。
- `request_id:u32`：客户端非零请求编号；回复原样返回。
- `status:u32`：请求必须为 0，回复为 errno 或 0。
- `offset:u64`：读写偏移、truncate 目标长度，或 list 已跳过的目录项数。
- `count:u32`：read/list 的最大回复数据量；write/rename 的请求数据长度。
- `path_length:u32`：请求路径字节数；回复为 0。

请求头后紧跟未带 NUL 的路径，然后是 write 数据或 rename 新路径。
首版只要求非空路径且不能含 NUL；不做目录归一化。其他操作不带额外请求数据。
read/list 的 count 范围为 1..1916；write 数据容量为 `1916 - path_length`。

成功回复：stat 数据为 `<QQI`，依次是文件大小、mtime 秒、st_mode；
read 返回原始文件内容；list 返回若干 `u16名字字节数 + 名字`，不包含 `.`、`..`。
这些操作的回复 count 等于数据字节数。write 回复 count 为实际写入量，
其他修改操作 count 为 0。read/write 回复 offset 指向本次操作后的位置；
list 回复 offset 为下一页游标，空数据表示结束。遍历过程中目录变动可能漏项或重复。

devinfo 和 reload_assets 必须使用路径 `/`，offset/count 均为 0，无请求数据，
不支持 batch。devinfo 回复为 UTF-8 JSON，所有值均为字符串；字段与 USB DEVINFO
同义：model/kernel/rootfs/app/panel/sd_mounted/nand_total_bytes/nand_free_bytes/
sd_total_bytes/sd_free_bytes。Linux 实时读取设备树、uname、os-release、mountinfo
和 statvfs；app 与 USB 一样使用固定 `/root/app_360 version`（3 秒超时，输出限长）。
无法取得的文字为空，未挂载 SD 的容量为 `0`。编码超过 1916 字节返回 EMSGSIZE，
不会返回截断 JSON。rootfs/app 中的换行、引号、反斜杠使用 JSON 转义。
reload_assets 只以固定 argv 执行 `/usr/bin/epassctl prts reload_assets`，不接受
任意命令；3 秒超时返回 ETIMEDOUT。成功时 count=0，无回复数据。
重复 SPI 事务沿用已有缓存，不会重复触发刷新。

文件写入和 truncate 在成功回复前调用 fdatasync。rename/mkdir/remove 不保证
突然掉电后的目录项持久性，也没有整文件替换事务。HTTP 单请求只处理一个小块。

## 共享 Web 接入

`/v1/capabilities` 同时声明 `devinfo:true`、`reload_assets:true`。这只表示
BMC 协议支持，Linux 服务不可用时仍会报错，网页不得把它当作 Linux 在线证明。

BLE 控制特征新增只读语义命令 `device-info`，返回 `OK ` 加 JSON：
device_id（蓝牙 MAC）、model、board、panel、bmc_version、capabilities。
capabilities 包括 wifi/files/devinfo/reload_assets。board/panel 来自构建配置
`CONFIG_BMC_BOARD_NAME`/`CONFIG_BMC_PANEL_NAME`，缺省为 `unknown`；BMC 尚未解析
板上 boardcfg，不猜测硬件版本或屏幕。Linux 实时版本与存储信息使用 EFS1 op9。
响应沿用控制特征读取，由 ATT long read 处理 MTU，不拆成多个控制命令。

HTTP 对 capabilities/files/files/batch 注册 OPTIONS。预检无需 Bearer；校验 Origin
及对应 GET/POST 方法后返回 204，允许 Authorization、Content-Type。实际请求仍需
Bearer，正常回复及错误回复均给可信 Origin 添加 CORS 头，手工 chunked 下载亦如此。
`CONFIG_BMC_WEB_ORIGINS` 是逗号分隔的精确 origin 白名单，默认：
`https://epm.iccmc.cc,http://localhost:3000,http://127.0.0.1:3000`。
不接受后缀匹配、通配 origin 或 `null`；无 Origin 的 CLI 保持原用法。
HTTPS 网站访问 HTTP 设备还需浏览器支持 Local Network Access 并获得用户授权，
CORS 本身不会绕过混合内容限制；不支持的浏览器继续使用 USB 或设备同源页面。

## 批量传输

`POST /v1/files/batch` 一次处理 1..16 个同类型 read 或 write 原语，`/v1/capabilities` 返回
`files_batch:16`。请求 body 为小端 `u16 帧数`、对应数量的 `u16 帧长度`，
然后依次拼接原语请求帧。总长度必须与 Content-Length 严格一致，最多 31202 字节。
服务端在执行第一帧前校验长度表。写入使用 1948 字节的接收缓冲；
读取先接收整批请求，回复按下述方式使用固定缓冲或借用 SPI 回复。

read 每批最多 16 块，请求总长限制为 4096 字节；先收完所有请求，再处理回复。
不超过两块时使用最多 3900 字节的固定回复；更大的批次直接借用 SPI 模块的
单帧回复缓冲，每帧发送一个 HTTP chunk，不再额外分配一份 HTTP 回复窗口。
SPI 回复缓冲预留 384 字节头部和 8 字节尾部，供长度记录、CORS 与 HTTP 分块 framing 使用。
发送完成后才释放借用权；期间拒绝新文件事务，取消或 APP 重启也不会覆盖已借出的数据。
`httpd_send` 将分块头和数据一起发送并处理短写；最后一帧附上终止分块。
这减少了约 4 KiB 的峰值占用，也避免逐字段发送小 TCP 包。套接字默认启用 Nagle，
合并 SDK 对 CORS 等响应头的多次小 write；IDF 的 single-pbuf 发送路径会为每个
独立段预留 MSS 缓冲，关闭 Nagle 容易在响应头较多时耗尽可用内存。
发送失败立即释放缓冲并结束连接，不继续执行本批后续文件操作。
write 批次先顺序接收并执行所有写入，汇总最多 544 字节的 ACK 后一次回复，
避免在大请求尚未接收完时反复发送小 ACK 导致 lwIP 发送队列阻塞。
write 和不超过两块的 read 回复使用 Content-Length，更大的 read 使用 chunked；
解码后的 body 均为连续的 `u16 帧长度 + 原语回复帧`。
记录边界不依赖 TCP 包或 HTTP chunk 边界，客户端逐帧核对请求编号、偏移、字节数和 errno。
批量执行时通道失败使用零长度记录标识结果未知。客户端不自动重发。

遇到文件系统 errno 时停止执行后续帧；已执行的操作不会撤销。write 会读走后续数据再回复，
read 出错或请求断流时关闭连接，不把尚未读取的数据误当作下一次 HTTP 请求。
每个 write 的 fdatasync 语义不变。
客户端 put/get 每批最多传 16 块；长路径会按请求长度限制自动缩小读取批次。
get 先查询大小，再按该大小发起偏移读取，
下载期间出现短读会报错。
客户端将 HTTP 请求头和 body 合并为一次 socket 发送，减少小请求的独立 TCP 包。

## SPI 时钟与等待优化

补丁 0029 给 D1 SPI0 独立匹配项，沿用驱动已有的 legacy divider 计算，避免继承
启动固件留下的分频。n0.4 Linux 已改为 24 MHz；运行期文件通道和 OTA
各自配置 SPI 时钟，修改其中一处不会自动修改另一处。
补丁 0028 仅缩短文件 op 6/7 的回复轮询等待，保留约 300 ms 上限，其他控制操作
沿用原重试次数。BMC 文件回复使用二值信号量通知等待者，不再按 20 ms 节拍检查结果。

## SPI 与故障语义

当前文件数据使用独立 `BSF1` 帧，不经过控制命令任务队列。帧仍为 2052 字节，
字段按小端 u32 排列：偏移 0 是 magic `0x31465342`，4 是版本 1，8 是事务编号，
12 是类型（1 轮询/请求，2 文件回复），16 是 boot epoch，20 是 payload 长度；
24..95 保留为零，96..2047 是 payload，2048 是 CRC32。payload 沿用
`u32 BMC 事务编号 + 文件协议帧`。主机轮询的事务编号和 payload 长度均为零。
没有待处理请求时返回现有空 SPI 帧。

BMC 从双 DMA 缓冲发布请求。收到文件回复后，在 SPI 回调中验证 CRC、epoch、
事务编号、长度及保留区，再复制回复并通知 HTTP 任务。两个缓冲避免取消或重试时
改写 DMA 仍在发送的帧。APP READY、OTA/关机/FEL 的准入状态由运行态任务更新。
内核直接轮询请求，并用单次 SPI 传输提交文件结果，不再等待独立控制 ACK。
内核写入成功仅代表已提交传输，BMC 校验并接收后才完成 HTTP 请求。
回复丢失或 CRC 错误时，同一请求会再次被取到，epnfiles 通过结果缓存重新提交。

以下 op 6/7 是初版控制 RPC 实现，生产文件服务已由补丁 0030 切换为上述通道。

沿用 2052 字节 BMC 运行帧，CRC 和 boot epoch 校验不变。
op 6 拉取请求，op 7 提交回复；只有 APP READY 且没有 OTA/关机/FEL 请求时可用。
payload 从偏移 96 开始，最多 1952 字节：BMC 事务编号 u32 + 文件协议帧。
op 6 回复偏移 44 的 u32 为 payload 长度，0 表示无请求。
op 7 请求偏移 20 的 u32 为 payload 长度，匹配当前事务才接受。

内核的二进制 sysfs 接口在上述 payload 前附加 u32 boot epoch，合计最多 1956 字节。
每次必须从 offset 0 读/写完整一帧。写回复时再次校验 epoch，防止 D1s/BMC 重启后
把旧结果发给新请求。BMC 最多保留一个在途事务，等待 10 秒；复位或无线会话结束会取消等待。
已经交给 Linux 的操作无法通过取消撤销，迟到回复会被拒绝。

epnfiles 缓存最后一笔事务的请求和结果，识别键是 boot epoch + BMC 事务编号。
SPI 重复拉取请求时只重新发结果，不重复执行删除/重命名。缓存只在当前进程内有效；
服务重启以及客户端重新发出一次 HTTP 请求都不具备跨请求的 exactly-once 保证。

## 验证

可重复运行实板检查，省略 --keep 会清理本次样本：

```sh
python3 epass_bmc/tools/check_wifi_files_board.py --url http://192.168.4.1
```

```sh
python3 -m unittest discover -s epass_bmc/tests -p 'test_*.py'
```

主机测试运行真实 C 文件服务（`--stdio` 是长度前缀的测试传输接口），
检查分块读写、中文路径、空文件、覆盖短文件、目录分页、64 位稀疏文件、
错误帧不写入、errno，以及重复删除/重命名与 epoch 变化。
HTTP 客户端通过本机测试桥接到该 C 服务。另有实际 BMC HTTP handler 和
SPI runtime/mailbox 的模拟测试，覆盖整帧长度、超时、取消和旧 epoch 拒绝。
这些测试不替代真实 Wi-Fi、SPI 时序、功耗和吞吐验证。
