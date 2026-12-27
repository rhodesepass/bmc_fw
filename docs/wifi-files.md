# 运行期 Wi-Fi 文件原语

手机/电脑 HTTP → ESP32-C3 BMC → SPI0 运行期协议 → Linux `epnfiles` → 文件系统。
不进入 OTA，不复位 D1s。首版没有图形入口、目录白名单、文件权限策略或路径映射；
路径交给 Linux 解析，命令行示例使用绝对路径。保留现有 Wi-Fi 会话 Bearer token。BLE 和 Wi-Fi 原子上传使用同目录逻辑路径，Linux 负责映射到目标挂载点的专用暂存目录，详见[无线上传的协议路径与落盘路径](../../docs/connections.md#无线上传的协议路径与落盘路径)。

提供 `stat/read/write/list/mkdir/remove/rename/truncate`。读写按路径和 64 位偏移执行，
每次操作自行打开并关闭文件，不向客户端暴露长期句柄。文件读写仅接受普通文件，
防止 FIFO 等设备把唯一的文件服务线程卡住。`stat` 使用 lstat，返回链接本身的信息。

板端应用先调用 `epnetwork_acquire`，完成后调用 `epnetwork_release`。`epnetwork_http_get` 通过 `net-get`、`net-result` 和 `net-read` 使用 C3 的明文 HTTP 客户端，最多取 4096 字节正文，投屏期间返回忙。文件管理、OTA 和投屏使用独立的 HTTP 服务端。固件禁用企业 Wi-Fi 和 HTTPS 客户端，ESP-TLS 选择自定义接口且不注册 TLS 后端，保留 PSA 密码算法用于 BLE 认证、会话加密及 Wi-Fi。

[net-tcp 通道](../main/bmc_tcp.c) 使用本地 STA 或 AP 的会话，C3 绑定该接口当前的 IPv4 地址。专用管理热点不开放应用 TCP。普通应用通过 D1s 的 epnetworkd 控制连接，服务持有物理令牌。旧命令 `open` 保持单流互斥。新版命令保留 `net-tcp` 前缀。

| 参数 | 回复或行为 |
| --- | --- |
| `caps` | 协议版本、监听槽和活动流容量 |
| `dial <token> <port> <host>` | 异步建连，返回 `tcp <id>` |
| `listen <token> <request> <port>` | 异步绑定，返回 `tcp <id>`，随后用 status 确认 |
| `<id> accept <request>` | 非阻塞接入，返回 `peer <id> <ip> <port>` 或 `wait` |
| `<id> names` | 返回本地、远端的地址和端口 |
| `poll <id>/<mask> ...` | 一次查询最多五项。掩码位 0 为读或接入，位 1 为写，结果位 2、3、4 分别为结束、错误、失效 |
| `<id> status`、`send <hex>`、`pull <n>`、`close` | 连接状态、收发和释放。发送最多 84 字节，拉取最多 1920 字节 |

句柄和请求号均为八位十六进制数。监听与接入按请求号去重。SPI 的 pull 成功回复由 @、两字节小端长度和原始数据组成，内核转换成 data 文本。网络错误码用 Linux 数值传输。解析域名、建连、监听初始化和关闭由工作任务执行。网络代次改变或 30 秒没有访问时回收，批量轮询也算访问。副屏和升级占用时仍允许关闭对象。D1s 应用处理 TLS、证书校验和 HTTP 解析。

`net-session` 返回模式、就绪状态、标志和代次。标志 1、2、4、8 分别表示本地持有、手机借用、飞行模式和副屏或升级占用。手机发现 `wifi_share` 后通过加密 BLE 用 `wifi-use <token>` 和 `wifi-return` 借还本地会话。只有用户同意临时切网后才发 `wifi-ap-take <token>`，旧令牌不能抢占新网络。手机专用热点最多接入一台终端，本地热点最多两台。

## 文件管理的条件提交

新版管理器在 BLE 上以 EFS1 操作 20 排他创建暂存并绑定原目标，路径字段是临时逻辑路径，
附加数据是同目录目标路径，两个路径合计最多 1916 字节。成功回执在目标存在时携带原文件的
20 字节 stat，目标不存在时为空。操作 21 提交、22 取消，只带临时路径，不能再指定目标。
三个操作都使用零偏移。创建后可以切换 Wi-Fi 传输并从同一设备提交。

需要同时更新 BMC 的 BLE 白名单和 Linux 文件服务。旧设备拒绝条件提交时，管理器会停止上传。
旧版 7 和 6 不能用来提交或取消已绑定的上传任务。遇到目标变化，请刷新后重新确认。

## 构建与启用

在 `buildroot-next` 目录，不先 source host environment：

```sh
make epass-tools-rebuild
make epass-bmc-firmware-rebuild
make linux-rebuild
```

R0.5 的 Linux 设备树将 BMC SPI0 上限设为 32 MHz。板级补丁 `0041`、`0042` 和
BMC 中的 `bmc_files.c` 实现可变长帧和多帧传输。升级时配套安装 BMC、Linux、
文件服务和 mdev 规则。
R0.5 的完整大帧通道使用 `CONFIG_BMC_FAST_SPI_SLAVE=y`。保守从机后端的物理
事务容量仍为 2052 字节，超出该容量会返回大小错误。Linux 的控制和小帧用
24 MHz，大帧默认用 32 MHz、80 µs 片选间隔。驱动在 `file_burst_errors` 中
提供分频得到的实际速率和累计协议错误数。
已有构建目录需先将新增补丁应用到 `output/build/linux-7.1.6`，或执行
`make linux-dirclean` 重新解包。`linux-rebuild` 本身不会重新打补丁。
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

服务独占打开 `/dev/epass-bmc-files`，每次 read/write 处理完整的逻辑请求或回复。
每次回复后，前 32 次空轮询间隔为 80 µs，接下来 64 次间隔为 1 ms，覆盖无线块之间的等待。持续空闲时，轮询间隔恢复到 20 ms。
读写失败后重新打开设备。
配网也可沿用 BLE 的 `wifi-ap` / `wifi-sta`。

STA 等待连接或失败时，`epnbmc wifi-status` 会返回 `sta_phase` 和
`disconnect_reason`。前者记录本次连接最后到达的阶段。 `join` 表示尚未收到
`WIFI_EVENT_STA_CONNECTED`，`dhcp` 表示已连上 AP、正在等待 IP，
`online` 表示断开前已取得 IP。原因码 0 表示本次连接尚未收到断开事件；
其余值是 ESP-IDF 的原始 Wi-Fi 断开原因码。BMC 日志同时记录断开时驱动上报的 RSSI。

首次执行 `wifi-ap` 时，C3 在当地允许的 2.4 GHz 信道上扫描可见热点，再从
1、6、11 中选择一个 20 MHz 信道。热点使用 802.11g/n 自适应速率，连接端需要支持
802.11g 或 802.11n。选择信道依据是信号强度、相邻信道重叠和 HT40
副信道。扫描最多等待 900 ms，结果缓存 60 秒。扫描失败或没有可见热点时使用
信道 1。需要做同板对照时，可以经 BLE 发送 `wifi-ap 1`、`wifi-ap 6` 或
`wifi-ap 11`，随后断开 BLE，从 USB 读取热点凭证。Linux 端的 `epnbmc control wifi-ap`
使用自动选择。两种方式均可用 `epnbmc control wifi-stop` 关闭热点。

管理器经加密 BLE 发送 `wifi-ap-owned` 认领热点。设备信息中的
`capabilities.wifi_ap_channel` 为真时，命令可带一个十进制信道号 1～11，
例如 `wifi-ap-owned 11`。仅新建热点时应用该信道，省略时自动选择；复用热点时
保留已有会话。该参数不改变所有者认证、固定热点凭据和断连回收规则。

将 `BMC_MAC` 设为设备的蓝牙地址，在工作区根目录执行以下命令可指定信道 6。末尾省略 `6` 时自动选信道。工具等待 BMC 回复后断开 BLE。

```sh
uv run --project epass_bmc/tools python epass_bmc/tools/bmc_ble.py --address "$BMC_MAC" wifi-ap 6
```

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
- `op:u16`：1 stat，2 read，3 write，4 list，5 mkdir，6 remove，7 rename，8 truncate，9 devinfo，10 reload_assets，11 独占创建 0600 的普通文件。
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
和 statvfs；app 与 USB 一样使用固定 `/run/epass-packages/live/drm_app/app_720 version`（3 秒超时，输出限长）。
无法取得的文字为空，未挂载 SD 的容量为 `0`。编码超过 1916 字节返回 EMSGSIZE，
不会返回截断 JSON。rootfs/app 中的换行、引号、反斜杠使用 JSON 转义。
reload_assets 只以固定 argv 执行 `/usr/bin/epassctl prts reload_assets`，不接受
任意命令；3 秒超时返回 ETIMEDOUT。成功时 count=0，无回复数据。
重复 SPI 事务沿用已有缓存，不会重复触发刷新。

文件写入和 truncate 在成功回复前调用 fdatasync。rename/mkdir/remove 不保证
突然掉电后的目录项持久性，也没有整文件替换事务。HTTP 单请求只处理一个小块。

## 配网前素材容量预检

手机通过 BLE 控制命令 `material-capacity` 查询已启动的 Linux 文件服务。BMC 经现有 SPI 发出 EFS1 op 14；无需建立 Wi-Fi。已连接 Wi-Fi 的管理客户端可直接向 `/v1/files` 发送相同操作。两种请求均使用路径 `/`，offset、count 为零，没有额外负载。

op 15 是 `epass-operators` 的整包管理操作，路径为 `/`、offset 为零，count 等于 JSON 请求字节数，成功返回 JSON。prepare 分配数据暂存路径，分块写文件后 commit 做整包 SHA-256 校验；end 或租约到期后原子发布成功条目。op 16 是关机操作，仅接受 `/poweroff`，零 offset 与 count；Linux 服务先向 SPI 控制器交付应答，再请求 BusyBox init 正常关机。stdio 测试后端拒绝关机。

成功时返回 UTF-8 JSON，例如 `{"nand":{"availableBytes":409600,"blockBytes":4096},"sd":null}`。可用字节取目标文件系统的 `f_bavail × f_frsize`。SD 挂载时 `sd` 包含同样的两项，未挂载时为 `null`。查询失败、设备尚未就绪、磁盘只读及查询期间移除 SD 分别返回错误；可用空间确实耗尽时返回数值零。安装前可再次查询，预检结果不会预留磁盘空间。

## 无线副屏启动

管理器在 Wi-Fi 就绪后通过已认证的 BLE 控制通道发送 `display-start`。已有流会话时直接回复 `ready`。否则 C3 发送 EFS1 op 18，路径固定为 `/`，offset 和 count 为零，无数据。Linux 的 `epnfiles` 检查接收器可执行后调用 `epassctl app exit 6`，成功回复空数据。stdio 后端拒绝此操作。管理器通过 `display-status` 查询 `idle` 或 `ready`，以 D1s 的 `stream-open` 会话为准。收到启动应答只表示主程序已接受退出请求。

## 共享 Web 接入

`/v1/capabilities` 同时声明 `devinfo:true`、`reload_assets:true`。这只表示
BMC 协议支持，Linux 服务不可用时仍会报错，网页不得把它当作 Linux 在线证明。

BLE 控制特征新增只读语义命令 `device-info`，返回 `OK ` 加 JSON：
device_id（蓝牙 MAC）、model、platform、bmc_version、capabilities。
capabilities 包括 wifi/files/devinfo/reload_assets。platform 固定为 `srgncity`。model 由刷写时写入的 NVS `bootinfo/model` 提供，默认值为 `ArkEPassNext`。Linux 实时版本与存储信息使用 EFS1 op9。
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

R0.5 的 BLE 文件读取会在同一蓝牙连接中保留回复缓冲，手机启动热点后还要为
Wi-Fi 收发、TCP 和 HTTP 留出连续内存。关闭 `CONFIG_ESP_WIFI_RX_IRAM_OPT` 和
`CONFIG_LWIP_IRAM_OPTIMIZATION`，让更多片上 RAM 可供堆分配。5 个静态接收缓冲
配合 4 帧 RX BA 窗口，TCP 接收窗口为 2880 字节，接收邮箱容纳 8 项。保持 TX A-MPDU 关闭。
调整这些参数时应在蓝牙连接期间先读取软件
清单，再经热点提交一份 .eppk 软件包，同时检查 Wi-Fi 状态的 `heap_free`、`heap_largest`
和 `file_io`。仅验证热点能完成 DHCP 无法覆盖 HTTP 请求所需的内存。

`POST /v1/files/batch` 一次处理 1..16 个同类型 read 或 write 原语，`/v1/capabilities` 返回
`files_batch:16`。请求 body 为小端 `u16 帧数`、对应数量的 `u16 帧长度`，
然后依次拼接原语请求帧。总长度必须与 Content-Length 一致。R0.5 固件另外公布
当前可用的 `files_burst_size`。HTTP 服务优先在 RTC RAM 保留 7560 字节工作区，
支持 7168 字节逻辑帧，批量写入总长最多 114722 字节。RTC RAM 空间不足时使用
4424 字节工作区，并公布 4032 字节帧长。CLI 和网页在首次批量传输时读取能力值。
每个读块的有效数据最多为帧长减 32，写块还须扣除 UTF-8 路径字节数。每次逻辑写入都完成 `fdatasync` 才回复。

read 每批最多 16 块，请求总长限制为 4096 字节。大块回复复用上述工作区，
每个逻辑块发送一个 HTTP chunk。服务端先收完整批请求，同路径长列表在 1024 字节
暂存区内保存一份路径和各帧独立的请求头。暂存区装不下且请求列表与回复争用同一工作区时，
再申请一份列表副本，分配失败返回 HTTP 503。以下是单帧可容纳的短块路径。
不超过两块时使用最多 3900 字节的固定回复，更大的批次直接借用 SPI 模块的
单帧回复缓冲，每帧发送一个 HTTP chunk，不再额外分配一份 HTTP 回复窗口。
SPI 回复缓冲预留 384 字节头部和 8 字节尾部，供长度记录、CORS 与 HTTP 分块 framing 使用。
发送完成后才释放借用权；期间拒绝新文件事务，取消或 APP 重启也不会覆盖已借出的数据。
`httpd_send` 将分块头和数据一起发送并处理短写；最后一帧附上终止分块。
这减少了约 4 KiB 的峰值占用，也避免逐字段发送小 TCP 包。套接字默认启用 Nagle，
合并 SDK 对 CORS 等响应头的多次小 write；IDF 的 single-pbuf 发送路径会为每个
独立段预留 MSS 缓冲，关闭 Nagle 容易在响应头较多时耗尽可用内存。
批流发送遇到 socket 超时，从已发送字节之后继续。连续约 20 秒无进展、会话失效或
套接字发生其他错误时，释放缓冲并结束连接。
write 批次先顺序接收并执行所有写入，汇总最多 544 字节的 ACK 后一次回复，
避免在大请求尚未接收完时反复发送小 ACK 导致 lwIP 发送队列阻塞。
大块传输和多于两块的小帧读取使用 HTTP chunked。小帧写入和至多两块的小帧读取
使用 Content-Length。解码后的 body 均为连续的 `u16 帧长度 + 原语回复帧`。
记录边界不依赖 TCP 包或 HTTP chunk 边界，客户端逐帧核对请求编号、偏移、字节数和 errno。
批量执行时通道失败使用零长度记录标识结果未知。客户端不自动重发。

遇到文件系统 errno 时停止执行后续帧；已执行的操作不会撤销。write 会读走后续数据再回复，
read 出错或请求断流时关闭连接，不把尚未读取的数据误当作下一次 HTTP 请求。
每个 write 的 fdatasync 语义不变。
客户端 put/get 每批最多传 16 块；长路径会按请求长度限制自动缩小读取批次。

ESP32-C3 的 lwIP 默认 TCP 发送缓冲为 2880 字节（2 × 1440 字节 MSS）。
限制每个连接排队等待确认的数据量，为 BLE 与 Wi-Fi 并行工作时的收发缓冲留出内存。
单个批次可以跨多次 TCP 发送。若调整此值，需在保持 BLE 连接时连续下载大文件，
同时核对文件哈希和传输前后的 `file_io` 计数。客户端的重试可能掩盖发送超时。

USB 的 `epnbmc wifi-status` 返回 `file_io`。数组依次为累计失败次数、最近阶段、
返回码、socket errno 和剩余字节数。阶段 `reserve`、`mem`、`recv`、`send`、
`spi`、`session`、`op` 分别对应工作区预留、请求列表分配、网络接收、
网络发送、设备传输、会话失效和批次操作类型。关闭 Wi-Fi 后仍可查询本次诊断。
文件、无线直收测速、控制、OTA 通道和素材请求收到 socket 超时时从当前正文位置继续。
连续约 20 秒没有新字节才结束接收，期间会话失效则退出。已经提交的文件写入不会重做。
测速、控制、OTA 通道和素材正文失败在 `file_io` 中分别标为 `bench_rx`、`ctrl_rx`、
`ota_rx` 和 `asset_rx`。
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

Linux 发送 16 字节探测帧。四个小端 u32 字段为 `0x32465342`、boot epoch、0
和前三个字段的 CRC32。C3 在本次片选结束后挂上待处理请求。Linux 从探测回复
取得长度，再给足时钟取回完整请求。完整请求的 MOSI 方向仍发探测帧，余部填零。

完整帧的四个小端 u32 为 magic、boot epoch、事务编号、载荷字节数。请求和回复
分别用 `0x32465342` 和 `0x32525342`。载荷由重复的事务编号和 EFS1 文件帧
组成，尾部补零到 4 字节对齐，再附 4 字节 IEEE CRC32，覆盖头部、载荷及填充。
最长线上帧为 1972 字节。控制、引导和 OTA 沿用各自的帧格式。

板内的 12 KiB 逻辑传输复用该探测入口。单独的请求或回复由最多 4 个数据片选周期传完。
每片有 20 字节小端头（类型、boot epoch、事务编号、逻辑总长、分片偏移）、
最多 4032 字节数据、字对齐填充和 CRC32。D1s 拉取请求时，在 MOSI 同时给出
下一片的偏移。D1s 发送多片回复时，在 MISO 同时核对前一片的累计接收量。
ESP 的两个 DMA 发送缓冲交替使用。中断按偏移接收并记录每片的 CRC。收齐后，
调用任务在中断外复算全部 CRC，成功才交付数据。校验失败时在同一事务和原
10 秒截止时间内重取缓存回复。整笔事务
只传一次路径和文件偏移。帧丢失后 Linux 重新探测并按事务编号重发缓存结果。

BMC 从双 DMA 缓冲发布请求。收到文件回复后，在 SPI 回调中验证 CRC、epoch、
短帧的事务编号、长度及保留区，再复制回复并通知 HTTP 任务。两个缓冲避免取消或重试时
改写 DMA 仍在发送的帧。APP READY、OTA/关机/FEL 的准入状态由运行态任务更新。
内核直接轮询请求，并用单次 SPI 传输提交文件结果，不再等待独立控制 ACK。
内核写入成功仅代表已提交传输，BMC 校验并接收后才完成 HTTP 请求。
回复丢失或 CRC 错误时，同一请求会再次被取到，epnfiles 通过结果缓存重新提交。

以下 op 6/7 是初版控制 RPC。补丁 0030 曾将文件服务切到定长 BSF1，0041 将它替换为上述可变长通道。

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

在 Linux 设备上以 root 启动板内测速。先等待 `boot_ready` 为 1，并确认
`epnfiles` 正在运行。BMC 独占创建 0600 的 512 KiB tmpfs 文件，预填后循环写
60 秒，再读 60 秒，按覆盖代次和偏移逐字校验并删除文件。协议支持最大 12288 字节的
EFS1 帧。测速时连续块使用 12096 字节，恰好填满三个 4032 字节的 SPI 分片。
每个满块从文件读取 12064 字节，写入 12032 字节（扣除 32 字节头和 32 字节路径）。
文件末尾和最后一次覆盖的代次边界可以使用短块。两个方向各有 60 个
整秒桶，按文件块完成时刻记录有效字节。每桶至少 1,000,000 字节即为持续
8 Mbit/s。读写各自的滚动 CRC32 覆盖该方向确认的所有字节。

```sh
cd /sys/class/power_supply/epass-bmc
echo file-bench > bmc_control
# 完成后读取，查询本身也会占用控制 SPI。
cat file_bench_status
cat file_bench_write_samples file_bench_read_samples
```

可用 `echo file-bench-cancel > bmc_control` 提前结束。状态中的最长间隔按相邻
文件块的完成时刻计算，包含 Linux 文件服务、SPI 和调度时间。开头的文件准备和
最后的清理分别在计时区间外。Wi-Fi 端到端的文件测速另用下面的实板检查。

实板检查默认在 `/tmp` 下新建随机目录。使用 `--remote` 时须指定尚不存在的目录。
检查成功、出错或按 Ctrl+C 中断时，工具都会逐项清理本次样本，再尝试删除目录。
清理失败会列出未能确认删除的路径，并保留原始错误。连接恢复后可按提示核对残留。
加 `--keep` 可保留样本供 USB 核验，中断时也保留。

```sh
python3 epass_bmc/tools/check_wifi_files_board.py --url http://192.168.4.1 --direct 4 --sizes 0 17 65537 1048576
```

`--direct N` 在文件测试前经同一 HTTP 连接向 `/v1/benchmark` 发送 N 份独立的
128 KiB 随机数据，校验 C3 返回的长度和 CRC32，逐次输出 Mbit/s。该阶段不经过
SPI 和 Linux。文件速率以 KiB/s 计，换算成 Mbit/s 需乘 0.008192。
对照不同固件时固定客户端位置、信道和蓝牙扫描状态，分开记录客户端持续扫描及停止扫描的结果。

```sh
python3 -m unittest discover -s epass_bmc/tests -p 'test_*.py'
```

主机测试运行真实 C 文件服务（`--stdio` 是长度前缀的测试传输接口），
检查分块读写、中文路径、空文件、覆盖短文件、目录分页、64 位稀疏文件、
错误帧不写入、errno，以及重复删除/重命名与 epoch 变化。
HTTP 客户端通过本机测试桥接到该 C 服务。另有实际 BMC HTTP handler 和
SPI runtime/mailbox 的模拟测试，覆盖整帧长度、超时、取消和旧 epoch 拒绝。
这些测试不替代真实 Wi-Fi、SPI 时序、功耗和吞吐验证。
## BLE 文件传输与菜单设置

Next BMC 的同一 GATT 服务额外提供 `0008`（写请求分片）及 `0009`（读回复、选择回复偏移）。基础数据仍为 EFS1 小端帧。BMC 放行 stat、read、list、devinfo、reload_assets、catalog、thumbnail、capacity（1/2/4/9/10/12/13/14）以及下面列出的受限写入与菜单设置请求。一个连接只有一个进行中的文件请求。NimBLE 主机线程负责短分片，独立工作队列等待 Linux 侧的 SPI 回复。

每次写 `0008` 的头为 `request_id:u32, total:u16, offset:u16`，随后为原始 EFS1 数据片段。总长 33–1948 B，offset 从零开始连续递增，ID 必须等于 EFS1 请求号。读 `0009` 的头为 `request_id:u32, total:u16, offset:u16, state:u8`，state 0 表示处理中，1 表示结果可读，2 表示转发失败。第一段自动从零偏移返回，后续用六字节 `request_id:u32, offset:u16` 写入 `0009` 后再读。单次 ATT 数据限于协商 MTU。断线清空游标、放弃在途回复；同一设备重连需发起新请求。

普通文件不超过 65536 B 时，Android 通过 BLE 使用目标同目录下的逻辑临时名 `.epass-upload-<1 至 16 位小写十六进制数>`。BLE 仅允许对该临时名称执行排他创建、分块写入、清理及改名（11/3/6/7），每次写入的结束位置不得超过 65536 B，目标文件名须在同一目录内。先分块回读核对，再改名发布。此外允许删除 `/dispimg/<非隐藏单层文件名>`（配合 `reload_assets` 刷新扩列图）以及忘记网络时删除固定路径 `/root/.epass/wifi.conf`。大文件继续走 Wi-Fi。

操作 5（`mkdir`）通过已认证的 BLE 文件通道在已有目录下新建一个文件夹，无需启动热点。请求只携带目标绝对路径，offset 和 count 均为 0，不带额外数据。路径不能是根目录，不能包含空路径段、纯空格路径段、`.`、`..`、反斜杠或 ASCII 控制字符。Linux 端不递归创建父目录，遇到同名文件或目录返回 `EEXIST`。

操作 19 的路径固定为 `/`，offset 为 0。空请求读取设置，写请求的两个字节为字段编号和值，count 等于载荷字节数。`epnfiles` 通过本地 IPC 23 与运行中的主界面通信。响应按字段编号依次返回 8 个字节，具体范围见 [IPC 设置接口](../../drm_app_neo/docs/ipc_reference.md#settings-子模块)。此操作不传递任意命令。

擦身通信的管理命令使用加密控制特征。`ble-pass-status` 返回总开关 `enabled`、用户是否已确认提醒 `confirmed` 和是否已有名片 `configured`。首次打开总开关时，客户端显示提醒，用户接受后发送 `ble-pass-enable on confirm`。之后用 `ble-pass-enable off` 或 `ble-pass-enable on`。BMC 在 NVS 中保留开关和确认状态，`ble-pass-reset` 恢复为未确认且关闭，`ble-pass-clear` 仅清空名册。只有总开关开启且有名片时才允许收发。

`ble-pass-status` 的射频字段来自最近一次轮询。目标档位 `rf_target` 为 `L1`、`L2`、`L3` 或 `off`。前两档同时开启广播和扫描，后两档均要求停止。布尔值 `rf_adv` 和 `rf_scan` 是操作后从 NimBLE 读回的广播和扫描活动状态。`rf_adv_err`、`rf_scan_err` 分别保存本轮错误码，成功为 0。操作返回成功但活动状态不符时报告 `BLE_HS_EAGAIN`。两侧均生效时，`rf` 等于目标档位。任何一侧失败时，`rf` 为 `partial`，客户端可用两个活动标志区分仍在广播或扫描的情形。固件按 200 毫秒的最小间隔重试未生效的一侧，恢复后清除对应错误。

`ble-pass-mode auto|awake` 只改广播策略。`ble-pass-read <字节偏移>` 返回总长度、空格和至多 108 字节的 Base64 编码分片。写入按偏移发送 `ble-pass-put <偏移> b64:<分片>`，用 `ble-pass-commit <总长度>` 提交并回读核对。提交不改变总开关和策略。名册由 Linux 主界面从 BMC 同步，手机读取已有的 `/root/.epass/streetpass/inbox.jsonl`。

## 系统软件包管理

EFS1 的 op 17 在管理会话的 `/v1/files` 上使用。path 固定为 `/`，offset 为零，count 为请求 JSON 字节数，回复数据为操作结果 JSON。板端调用 `epass-packages manage`，命令包括 `catalog`、`prepare`、`plan`、`install`、`repair`、`remove`、`prefer` 和 `poll`。`prepare` 申请单个 `.eppk` 的暂存路径。手机对系统包和独立应用分别传递 `scope=system` 和 `scope=app`，提交请求沿用同一范围。文件上传和目录下载走已有分块操作。安装作业在 Linux 独立进程执行，更新服务导致断线时按原 job 查询。
