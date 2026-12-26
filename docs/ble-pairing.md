# ePass Next BLE 配对与统一齿轮救援协议 v1

> **状态**：协议规范 v1（已实现）。工作区 `docs/connections.md`、`docs/hardware-and-firmware.md`、`docs/flashing.md`、`docs/references/README.md` 与 `epass_bmc/README.md` 已同步更新。
>
> 文中出现的 `001122334455`、`EPASS-4455`、`AAECAwQFBgcICQoLDA0ODw`、`0102030405060708` 等标识与凭据均仅作测试示例，不对应任何实机。

---

## 1. 概述与设计原则

ESP32-C3 BMC 终结单连接 BLE GATT 服务（`6e400001-b5a3-f393-e0a9-e50e24dcca9e`），对外提供 D1s 控制台串口、Wi-Fi 配网与会话令牌下发、设备控制、文件传输、菜单设置及固件 OTA。在展会等多人密集环境中，BLE 链路必须具备双向身份认证、全通道加密与防骚扰机制。

本协议采用 **GATT 应用层配对 + 逐包 AEAD 加密**，不依赖操作系统蓝牙栈的 BLE SMP 系统级绑定：

1. **避免系统绑定失步死锁**：开发刷机清空 C3 NVS 或设备端清除绑定后，iOS `CoreBluetooth` 无法由应用代码移除系统蓝牙缓存的 LTK，必须由用户手动进入系统设置「忽略此设备」；Android 各厂商 ROM 亦常吞后台系统配对弹窗。应用层绑定由 C3 与客户端各自管理，不触碰系统蓝牙配对表。
2. **扫码一步完成配对**：系统 BLE SMP 无法由普通 App 或浏览器注入扫码得到的 OOB 密钥；应用层配对直接扩展 [组合二维码协议](epass-pairing-qr.md) 的 `https://epnext.iccmc.cc/pair` 载荷，扫码后全程无系统弹窗。
3. **四端原生密码原语、零额外密码库依赖**：统一采用 **ECDH P-256（未压缩 X9.62 65 字节公钥 `0x04 || X[32] || Y[32]`）+ HKDF-SHA256 + HMAC-SHA256 + AES-128-GCM（16 字节标准认证标签）**。
   - **ESP32-C3 BMC**：ESP-IDF MbedTLS（硬件 AES/SHA 加速，`SECP256R1` 与 `AES-GCM` 已启用）。
   - **浏览器离线控制台（`epass_bmc/web/`）**：原生 `window.crypto.subtle`。
   - **手机管理器（`mobile_app`）**：Android JCA / Conscrypt 与 iOS `CryptoKit`（注：`CryptoKit` 的 `AES.GCM` 仅支持 16 字节标准标签，因此全链路统一使用 16 字节标签）。
   - **主机工具（`epntool` / `epass_bmc/tools/`）**：Python `cryptography`，无需注册 Linux BlueZ D-Bus Agent。

---

## 2. 设备标识、自定义名称与 BLE 广播格式

### 2.1 设备标识与自定义名称

- **稳定设备标识 `id`**：取 ESP32-C3 蓝牙 MAC（`ESP_MAC_BT`）的 12 位小写十六进制字符串（示例：`001122334455`），与 `device-info` 及 Wi-Fi `/v1/pair` 的 `pair_identity` 保持一致。客户端解析二维码 `id` 字段时，若遇历史 `ep-` 前缀可剥离后比较。
- **用户自定义名称 `alias`**：
  - 存储于 C3 NVS 命名空间 `"ble_cfg"` 的键 `"alias"`，合法 UTF-8 字符串，禁止 ASCII 控制字符（`0x00..0x1F`、`0x7F`），首尾裁剪空白后长度 `0..32` 字节（空串表示未设置；示例 `"莫斯提马的通行证"` 占 24 字节）。
  - 存于 C3 NVS 可确保 D1s 尚未启动或处于齿轮救援态时，BLE 扫描列表与 `HELLO` 依然能展示用户命名的通行证。
  - 已认证的 BLE `control` 通道与 D1s SPI `op 4` 均支持读写 `alias`；板端「恢复出厂」联动清空 `alias`。
  - 为支持 UTF-8 设备名，`ble_debug.c` 控制特征的字符校验由“仅允许 ASCII `0x20..0x7e`”调整为“合法 UTF-8 且不含 ASCII 控制字符（`0x00..0x1F`、`0x7F`）”。

### 2.2 管理广播包与扫描响应包（各 ≤ 31 字节）

管理连接使用独立的静态随机地址。把 `ESP_MAC_BT` 的 6 字节按原顺序做 SHA-256，前 6 字节作为 NimBLE 小端地址，将第 6 字节的最高两位置 1。主机按服务 UUID 发现管理设备，使用 `HELLO` 返回的设备 ID 查找应用绑定。公共地址留给投屏键鼠，避免操作系统在普通管理连接中复用键盘服务缓存。

- **Advertising Data（主广播包，固定 29 字节）**：

| 顺序 | AD 类型 | 长度 | 内容 |
| --- | --- | --- | --- |
| 1 | `0x01` Flags | 3 B | `0x02 0x01 0x06`（LE General Discoverable, BR/EDR Unsupported） |
| 2 | `0x07` Complete 128-bit Service UUIDs | 18 B | `6e400001-b5a3-f393-e0a9-e50e24dcca9e`（兼容全部现有 UUID 扫描过滤） |
| 3 | `0xFF` Manufacturer Specific Data | 8 B | `[0x07, 0xFF, 0xA5, 0xE9, 0x01, flags, id_hi, id_lo]` |

Manufacturer Specific Data 载荷定义：
- `magic`（2 B，小端）：`0xE9A5`（字节序 `0xA5 0xE9`）
- `ver`（1 B）：`0x01`
- `flags`（1 B）：
  - `bit 0`（`0x01`）：`PAIRABLE` — 常规配对窗口已开启
  - `bit 1`（`0x02`）：`RESCUE` — 当前处于统一齿轮救援态
  - `bit 2`（`0x04`）：`APP_READY` — D1s Linux 已完成 `APP READY` 握手
  - `bit 3`（`0x08`）：`HAS_ALIAS` — 已配置用户自定义名称
  - `bit 4..7`：保留，固定置 `0`
- `id_hi, id_lo`（2 B）：`ESP_MAC_BT` 末 2 字节（示例 `0x44 0x55` 对应 `4455`），供扫码客户端在建链前精准匹配目标设备。

- **Scan Response Data（扫描响应包，≤ 31 字节）**：
  - 未设置 `alias`：`0x09`（Complete Local Name）设为 `"EPASS-<末4位大写HEX>"`（如 `"EPASS-4455"`，10 字节）。
  - 已设置 `alias`：
    - 若 `alias` 字节数 `≤ 29`：使用 `0x09`（Complete Local Name）完整放入 UTF-8 字节；
    - 若 `alias` 字节数 `> 29`：在 `≤ 29` 的最大完整 UTF-8 码点边界安全截断，使用 `0x08`（Shortened Local Name），严禁截出残缺多字节序列；完整名称由建链后的 `HELLO` 返回。

### 2.3 防骚扰与广播间隔策略

- **日常静默**：默认 `PAIRABLE = 0`、`RESCUE = 0`。此时仅接受已配对设备执行 `RESUME` 会话恢复，拒绝一切 `PAIR` 请求，绝不打断 D1s 主屏播放。
- **快广播提升**：当 `PAIRABLE = 1` 或 `RESCUE = 1` 时，自动切换为 30–60 ms 快速广播；窗口结束后恢复既有 `ble-adv auto|fast|slow|off` 策略。

### 2.4 投屏键鼠

同一时刻只允许一条 BLE 连接。管理地址不公布 HID UUID，GATT 中隐藏整个 HID 服务。切换时只更新实例 0，实例 1 仍供擦身使用。键鼠地址的广播只列出 `0x1812`，名称为 `EPASS-<末4位HEX> HID`，连接后仍有加密管理通道。以下命令均通过认证后的控制特征发送。

1. Android 发出第一帧后发送 `display-hid prepare`。仅当前热点所有者拥有受管视频流时返回 `switch`，否则返回 `idle`。管理器主动断开，C3 在 1.2 秒后仍见原连接时也会请求断开。
2. C3 以公共地址开放键鼠。手机在 12 秒内用原绑定恢复认证，发送 `display-hid on`。C3 检查绑定 ID、热点和活动流的所有者，将二者移交给新连接，返回 `pair`。此时开始系统配对，最长等待 45 秒。
3. 手机配对完成后轮询 `display-hid status`，确认 `secure=1 mouse=1 keyboard=1 enabled=1`。之后每 5 秒查询一次，15 秒未续期即断开。流结束也会触发断开。
4. 主动退出时发送 `display-hid off`。C3 负责断开系统可能继续持有的连接，恢复管理广播。手机重连原管理地址并用同一绑定恢复认证，在 20 秒内用 `display-hid restore` 接回原热点，按租约释放。已关闭或易主的热点不会被重启或接管。

---

## 3. GATT 服务分级与 ATT 错误码约定

主服务 UUID 为 `6e400001-b5a3-f393-e0a9-e50e24dcca9e`，特征 UUID 模板为 `6e4000XX-b5a3-f393-e0a9-e50e24dcca9e`：

| 编号 `chr_id` | 特征名 | 属性 | 访问级别与载荷封装 |
| --- | --- | --- | --- |
| `0x0a` | `auth`（新增） | `READ \| WRITE \| NOTIFY` | **唯一未认证可访问特征**；承载明文 `HELLO` JSON 及二进制握手帧 |
| `0x02` | `rx` | `WRITE` | 必须已认证 + AEAD 封装（APP UART 写入） |
| `0x03` | `tx` | `NOTIFY` | 必须已认证 + AEAD 封装（APP UART 输出） |
| `0x04` | `control` | `READ \| WRITE` | 必须已认证 + AEAD 封装（BMC 控制命令与回复） |
| `0x05` | `log` | `NOTIFY` | 必须已认证 + AEAD 封装（BMC 日志流） |
| `0x06` | `upload` | `WRITE` | 必须已认证 + AEAD 封装（OTA 块写入） |
| `0x07` | `ota_status` | `READ` | 必须已认证 + AEAD 封装（OTA 状态读取） |
| `0x08` | `file_request` | `WRITE` | 必须已认证 + AEAD 封装（BLE 文件与设置请求） |
| `0x09` | `file_reply` | `READ \| WRITE` | 必须已认证 + AEAD 封装（BLE 文件与设置回复与游标） |

未认证期间，即使客户端已订阅 `0x03`（`tx`）或 `0x05`（`log`）的 CCCD，C3 也不推送任何通知。

### 自定义应用层 ATT 错误码（关键约束）

- `0x80`（`EPASS_ATT_ERR_AUTH_REQUIRED`）：未完成会话认证即访问 `0x02..0x09`。
- `0x81`（`EPASS_ATT_ERR_AEAD_FAILED`）：已认证连接上的 AEAD 认证标签校验失败、包长非法或序号重放/跳号非法。
- **禁止返回标准 `0x05`（`BLE_ATT_ERR_INSUFFICIENT_AUTHEN`）或 `0x0F`（`INSUFFICIENT_ENC`）**：iOS、Android、Windows 与 BlueZ 蓝牙栈会拦截这两个标准 ATT 错误并自动发起系统级 BLE SMP 配对弹窗，破坏本协议的无系统绑定设计。

### MTU 要求

- 握手（`RESUME` / `PAIR`）与数据面要求协商后 `ATT_MTU >= 128`（目标 `247`，单包属性载荷上限 `PAYLOAD_MAX = 244` 字节）。
- 仅空闲状态的 `HELLO` 读取兼容默认 `ATT_MTU = 23`（经 GATT Long Read 分片）。

---

## 4. `auth` 特征（`0x0a`）握手协议

所有多字节整数字段（除 `MODE_NC` 计算 6 位码时显式指明 `u32_be` 外）均采用小端序。每次 `0x0a` 写操作处理完毕后，C3 将回复写入 `0x0a` 读缓冲；若客户端已订阅 `0x0a` CCCD，同时以 Notify 推送同一回复。

### 4.1 `HELLO`（未认证公开信息）

客户端在未处于握手中间态时直接 `READ 0x0a`，或发送 `[0x01, 0x01]` 复位未完成的握手状态并刷新读缓冲，C3 返回 UTF-8 JSON（≤ 160 字节）：

```json
{"v":1,"id":"001122334455","model":"ArkEPassNext R0.6","name":"莫斯提马的通行证","platform":"srgncity","pairable":false,"rescue":false,"app_ready":true}
```

- `name` 为 `alias` 完整 UTF-8 字符串，未设置时为空串 `""`。
- 未认证阶段严禁暴露电量、充电状态、BMC/APP 日志、固件内部状态、文件目录或 Wi-Fi 会话信息。

### 4.2 快速重连：`RESUME`（1.5 RTT + 临时 ECDH 前向保密）

绑定以 8 字节随机 `bond_id` 索引，**不依赖手机端定时轮换的 BLE 随机私有地址（RPA）**。

1. **`C -> S` `OP_RESUME_INIT (0x10)`（91 B）**：
   `[op=0x10 (1B)] [ver=0x01 (1B)] [bond_id (8B)] [N_C (16B)] [PK_C (65B)]`
2. **`S -> C` `OP_RESUME_ACK (0x11)`（103 B）**：
   - C3 校验 `PK_C` 为合法 P-256 点并按 `bond_id` 查 NVS 绑定表取得 `LTK[32]`；未命中返回 `[0x7F, ERR_UNKNOWN_BOND (0x04)]`（客户端据此提示重新配对）。
   - C3 生成临时 P-256 密钥对 `(SK_S, PK_S)`、16 字节随机数 `N_S` 与 4 字节连接盐 `conn_salt`，计算共享秘密 `Z = ECDH(SK_S, PK_C)`（32 字节 X 坐标）。
   - 密钥派生：
     - `PRK = HKDF-Extract(salt = N_C || N_S, ikm = Z || LTK)`
     - `OKM = HKDF-Expand(PRK, info = "epass-ble-resume-v1" || id_bytes[6] || bond_id[8] || PK_C[65] || PK_S[65] || conn_salt[4], len = 64)`
     - `k_c2s = OKM[0..15]`（16 B，C→S 会话密钥）
     - `k_s2c = OKM[16..31]`（16 B，S→C 会话密钥）
     - `k_conf = OKM[32..63]`（32 B，握手确认密钥）
     - `tag_s = HMAC-SHA256(k_conf, "S2C" || N_C || N_S)[0..15]`（16 B）
   - 回复：`[op=0x11 (1B)] [status=0x00 (1B)] [conn_salt (4B)] [N_S (16B)] [PK_S (65B)] [tag_s (16B)]`
3. **`C -> S` `OP_RESUME_FIN (0x12)`（17 B）**：
   - 客户端校验 `PK_S` 合法性并派生 `OKM`，常量时间校验 `tag_s`（确认对端确实持有该 `id` 对应的 `LTK`，防伪造同名设备钓鱼）。
   - 计算 `tag_c = HMAC-SHA256(k_conf, "C2S" || N_C || N_S)[0..15]`，发送 `[op=0x12 (1B)] [tag_c (16B)]`。
4. **`S -> C` `OP_AUTH_OK (0x13)`（2 B）**：
   - C3 常量时间校验 `tag_c`，立即清零 `Z`、`SK_S`、`k_conf`，将当前 `connection_serial` 标记为已认证并清零各特征收发序号，推进该槽位内存 `lru_gen`，返回 `[0x13, 0x00]`。

> **前向保密**：由于每次重连都将全新的临时 ECDH 共享秘密 `Z` 与 `LTK` 共同输入 HKDF，即便设备日后丢失并被读取 C3 未加密的 NVS 分区，历史 BLE 抓包仍无法解密。

### 4.3 首次配对：`PAIR`（三路径统一状态机）

三种配对模式共用同一套「承诺-揭示（Commit-Reveal）+ ECDH」流程：

| 模式 | `mode` 值 | 前置窗口 | 认证因子 | 典型场景 |
| --- | --- | --- | --- | --- |
| 扫码配对 | `0x01` (`MODE_QR`) | `pairable == true` | 128-bit 光学 `ticket` | 手机管理器主路径，扫一次码免确认 |
| 6 位数字比对 | `0x02` (`MODE_NC`) | `pairable == true` | 双向 6 位比对码 + 板端侧键确认 | `epntool pair`、Web 控制台、未扫码直连 |
| 齿轮救援按键 | `0x03` (`MODE_RESCUE`) | `rescue_mode == true` | 15 秒内机身短按 1 次电源键 | 无系统 UI 时救援配对 |

`MODE_QR` 复用 [组合二维码协议](epass-pairing-qr.md) URL 语法，新增 `mode=ble`：

```text
https://epnext.iccmc.cc/pair#v=1&mode=ble&id=001122334455&ticket=AAECAwQFBgcICQoLDA0ODw
```

其中 `ticket` 为 C3 生成的 128-bit 随机值（22 字符无 `=` 填充 Base64url，解码后恰好 16 字节），有效期 120 秒、单次兑换；退出配对页、重新开窗或 C3 重启均使其立即失效。

#### 握手步骤

1. **`C -> S` `OP_PAIR_INIT (0x20)`（70..93 B）**：
   `[op=0x20 (1B)] [ver=0x01 (1B)] [mode (1B)] [PK_C (65B)] [client_name_len (1B, 1..24)] [client_name (UTF-8, 1..24B)]`
   - C3 核验对应窗口已开启（否则返回 `ERR_PAIRING_CLOSED` 或 `ERR_RESCUE_INACTIVE`）且 `PK_C` 合法，生成 `(SK_S, PK_S)` 与 `N_S[16]`，先计算承诺：
     `C_S = SHA256("epass-ble-commit-v1" || PK_S[65] || PK_C[65] || N_S[16])`（32 B）。
2. **`S -> C` `OP_PAIR_COMMIT (0x21)`（99 B）**：
   `[op=0x21 (1B)] [mode (1B)] [PK_S (65B)] [C_S (32B)]`
   - C3 在看到 `N_C` 之前已通过 `C_S` 锁定 `N_S`。
3. **`C -> S` `OP_PAIR_NONCE (0x22)`（17 B）**：
   `[op=0x22 (1B)] [N_C (16B)]`
4. **`S -> C` `OP_PAIR_REVEAL (0x23)`（17 B）**：
   `[op=0x23 (1B)] [N_S (16B)]`
   - 客户端校验 `SHA256("epass-ble-commit-v1" || PK_S || PK_C || N_S) == C_S`，不匹配则立即中止。
   - 若为 `MODE_NC`，双方独立计算 6 位十进制比对码（格式 `%06u`）：
     `V = u32_be(SHA256("epass-ble-nc-v1" || id_bytes[6] || PK_C[65] || PK_S[65] || N_C[16] || N_S[16])[0..3]) % 1000000`。
     由于 `C_S` 事前锁定 `N_S`，主动中间人单次在线猜中 `V` 的概率仅 $10^{-6}$，且被动抓包者无法离线穷举。
5. **密钥派生与异步确认：`OP_PAIR_CONFIRM (0x24)` / `OP_PAIR_STATUS (0x25)`**：
   - 定义 `auth_secret`：`MODE_QR` 下为 16 字节解码后的 `ticket`；`MODE_NC` 与 `MODE_RESCUE` 下为空（0 字节）。
   - 双方计算 `Z = ECDH(SK, PK_peer)` 并派生 100 字节密钥材料：
     - `PRK = HKDF-Extract(salt = N_C || N_S, ikm = Z || auth_secret)`
     - `OKM = HKDF-Expand(PRK, info = "epass-ble-pair-v1" || mode[1] || id_bytes[6] || PK_C[65] || PK_S[65], len = 100)`
     - `LTK = OKM[0..31]`（32 B 长期绑定密钥）
     - `k_c2s = OKM[32..47]`（16 B 当前连接密钥 C→S）
     - `k_s2c = OKM[48..63]`（16 B 当前连接密钥 S→C）
     - `k_conf = OKM[64..95]`（32 B 握手确认密钥）
     - `conn_salt = OKM[96..99]`（4 B 当前连接盐）
   - **`C -> S` `OP_PAIR_CONFIRM (0x24)`（25 B）**：
     `[op=0x24 (1B)] [prev_bond_id (8B, 无则全 0)] [tag_c (16B)]`
     其中 `tag_c = HMAC-SHA256(k_conf, "PAIR-C2S" || N_C || N_S)[0..15]`。若客户端曾与本机配对，传入旧 `prev_bond_id` 可原地更新对应槽位，避免挤占其他设备槽位。
   - **C3 非阻塞响应（避免 GATT 写请求阻塞触发客户端 13 s 超时）**：
     - 先校验 `tag_c`（`MODE_QR` 同时核验当前 `ticket` 有效且未兑换）；失败则累加失败计数并返回 `[0x7F, ERR_AUTH_FAILED (0x03)]`。
     - **`MODE_QR`**：无需板端人工点击，原子消费 `ticket`、随机生成 8 字节非全零 `bond_id`、落盘 NVS 绑定表、关闭 `pairable` 窗口、激活当前连接加密，立即返回 `[0x25, 0x00 (DONE), bond_id (8B), tag_s (16B)]`（26 B），其中 `tag_s = HMAC-SHA256(k_conf, "PAIR-S2C" || bond_id || N_C || N_S)[0..15]`。
     - **`MODE_NC`（30 秒内等 D1s 侧键确认）与 `MODE_RESCUE`（15 秒内等电源键短按）**：`OP_PAIR_CONFIRM` 立即成功返回 `[0x25, 0x01 (PENDING)]`（2 B）。待用户完成确认、拒绝或超时后，C3 更新 `0x0a` 读缓冲并推送 Notify（未订阅客户端每 250–300 ms 轮询 `READ 0x0a`）：
       - 确认通过：落盘 NVS、关闭常规窗口（救援模式保持在线直至退出/重启）、激活当前连接加密，返回 `[0x25, 0x00 (DONE), bond_id (8B), tag_s (16B)]`（26 B）；客户端校验 `tag_s` 后保存 `(id, bond_id, LTK)`。
       - 拒绝或超时：清零临时状态，返回 `[0x7F, ERR_USER_REJECTED (0x05)]` 或 `[0x7F, ERR_TIMEOUT (0x06)]`。

三种配对方式都在绑定写入并提交成功后才返回 `DONE`。打开 NVS、写入或提交失败时，C3 返回 `[0x7F, ERR_AUTH_FAILED (0x03)]`，结束本次握手，保留原内存槽位。客户端应保留原绑定，不能保存本次候选记录。常规配对窗口随之关闭，重试时在通行证上重新进入「设置 → 连接与设备 → 蓝牙与设备 → 配对新设备」。齿轮救援模式保持在线，可重新发起配对。

### 4.4 `auth` 错误码（`OP_ERROR = 0x7F`，2 B：`[0x7F, err_code]`）

| 错误码 | 名称 | 含义 |
| --- | --- | --- |
| `0x01` | `ERR_PAIRING_CLOSED` | 常规配对窗口未开启或已超时关闭 |
| `0x02` | `ERR_RESCUE_INACTIVE` | 当前未处于统一齿轮救援态 |
| `0x03` | `ERR_AUTH_FAILED` | `ticket` 无效、过期或已用，确认 MAC 校验失败，或绑定未能保存 |
| `0x04` | `ERR_UNKNOWN_BOND` | `bond_id` 不存在（已被解绑、LRU 淘汰或恢复出厂） |
| `0x05` | `ERR_USER_REJECTED` | 用户在板端拒绝了 6 位比对码配对 |
| `0x06` | `ERR_TIMEOUT` | 等待板端 UI 确认或电源键按下超时 |
| `0x07` | `ERR_RATE_LIMITED` | 触发连续失败退避限流 |
| `0x08` | `ERR_BAD_PACKET` | 操作码未知、状态顺序错、长度非法、MTU 不足或公钥点非法 |

---

## 5. 数据面 AEAD 加密封装（`0x02..0x09`）

认证完成后，除 `0x0a` 外的所有特征读写与通知均封装为统一 AEAD 帧：

```text
+-------------------+----------------------------+----------------------+
| seq: u32_le (4 B) | ciphertext (0..224 B / 492)| tag: AES-128-GCM 16B |
+-------------------+----------------------------+----------------------+
```

- **单包载荷预算**：固定开销 20 字节（4 B 序号 + 16 B 标签）。
  - 单次 GATT 写/通知上限 `PAYLOAD_MAX = 244` 字节 → 最大明文 **224 字节**（`rx`、`tx`、`log`、`upload`、`file_request`、`ota_status` 均按此分片）。
  - `file_reply`（`0x09`）：响应含 9 字节协议头，单次分片数据上限调整为 `min(215, mtu - 32)` 字节（当 `mtu = 247` 时，9 B 头 + 215 B 数据 + 20 B AEAD = 244 B，确保单次 `ATT_READ_REQ` 完整送达）。
  - `control`（`0x04`）：回复明文上限收紧为 **492 字节**，AEAD 封装后 `≤ 512` 字节，由标准 GATT Long Read（`ATT_READ_BLOB_REQ`）自动分片读取。
- **12 字节 Nonce 与 6 字节 AAD**：
  - `Nonce = [dir (1B)] [chr_id (1B)] [0x00, 0x00 (2B)] [conn_salt (4B)] [seq: u32_le (4B)]`
  - `AAD   = [dir (1B)] [chr_id (1B)] [seq: u32_le (4B)]`
  - 其中 `dir = 0x00` 表示 `C -> S`（使用 `k_c2s`），`dir = 0x01` 表示 `S -> C`（使用 `k_s2c`）；`chr_id` 取 `0x02..0x09`。将方向与特征号同时纳入 Nonce 与 AAD，阻断跨特征剪切重放和反射攻击。
- **每特征独立序号与防重放 / 丢包自愈**：
  - 每个特征独立维护 `c2s_seq[chr]` 与 `s2c_seq[chr]`（认证完成时归零，首包从 `1` 开始；禁止 `0`，达 `0xFFFFFFFF` 前主动断开重连，永不回绕），避免并发 Notify 与 Read 互相竞争序号。
  - **`C -> S`（`WRITE`）**：可靠有序 ATT 写入，要求严格连续 `seq == last_c2s_seq[chr] + 1`。
  - **`S -> C`（`NOTIFY` / `READ`）**：要求严格递增 `seq > last_s2c_seq[chr]`。
    - `tx`（`0x03`）与 `log`（`0x05`）在 NimBLE 缓冲满丢弃通知时，后续通知携带更大 `seq` 可直接解密自愈。
    - `control`（`0x04`）：C3 在每次响应文本变更（如进入 `"BUSY ..."`、完成写入 `"OK ..."` / `"ERROR ..."`）时递增 `s2c_seq[4]` 并预先封包缓存，保证 `ATT_READ_BLOB_REQ` 多次分片读到完全一致的密文。客户端轮询 `0x04` 期间，若连续读到同一 `"BUSY"` 状态，允许与上一帧 `(seq, tag)` 完全一致的幂等重读；一旦观测到更大的 `seq` 即推进 `last_s2c_seq[4]`，禁止回退或同序号替换内容。

---

## 6. NVS 8 槽位 LRU 绑定表与 Wi-Fi 联动

### 6.1 C3 NVS 存储布局

- 命名空间 `"ble_bonds"`，固定 8 个槽位键 `"b0"`..`"b7"`，每条固定 **72 字节**二进制结构体（总计 576 字节，占 `partitions.csv` 中 24 KiB NVS 不到 3%，依托 ESP-IDF NVS 内置条目 CRC32 校验）：

| 偏移 | 长度 | 字段 | 说明 |
| --- | --- | --- | --- |
| `0` | 1 B | `ver` | 格式版本，v1 为 `1` |
| `1` | 1 B | `flags` | 保留标志位（当前 `0`） |
| `2` | 1 B | `name_len` | `client_name` 有效字节数（`1..20`） |
| `3` | 1 B | `reserved` | 置 `0` |
| `4` | 4 B | `lru_gen` | 单调递增使用代数（用于 LRU 排序） |
| `8` | 4 B | `created_s` | 配对时的 Unix 秒（未校时为 `0`，仅作展示） |
| `12` | 8 B | `bond_id` | 随机非全零绑定标识 |
| `20` | 32 B | `ltk` | 长期绑定密钥 |
| `52` | 20 B | `client_name` | UTF-8 字符边界安全截断后的客户端名称 |

- **代数 LRU 与 Flash 磨损控制**：
  - 使用单调递增的 `lru_gen`（而非墙钟时间）决定淘汰顺序，避免设备未校时或改时间导致 LRU 错乱。
  - 写入新绑定时优先原地覆盖匹配 `prev_bond_id` 的槽位，其次选空槽，8 槽全满时淘汰 `lru_gen` 最小的槽位。
  - 日常 `RESUME` 在 RAM 递增该槽位的 `lru_gen`。与已保存代数相差至少 16 时尝试写回，进入深睡前也会刷新有差异的槽位。写回失败时保留代数差，运行期间可再次尝试。新配对和解绑各自立即更新存储。

### 6.2 与 Wi-Fi 管理会话的衔接

- 已通过 BLE 会话认证的客户端经加密 `control`（`0x04`）发送 `wifi-ap-owned` / `wifi-sta` / `wifi-status`，即可安全获取热点密码和 HTTP 管理 Bearer `token`，手机管理器素材批传与开机 Logo 写入继续保持免二次扫码的无感切换体验。
- 既有的 Wi-Fi 组合二维码 `/v1/pair`（`mode=ap|sta`，授权 `["info", "display"]`）继续独立服务于投屏等纯 Wi-Fi 入口，不受影响。

---

## 7. D1s ↔ C3 SPI 接口与板端 UI 交互

### 7.1 SPI `op 4` 控制命令扩展

在 `bmc_runtime.c` 的 SPI `op 4` 新增以下命令；Linux 内核补丁 `0054` 同步暴露 `/sys/class/power_supply/epass-bmc/ble_request`，板端用户态统一经 `epnbmc ble <cmd>`（由 `/run/epble.lock` 串行化）或 `epnbmc control` 调用：

| 命令 | 允许入口 | 作用与返回 |
| --- | --- | --- |
| `ble-pair-open` | 仅 SPI | 开启 120 s 常规配对窗口、签发 128-bit `ticket`，返回 JSON：`{"id","name","default_name","ticket","expires_in"}` |
| `ble-pair-status` | 仅 SPI | 查询窗口状态：`idle`、`waiting`、`confirm`（含 `session_id`、6 位 `code`、`client_name`）或 `paired`（含 `bond_id`、`client_name`） |
| `ble-pair-confirm <session_id> <1\|0>` | 仅 SPI | 确认或拒绝当前 `MODE_NC` 握手 |
| `ble-pair-close` | 仅 SPI | 立即关闭常规配对窗口并作废未兑换 `ticket` |
| `ble-bonds` | SPI / 已认证 BLE | 返回已配对设备列表 JSON（槽位、`bond_id`、`client_name`、`created_s`、是否当前连接） |
| `ble-unpair <bond_id\|all>` | SPI / 已认证 BLE | 解绑指定设备或清空全部 8 槽（若解绑当前连接，回复后主动断开） |
| `ble-name` | SPI / 已认证 BLE | 查询当前自定义名称 `alias` 与默认名 |
| `ble-name-set <UTF-8>` | SPI / 已认证 BLE | 设置自定义名称（空参数清除），立即刷新广播与 Scan Response |

数字比对确认后若保存失败，`ble-pair-confirm` 返回错误，`ble-pair-status` 回到 `idle`。固件内部错误为 `bond not saved`，SPI 调用方应检查命令是否成功，不能依赖错误文本透传。

单台解绑未能保存时，命令返回错误 `bond not removed`。批量解绑会继续尝试其他槽位，只有全部成功才返回 `{"unpaired":"all"}`。部分失败时返回错误和剩余数量，例如 `{"remaining":1}`。此时用 `ble-bonds` 核对保留的设备，再重试。若当前连接已成功解绑，即使其他槽位失败，仍会在回复后断开。

### 7.2 板端界面流程

- 主程序新增 **「设置 → 蓝牙与设备」** 页面：展示当前设备名、已配对设备列表（支持单台解绑与全部清除）及「配对新设备」入口。
- 仅在用户停留在「配对新设备」页面期间，D1s 每 250–500 ms 经 SPI 轮询一次 `ble-pair-status`；日常播放干员时零额外 SPI 开销。
- 「配对新设备」页默认渲染 `mode=ble` 组合二维码及当前设备名；收到 `confirm` 状态时切换显示大字 6 位比对码与 `client_name`，用户通过 CH32 侧键滑动并轻触「确认」或「拒绝」。
- 主程序 **「设置 → 恢复出厂」** 执行时同步调用 `ble-unpair all` 与 `ble-name-set`（清空自定义名）。

---

## 8. 有线与无线合二为一的「统一齿轮救援态」

系统只保留**一种**救援形态：**屏幕亮起黄色齿轮（`uopbridge`）+ C3 运行 BMC 救援态（BLE 在线并置位 `RESCUE | PAIRABLE`）**，不再区分有线齿轮救援与无线 BLE 救援。

### 8.1 硬件机制与状态转换

1. C3 通过 SPI0 向 D1s 提供内嵌的 `d1s-recovery-spl.bin`（在 D1s SRAM/DDR 中独立运行，不读写物理 SPI1 NAND）。D1s 初始化面板绘出黄色齿轮，枚举 USB 复合桥 `uopbridge`（`1a86:8010`，序列号 `D1S-C3-0001`），并拉低 `PG11`（`BMC_PIN_TO_APP_IRQ` → ESP `GPIO10`）。
2. C3 检测到 `BMC_PIN_TO_APP_IRQ` 拉低后，**不再写 `RTC_CNTL_FORCE_DOWNLOAD_BOOT` 软复位进 ESP ROM 下载模式**，而是：
   - 调用被动 FEL 预置（`spl_nand` 置 `serve_fel = true` 并停止缓存填充，**不拉低 `APP_RESET`**，保持 D1s 黄色齿轮画面与 USB 桥持续运行）；
   - C3 自身进入 `rescue_mode = true`，阻止自动深睡（除非触发闲置超时），并以快广播持续广播 `RESCUE | PAIRABLE` 标志。
3. **无屏故障回退**：若面板排线损坏或 DDR 异常导致 2.5 秒内未检测到 `BMC_PIN_TO_APP_IRQ` 拉低，C3 回退执行 `spl_nand_enter_fel()` 将 D1s 置入原生 FEL，但 C3 自身依然保持在 `rescue_mode = true`，有线 FEL 与无线 BLE 救援同时可用。

### 8.2 进入条件

满足以下任一条件即进入统一齿轮救援态：

1. **手动长按电源键 5 秒**：在关机态或启动未就绪（`!lifecycle.armed`）期间持续按住电源键满 5 秒（若 Linux 内核已 `armed = 1` 但主界面卡死，首次长按 5 秒先强制断电关机，再次长按 5 秒即亮齿轮进入救援）。
2. **未完成 OTA 恢复**：开机检测到 `app_ota_pending() == true`（上次无线/BLE OTA 中断挂起）。
3. **D1s 连续 3 次启动未达 `APP READY`**：
   - 将 `bootloader_components/bmc_rescue/hooks.c` 的恢复计数拆分为两层：
     - **C3 应用自身崩溃 3 次**（尚未完成 BMC 初始化即重启）：仍由 C3 bootloader 触发 `enter_rom_rescue()` 进入 C3 ROM 下载作为最终硬件兜底；
     - **C3 固件正常但 D1s 连续 3 次未达 `APP READY`**：由 BMC 应用自动进入统一齿轮救援态，保持黄色齿轮界面与 BLE 在线。
4. **控制命令触发**：已认证控制通道或 SPI 发送 `rescue-bridge`。

### 8.3 有线与无线并行就绪

- **插 USB 线走有线刷写（`epntool flash`，兼容现有主机流程）**：
  - **刷系统（`opensbi/boot/rootfs`）**：主机识别齿轮桥 `1a86:8010`，发送 USB 控制请求 `0x52`（`request_rescue_fel`）使 `uopbridge` 通过看门狗复位 D1s；因 C3 已被动预置 `serve_fel = true`，D1s BootROM 直接从 SPI0 读到 `fel_spl_image` 进入原生 FEL（`1f3a:efe8`）执行 DFU。只写系统时 srgnboot 直接经 UART3 发送 `EPASS-DFU-DONE`。组合更新先发送 `EPASS-DFU-NEXT` 恢复下一次正常启动，再跳到预装的 M 模式桥。外设完成回读后由主机通过桥请求重启。
  - **刷外设（CH32 / C3 / 开机 Logo）**：CH32 直接走齿轮桥 SWIO；刷 C3 应用、bootloader 或 Logo 沿用既有 `flash_esp.py --connect-mode default-reset`，由 `uopbridge` 通过 R0.5 硬件引脚 `PE12`/`PE13`（CDC RTS/DTR → ESP `EN`/`BOOT`）在 `esptool` 连入时按需将 C3 拉入硬件 ROM 下载模式。
- **走无线 BLE / Wi-Fi 救援（`epntool` / 手机管理器 / Web 控制台）**：
  - **已配对设备**：直接 `RESUME` 连入，可执行 `epntool ota-ble`、`epntool ota-wifi --ap`（此时 `MAINSYS` 供电已打开，C3 Wi-Fi 直接可用）、`info` 或 `boot`。
  - **未配对设备**：齿轮画面本身即明确视觉状态。主机执行 `epntool pair` 识别到 `rescue = true` 后自动发起 `MODE_RESCUE`，用户在 **15 秒内短按 1 次电源键**（按下持续 `40..1500 ms` 后松开）确认物理在场，完成配对并写入 8 槽 LRU 绑定表，随后即可直接进行无线 OTA 或调试。

### 8.4 退出与电源保护

- 进入齿轮救援并松开触发按键后，**再次长按电源键（`≥ 2 s`）**，C3 退出 `rescue_mode`、切断 D1s 供电并进入 Deep Sleep（无需依赖 8–12 s 的 BQ25601 `QON` 硬断电）。
- 纯电池供电且无活跃 BLE 连接、无正在进行的 OTA 与 USB 维护活动满 **10 分钟**，C3 自动切断 D1s 供电并进入 Deep Sleep，防止齿轮亮屏耗尽电池。

### 8.5 齿轮救援画面信息与 `BI01` 原因注入

为让用户与开发者在进入黄色齿轮画面时一眼确认硬件身份、触发原因及恢复入口，齿轮救援首级复用 `srgnboot` 的 `BI01` 启动信息槽与 5×7 位图字模（当前 `d1s-recovery-spl.bin` 仅约 19 KiB，相对 120 KiB SRAM 预算余量充足）：

1. **BMC → 齿轮首级 `BI01` 注入（零额外通信握手）**：
   - 在 `uopbridge/recovery/start.S` 的 eGON 偏移 `0x78` 预留与 `srgnboot` 同构的 `"BI01" + uint32_t(768)` 及 `0x80..0x380` 零填充槽位。
   - `spl_nand.c` 加载 `recovery` 镜像时复用 `BI01`，在原有 `bootinfo_text`（`platform`、`model`、`bmc_ble_mac`、`bmc_sta_mac`、`bmc_version`、`bmc_idf_version`）之后追加本次救援上下文，并修正第 0 页的 eGON 32 位累加校验和。
     - `rescue_reason`：`power_key`（长按电源键 5 秒手动进入）\| `ota_pending`（上次固件更新未完成）\| `boot_failed`（D1s 连续 3 次启动未达 `APP READY`）\| `command`（控制命令请求进入）
     - `boot_attempts`：当前累计未达 `APP READY` 的启动次数
     - `ble_id`：12 位小写十六进制设备标识（示例 `001122334455`）
     - `ble_default_name`：ASCII 回退广播名（示例 `EPASS-4455`）
     - `ble_has_alias`：`0` 或 `1`（标识是否已启用用户自定义名，便于仅含 ASCII 字模时提示扫描列表可能显示用户的自定义名称）
2. **屏幕三段式排版（`720×1280` RGB565 帧缓冲）**：
   - 将 `srgnboot/boot_logo.c` 中 470 字节的 5×7 ASCII 位图字模下沉至共享目录 `srgnboot/boot-common/`，供 `srgnboot` 与 `uopbridge/recovery/gear.c` 共用，无需外部字体文件或构建期图像库依赖。
   - **顶部硬件与身份区（仿 `srgnboot` BIOS 风格）**：
     - 品牌头：`ePASS next (r<rev>)` 与 `RHODES megatrends` / `uopbridge rescue`。
     - D1s 本机寄存器直读：`chip`（型号与芯片 ID）、`ddr`（`recovery_dram_init()` 实测容量，如 `DDR2 64 MiB`）、`SoC efuse`（128-bit SID 十六进制）。**刻意不探测物理 SPI1 NAND**，确保 NAND 芯片或总线异常时绝不阻塞救援点屏。
     - BMC 注入信息：`bmc` 版本、`ble` 标识（`EPASS-4455`、`id`、`bmc_ble_mac`；`ble_has_alias=1` 时附带自定义名已启用提示）、`usb` 桥标识（`1a86:8010`、`D1S-C3-0001`）。
   - **中部图标区**：居中绘制标志性黄色齿轮图标（适当留出上下排版边距，与文字互不遮挡）。
   - **底部原因与恢复指引区**：
     - 高亮显示本次 `rescue_reason` 及 `boot_attempts` 计数。
     - 屏幕文字采用纯英文仿 BIOS 风格（共用 `srgnboot/boot-common/epass_font5x7.h` 5×7 ASCII 字模），提示有线与无线两种恢复方式及按键操作：通过 USB 连接电脑运行 `epntool flash`，或使用手机管理器 / `epntool` 经蓝牙无线恢复；首次无线救援配对按提示短按 1 次电源键确认，长按电源键 2 秒关机。

---

## 9. 客户端规范、限流保护与实施范围

### 9.1 `epntool` 统一主机入口

主机端所有 BLE 配对与凭证管理统一收敛至 `epntool pair`：

```sh
epntool pair                          # 扫描并配对（自动按 HELLO 的 rescue 标志走按键确认或 6 位比对码）
epntool pair --mac <BLE地址>          # 指定设备配对
epntool pair --qr "<二维码URL或ticket>" # 使用板端组合码直接免确认配对
epntool pair --name "莫斯提马的通行证" # 设置当前已配对设备的自定义名称
epntool pair --list                   # 查看本机已保存的绑定列表
epntool pair --forget <id|all>        # 删除本机保存的绑定记录
```

- **本机凭证存储**：统一保存于 `$XDG_CONFIG_HOME/epass/ble-bonds.json`（默认 `~/.config/epass/ble-bonds.json`，权限 `0600`），按 `device_id` 与最近 BLE 地址索引 `bond_id`、`ltk` 及 `name`。
- **共享会话层**：`epntool` 的既有 BLE 命令（`info`、`monitor`、`ota-ble`、`flash`、`boot`、`reset`、`fel`、`wifi`、`sync-time`）与 `epass_bmc/tools/` 共用同一 Python 加密会话模块。连接后自动查本地凭证完成 `RESUME` 与 AEAD 透明加解密；未配对或 `ERR_UNKNOWN_BOND` 时明确提示运行 `epntool pair`。

### 9.2 手机管理器与离线网页控制台

- **Android / iOS 手机管理器（`mobile_app`）**：
  - 统一扫码解析器新增 `mode=ble`，按广播 `id_hi/id_lo` 与 `HELLO.id` 定位设备，经 `MODE_QR` 免确认完成配对；从设备列表点击未配对设备时按 `HELLO` 状态走 `MODE_NC` 或 `MODE_RESCUE`。
  - `bond_id` 与 `ltk` 存入系统安全存储（Android Keystore 加密存储 / iOS Keychain）。
- **离线网页控制台（`epass_bmc/web/index.html`、`ota.html`）**：
  - 使用浏览器原生 `window.crypto.subtle` 完成 ECDH P-256、HKDF-SHA256、HMAC-SHA256 与 AES-128-GCM；首次连接走 `MODE_NC`（网页显示 6 位码，板端确认）或 `MODE_RESCUE`，凭据保存于当前 origin 的浏览器存储中，后续自动 `RESUME`。

### 9.3 限流与断开清理

- 常规配对窗口内累计 **3 次**校验失败或用户拒绝后，立即关闭配对窗口并作废 `ticket`，需在板端重新开启。
- `RESUME` 连续失败 **5 次**后触发 2 秒响应退避（成功一次即清零计数），抑制暴力探测。
- 收到 `BLE_GAP_EVENT_DISCONNECT` 时立即用常量时间清零内存中的会话密钥、临时私钥及握手缓冲，复位 `authenticated = false` 与全部特征序号，并按既有逻辑回收 `wifi-ap-owned` 热点租约。

### 9.4 验收用例与涉及实施模块

**核心验收用例**：
1. **未认证隔离**：未配对客户端访问 `0x02..0x09` 均收到自定义 ATT 错误 `0x80`，Android/iOS/Windows/BlueZ 均不弹出系统蓝牙配对框；`HELLO` 仅返回身份、自定义名与窗口布尔值。
2. **扫码与数字比对**：板端开窗后，手机扫 `mode=ble` 二维码一步配对并自动切 Wi-Fi 传素材；`epntool pair` 与 Web 控制台通过 6 位比对码 + 板端侧键确认完成配对；窗口关闭时所有 `PAIR` 请求被拒且不打断主屏播放。
3. **自定义名与 8 槽 LRU**：设置 `"莫斯提马的通行证"` 后，D1s 正常态与齿轮救援态下扫描列表和 `HELLO` 均正确显示无乱码；连续配对第 9 台设备时自动淘汰最久未 `RESUME` 的槽位，被淘汰设备收到 `ERR_UNKNOWN_BOND`。
4. **重放与丢包自愈**：篡改密文或跨特征重放返回 `0x81`；高负载 `tx`/`log` 丢弃中间通知后，后续通知仍可正常解密。
5. **统一齿轮救援**：关机长按 5 秒点亮黄色齿轮后，核对屏幕顶部设备信息（chip/DDR/efuse/BMC/BLE/USB）与 4 种 `rescue_reason` 原因及恢复提示文案均正确显示；不重启设备直接插线运行 `epntool flash` 刷系统与外设均通过；不插线时已配对设备直接 `RESUME` 跑 `ota-wifi`，未配对设备用 `epntool pair` + 15 秒内短按一次电源键完成配对并救砖；再长按 2 秒可干净关机深睡。

**实施阶段涉及的模块与文档**：
- **BMC 固件（`epass_bmc/`）**：新增 BLE 会话/配对/NVS 绑定模块，改造 `ble_debug.c`、`bmc_debug.c`、`bmc_runtime.c`、`spl_nand.c`、`bootloader_components/bmc_rescue/hooks.c` 及主机单元测试。
- **救援首级与共享引导代码（`uopbridge/recovery/`、`srgnboot/boot-common/`）**：为 `d1s-recovery-spl.bin` 预留 `BI01` 槽位、下沉共享 5×7 字模并在 `gear.c` 绘制顶部硬件/身份信息、底部恢复原因与恢复指引。
- **D1s 用户态（`drm_app_neo/`、`buildroot-next/board/rhodesisland/epass-next/src/epnbmc.c`）**：新增「设置 → 蓝牙与设备」配对/管理页面，联动「恢复出厂」。
- **主机工具（`buildroot-next/package/epntool/`、`epass_bmc/tools/`）**：新增 `epntool pair` 与共享 BLE 加密会话层。
- **客户端（`epass_bmc/web/`、`mobile_app/`）**：接入 `0x0a` 握手、AEAD 封装与 `mode=ble` 二维码解析。
- **工作区手册（`docs/`）**：代码合入时同步更新 `docs/connections.md`、`docs/hardware-and-firmware.md`、`docs/flashing.md`、`docs/references/README.md` 与 `epass_bmc/README.md`。
