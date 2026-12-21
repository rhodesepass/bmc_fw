# BMC 网页客户端

`index.html` 是内嵌终端库和许可证的离线 BLE 控制台；`ota.html` / `ota.js`
支持 BLE、Wi-Fi 固件更新。`ota.html` 和 `ota.js` 同时被 BMC 固件嵌入。

在仓库根目录启动本地服务：

```sh
python3 -m http.server 8877 --bind 127.0.0.1 --directory web
```

使用支持 Web Bluetooth 的浏览器打开 `http://127.0.0.1:8877/`，选择
`EPASS-BMC`。远程访问需要 HTTPS；设备仅允许一个 BLE 客户端连接。
控制台提供 APP 终端、BMC 日志、状态与启动控制；升级页支持系统、WCH 和
ESP 应用。ESP 更新需先暂存、再提交和重启；重启后重新配网查询运行版本。

多镜像更新在目标之间仍可中止。最后一个写入目标的 END 和持久化长度确认后，
页面立即禁用「中止更新」，包括只更新系统时再次核对 BMC 暂存的等待时间。
如果暂存异常或状态未知，页面停止提交并保持「启动已更新系统」不可用。使用设备内嵌页时，
更新 BMC 应用后重新加载页面。单独托管的升级页需同时更新 `ota.js`。

电池区显示采样电压、估算电量、预计续航、预计充满时间、充电阶段、充电电流设定与 TS 温度状态。展开后可查看估算放电电流、输入限流、充电电压、预充/终止电流、热调节和故障。预计续航按当前背光和活动负载估算至 0%，自动关机可能更早。
`charger-status` 已有固件即可使用；电压与电量需要包含 `power-status`
的 `bat_*` 字段的新 BMC 应用。旧固件会显示不支持，缺失或失效读数显示 `—`。

BQ25601 的电流字段是配置回读，不是实际充电电流。其寄存器没有实际电流
或摄氏温度读数；TS 状态仅解码 REG09 的 NTC_FAULT（正常、偏热、偏冷、
过冷、过热），是否代表电池温度还取决于电池热敏电阻接线。
`thermal` 是充电芯片的热调节，不能作为电池温度。
参见 [TI BQ25601 数据手册](https://www.ti.com/lit/ds/symlink/bq25601.pdf)
第 9.6 节寄存器表。

节能面板提供 `pm performance|modem|balanced` 和 `ble-adv auto|fast|slow`，
查询支持后才启用设置。自动模式随热点启停切换慢速和快速广播，手动模式在
下次广播时生效并保持到重启。已连接的 BLE 会话继续传输。
关机休眠区展示休眠阶段、阻止入睡原因、错误及唤醒位图。断开连接后全部
读数标为历史快照；新连接会清除前一设备的状态。

修改控制台源码后重新生成自包含页面：

```sh
python3 web/build_console.py
uv sync --project tools --group web
uv run --project tools --group web python tests/web_console_test.py
```

网页测试使用模拟 GATT，需要本地服务及 Chrome；输出位于 `build/web-test/`。
第三方终端库及其原始许可证保存在 `vendor/`。
