(() => {
  'use strict';
  const BleSec = globalThis.EpassBleSec;
  const uuid = BleSec.uuid;
  const enc = new TextEncoder();
  const $ = id => document.getElementById(id);
  const state = { device: null, chars: null, cipher: null, hello: null, cleanupAuth: null, epoch: 0, connected: false, connecting: false, queue: Promise.resolve(), busy: 0, recovery: null, expectedDisconnect: false, uartPending: 0 };
  const logLimit = 2 * 1024 * 1024;
  let refreshPending = false, traceReading = false;
  let unsupported = new Set();
  const availableSettings = new Set();
  let settingPending = false;
  const fieldsOf = reply => Object.fromEntries([...reply.matchAll(/([a-z_]+)=([^\s]+)/g)].map(match => [match[1], match[2]]));
  const num = (fields, key) => fields[key] !== undefined && Number.isFinite(Number(fields[key])) ? Number(fields[key]).toLocaleString('zh-CN') : '—';
  const bytesOf = (fields, key) => fields[key] !== undefined && Number.isFinite(Number(fields[key])) ? byteLabel(Number(fields[key])) : '—';
  const choice = (value, yes, no) => value === '1' ? yes : value === '0' ? no : '—';
  const quantity = (fields, key, unit, scale = 1) => fields[key] !== undefined && Number.isFinite(Number(fields[key])) ? `${(Number(fields[key]) / scale).toLocaleString('zh-CN', { maximumFractionDigits: 3 })} ${unit}` : '—';
  const named = (value, names) => value === undefined ? '—' : names[value] ?? `未知 (${value})`;
  const theme = { background: '#0c151d', foreground: '#d3e1e5', cursor: '#77d5c3', selectionBackground: '#31505e', black: '#15232c', red: '#f17b78', green: '#8bd5a6', yellow: '#e6bd76', blue: '#7fb2e5', magenta: '#c6a1d9', cyan: '#7cd6d1', white: '#e2e9ec', brightBlack: '#6d8390', brightRed: '#ffa19a', brightGreen: '#b4e9bd', brightYellow: '#f9d99c', brightBlue: '#a3cdf5', brightMagenta: '#dfbdec', brightCyan: '#acece3', brightWhite: '#ffffff' };
  const channels = {};
  const byteLabel = n => n < 1024 ? `${n} B` : n < 1048576 ? `${(n / 1024).toFixed(1)} KiB` : `${(n / 1048576).toFixed(2)} MiB`;

  function event(message, kind = 'info') {
    const li = document.createElement('li');
    const time = document.createElement('time');
    time.textContent = new Date().toLocaleTimeString('zh-CN', { hour12: false });
    const text = document.createElement('span');
    text.textContent = message;
    li.dataset.kind = kind;
    li.append(time, text);
    $('events').prepend(li);
    while ($('events').children.length > 60) $('events').lastElementChild.remove();
  }
  function notice(message, kind = 'info') {
    $('notice').textContent = message;
    $('notice').dataset.kind = kind;
    $('notice').dataset.level = kind === 'warn' ? 'warning' : kind;
    event(message, kind);
  }
  function report(error) {
    if (error.name === 'AbortError') return;
    let message = error.message || String(error);
    if (error.name === 'NotFoundError') message = '未选择设备，或未发现 EPASS-BMC。请确认蓝牙已打开，且手机未占用连接。';
    if (error.name === 'SecurityError') message = '浏览器拒绝了蓝牙访问。请使用 localhost 或 HTTPS，并允许 Web Bluetooth。';
    notice(message, 'error');
  }
  function updateControls() {
    $('connectBtn').disabled = state.connecting || state.connected || !navigator.bluetooth || !window.isSecureContext;
    $('disconnectBtn').disabled = !state.connected;
    document.querySelectorAll('[data-connected]').forEach(el => { el.disabled = !state.connected || state.expectedDisconnect; });
    document.querySelectorAll('[data-capability]').forEach(el => { el.disabled = !state.connected || state.expectedDisconnect || settingPending || !availableSettings.has(el.dataset.capability); });
    if (traceReading) $('readTraceBtn').disabled = true;
    for (const [name, channel] of Object.entries(channels)) {
      channel.term.options.disableStdin = name !== 'app' || !state.connected || state.expectedDisconnect;
      document.querySelectorAll(`[data-save="${name}"], [data-clear="${name}"]`).forEach(el => { el.disabled = channel.size === 0; });
    }
    document.body.dataset.connected = String(state.connected);
    $('connectionState').dataset.state = state.connected ? 'connected' : 'disconnected';
    $('connectionState').textContent = state.connecting ? '连接中' : state.connected ? '已连接' : '未连接';
  }
  function addChannel(name) {
    const term = new Terminal({ theme, fontFamily: '"JetBrains Mono", "Noto Sans Mono", "DejaVu Sans Mono", monospace', fontSize: 12, lineHeight: 1.3, cursorBlink: name === 'app', cursorInactiveStyle: 'outline', scrollback: 4000, convertEol: true, disableStdin: true, allowProposedApi: false, windowOptions: {} });
    const fit = new FitAddon.FitAddon();
    term.loadAddon(fit);
    term.open($(name + 'Terminal'));
    const channel = { term, fit, parts: [], size: 0, total: 0, trimmed: false, follow: true };
    channels[name] = channel;
    new ResizeObserver(() => requestAnimationFrame(() => { try { fit.fit(); } catch (_) {} })).observe($(name + 'Terminal'));
    if (name === 'app') term.onData(data => { if (state.connected && !state.expectedDisconnect) sendUart(data).catch(report); });
    requestAnimationFrame(() => fit.fit());
  }
  function append(name, value) {
    const channel = channels[name];
    const bytes = new Uint8Array(value.buffer, value.byteOffset, value.byteLength).slice();
    channel.parts.push(bytes);
    channel.size += bytes.length;
    channel.total += bytes.length;
    while (channel.size > logLimit) {
      const excess = channel.size - logLimit;
      const first = channel.parts[0];
      if (first.length <= excess) { channel.parts.shift(); channel.size -= first.length; }
      else { channel.parts[0] = first.slice(excess); channel.size -= excess; }
      if (!channel.trimmed) { channel.trimmed = true; event(`${name === 'app' ? 'APP' : 'BMC'} 本地日志超过 2 MiB，开始淘汰最早的数据。`, 'warn'); }
    }
    const top = channel.term.buffer.active.viewportY;
    channel.term.write(bytes, () => { if (channel.follow) channel.term.scrollToBottom(); else channel.term.scrollToLine(top); });
    $(name + 'Empty').hidden = true;
    $(name + 'Bytes').textContent = byteLabel(channel.total);
    document.querySelectorAll(`[data-save="${name}"], [data-clear="${name}"]`).forEach(el => { el.disabled = false; });
  }
  function clear(name) {
    const c = channels[name];
    c.term.clear(); c.parts = []; c.size = c.total = 0; c.trimmed = false;
    $(name + 'Bytes').textContent = '0 B';
    updateControls();
  }
  function save(name) {
    const blob = new Blob(channels[name].parts, { type: 'application/octet-stream' });
    const url = URL.createObjectURL(blob);
    const link = document.createElement('a');
    link.href = url; link.download = `${name === 'app' ? 'd1s' : 'bmc'}-${new Date().toISOString().replace(/[:.]/g, '-')}.log`;
    link.click(); setTimeout(() => URL.revokeObjectURL(url), 1000);
  }
  function exclusive(fn) {
    const epoch = state.epoch;
    const next = state.queue.catch(() => {}).then(async () => {
      if (!state.connected || epoch !== state.epoch) throw new DOMException('连接已结束', 'AbortError');
      state.busy++;
      try { return await fn(epoch); } finally { state.busy--; }
    });
    state.queue = next;
    return next;
  }
  const delay = ms => new Promise(resolve => setTimeout(resolve, ms));
  function assertEpoch(epoch) {
    if (!state.connected || epoch !== state.epoch) throw new DOMException('设备已断开', 'AbortError');
  }
  async function control(command, { quiet = false, recovery = false } = {}) {
    return exclusive(async epoch => {
      const chars = state.chars, cipher = state.cipher;
      await chars.control.writeValueWithResponse(await cipher.sealC2s(4, enc.encode(command)));
      const deadline = Date.now() + 7000;
      while (Date.now() < deadline) {
        assertEpoch(epoch);
        const plain = await cipher.openS2c(4, await chars.control.readValue(), true);
        const result = new TextDecoder().decode(plain);
        assertEpoch(epoch);
        if (result.startsWith('OK ')) {
          const reply = result.slice(3).trim();
          if (command === 'status') renderStatus(reply);
          else if (!quiet) event(`${command} · ${reply}`, 'success');
          return reply;
        }
        if (result.startsWith('ERROR ')) {
          const error = new Error(result.slice(6));
          error.unsupported = /unknown command/i.test(result);
          throw error;
        }
        if (!result.startsWith('BUSY ')) throw new Error(`无法识别控制回复：${result.slice(0, 180)}`);
        await delay(100);
      }
      throw new Error(`${command} 等待设备回复超时；请先刷新状态确认结果。`);
    }).catch(error => {
      if (recovery && state.expectedDisconnect && !state.connected) return '设备已断开，请按后续步骤验证下载模式。';
      throw error;
    });
  }
  function sendUart(text) {
    const bytes = enc.encode(text);
    if (state.uartPending + bytes.length > 65536) return Promise.reject(new Error('终端待发送数据超过 64 KiB，请等待发送完成。'));
    state.uartPending += bytes.length;
    return exclusive(async epoch => {
      const rx = state.chars.rx, cipher = state.cipher;
      // Plaintext 20 B + 20 B AEAD = 40 B wire frame, safe at MTU >= 128.
      for (let offset = 0; offset < bytes.length; offset += 20) {
        assertEpoch(epoch);
        await rx.writeValueWithResponse(await cipher.sealC2s(2, bytes.slice(offset, offset + 20)));
      }
    }).finally(() => { state.uartPending -= bytes.length; });
  }
  function renderStatus(reply) {
    const fields = fieldsOf(reply);
    const number = key => { const n = Number(fields[key]); return Number.isFinite(n) ? n.toLocaleString('zh-CN') : '—'; };
    $('modeValue').textContent = fields.mode ? fields.mode.toUpperCase() : '—';
    $('resetValue').textContent = fields.held === '1' ? '保持复位' : fields.held === '0' ? '已释放' : '—';
    $('resetValue').dataset.state = fields.held === '1' ? 'warn' : 'good';
    $('spiValue').textContent = fields.spi === 'ESP_OK' ? (fields.mode === 'fel' ? '静默' : '就绪') : fields.spi || '—';
    $('spiValue').dataset.state = fields.spi === 'ESP_OK' ? 'good' : 'warn';
    $('pagesValue').textContent = number('page');
    $('cacheValue').textContent = number('cache');
    $('unexpectedValue').textContent = number('unexpected');
    $('unexpectedValue').dataset.state = Number(fields.unexpected) > 0 ? 'warn' : 'good';
    $('uartCountValue').textContent = fields.uart ? byteLabel(Number(fields.uart)) : '—';
    $('droppedValue').textContent = `${number('lost')} / ${number('ble_drop')}`;
    $('cacheMissValue').textContent = number('cache_miss');
    $('queueValue').textContent = fields.queue || '—';
    $('queueValue').dataset.state = fields.queue === 'ESP_OK' ? 'good' : 'warn';
    $('heapValue').textContent = `${bytesOf(fields, 'heap_free')} / ${bytesOf(fields, 'heap_largest')}`;
    $('resetReasonValue').textContent = number('reset_reason');
    $('logCountValue').textContent = bytesOf(fields, 'log');
    $('updatedAt').textContent = `状态更新 ${new Date().toLocaleTimeString('zh-CN', { hour12: false })}`;
  }
  function renderPower(reply) {
    const f = fieldsOf(reply);
    $('powerStateValue').textContent = ({0: '恢复 / 等待 READY', 1: '运行中', 2: '关机中', 3: '已关机'})[f.state] || (f.state === undefined ? '—' : `未知 (${f.state})`);
    $('powerStateValue').dataset.state = f.state === '1' ? 'good' : 'warn';
    $('armedValue').textContent = choice(f.armed, '已授权', '未授权');
    $('mainsysValue').textContent = choice(f.mainsys, '开启', '关闭');
    $('epochValue').textContent = `${num(f, 'epoch')} / ${num(f, 'boot_attempts')}`;
    $('keyValue').textContent = `${num(f, 'key_gpio')} / ${num(f, 'key_level')}`;
    $('keyDetailValue').textContent = `${choice(f.key_stable, '按下', '松开')} / ${choice(f.key_released, '是', '否')} / ${num(f, 'key_edges')}`;
    const valid = f.bat_valid === '1' && Number(f.bat_age_ms) >= 0 && Number(f.bat_age_ms) < 6000 &&
      Number(f.bat_mv) >= 1800 && Number(f.bat_mv) <= 4700 && Number(f.bat_filt_mv) >= 1800 && Number(f.bat_filt_mv) <= 4700 &&
      Number(f.bat_soc) >= 0 && Number(f.bat_soc) <= 100;
    $('batteryVoltageValue').textContent = valid ? quantity(f, 'bat_filt_mv', 'V', 1000) : '—';
    $('batterySocValue').textContent = valid ? `${num(f, 'bat_soc')}%` : '—';
    const eta = Number(f.bat_ttf_s);
    const seconds = Number(f.bat_tte_s);
    const runtimeValid = valid && Number.isInteger(seconds) && seconds >= 0 && seconds <= 86400;
    $('runtimeValue').textContent = runtimeValid ? `约 ${Math.ceil(seconds / 60)} 分钟` : '—';
    $('estimatedMaValue').textContent = runtimeValid && Number(f.bat_est_ma) > 0
      ? quantity(f, 'bat_est_ma', 'mA') : '—';
    $('chargeEtaValue').textContent = valid && Number.isInteger(eta) && eta >= 0
      ? (eta === 0 ? '已充满' : `约 ${Math.ceil(eta / 60)} 分钟`) : '—';
    $('batteryRawValue').textContent = valid ? quantity(f, 'bat_mv', 'mV') : '—';
    $('batteryAgeValue').textContent = Number(f.bat_age_ms) >= 0 ? quantity(f, 'bat_age_ms', 's', 1000) : '—';
    $('batterySupport').textContent = f.bat_valid === undefined ? '此固件未提供电池读数，需更新 BMC 固件。' : valid ? '电池采样有效' : '电池采样无效或已过期';
    $('sleepPhaseValue').textContent = named(f.sleep, { awake: '运行中', charger_init: '初始化充电维护', charger: '核验充电配置', gpio: '隔离引脚', wake_config: '配置唤醒', wifi_stop: '关闭 Wi-Fi', ble_stop: '关闭 BLE', sleep: '准备深睡', bootloader_required: '需更新 bootloader' });
    $('sleepBlockValue').textContent = named(f.sleep_block, { none: '无', ota: '更新未完成', rescue: '救援模式', lifecycle_or_key: 'APP 未关机或按键未释放' });
    $('sleepErrorValue').textContent = num(f, 'sleep_error');
    $('wakeValue').textContent = `${f.wake ?? '—'} / ${f.wake_pins ?? '—'}`;
  }
  function chargerFault(value) {
    const n = Number(value);
    if (value === undefined || !Number.isInteger(n) || n < 0 || n > 255) return '—';
    const faults = [];
    if (n & 0x80) faults.push('看门狗超时');
    if (n & 0x40) faults.push('升压故障');
    if (n & 0x30) faults.push(['', '输入故障', '芯片过热关断', '充电超时'][(n >> 4) & 3]);
    if (n & 8) faults.push('电池过压');
    if (n & 7) faults.push(`TS ${named(String(n & 7), { 2: '偏热', 3: '偏冷', 5: '过冷', 6: '过热' })}`);
    return `${faults.join('、') || '无告警'} (0x${n.toString(16).padStart(2, '0')})`;
  }
  function renderCharger(reply) {
    const f = fieldsOf(reply);
    $('chargeStateValue').textContent = named(f.chg, { idle: '未充电', pre: '预充', fast: '快速充电', done: '充电完成' });
    $('chargeCurrentValue').textContent = quantity(f, 'charge_ma', 'mA');
    $('chargerInputValue').textContent = named(f.vbus, { none: '无外部输入', sdp: 'USB SDP', cdp: 'USB CDP', dcp: 'USB DCP', otg: 'OTG 输出', unk: '未识别' });
    const fault = Number(f.fault);
    const known = f.fault !== undefined && Number.isInteger(fault) && fault >= 0 && fault <= 255;
    $('ntcValue').textContent = known ? named(String(fault & 7), { 0: '未触发温度告警', 2: '偏热', 3: '偏冷', 5: '过冷', 6: '过热' }) : '—';
    $('ntcValue').dataset.state = !known || (fault & 7) ? 'warn' : 'good';
    $('chargerVerifiedValue').textContent = `${choice(f.verified, '已核验', '未通过')} / ${choice(f.enabled, '使能', '禁用')}`;
    $('chargerVerifiedValue').dataset.state = f.verified === '1' ? 'good' : 'warn';
    $('inputLimitValue').textContent = quantity(f, 'input_ma', 'mA');
    $('chargeVoltageValue').textContent = quantity(f, 'voltage_mv', 'V', 1000);
    $('chargeThresholdValue').textContent = `${quantity(f, 'pre_ma', 'mA')} / ${quantity(f, 'term_ma', 'mA')}`;
    $('powerGoodValue').textContent = choice(f.pg, '有效', '无效');
    $('thermalValue').textContent = choice(f.thermal, '正在限流降温', '未触发');
    $('thermalValue').dataset.state = f.thermal === '1' ? 'warn' : 'good';
    $('chargerFaultValue').textContent = chargerFault(f.fault);
    $('chargerLatchedValue').textContent = chargerFault(f.latched);
    $('chargerFaultValue').dataset.state = !known || fault ? 'warn' : 'good';
  }
  function renderPm(reply) {
    const f = fieldsOf(reply);
    $('pmModeValue').textContent = named(f.mode, { performance: '性能', modem: '无线节能', balanced: '均衡' });
    $('pmClockValue').textContent = `${quantity(f, 'cpu_mhz', 'MHz')} / ${quantity(f, 'apb_mhz', 'MHz')}`;
    $('pmRangeValue').textContent = `${num(f, 'min_mhz')}–${quantity(f, 'max_mhz', 'MHz')}`;
    $('pmSleepValue').textContent = `${choice(f.bt_sleep, '开启', '关闭')} / ${choice(f.light_sleep, '开启', '关闭')}`;
    $('pmLockValue').textContent = `${choice(f.boot_lock, '锁定', '释放')} / ${f.boot_error ?? '—'}`;
    if (['performance', 'modem', 'balanced'].includes(f.mode)) {
      if (!availableSettings.has('pm')) $('pmMode').value = f.mode;
      availableSettings.add('pm');
    } else availableSettings.delete('pm');
    updateControls();
  }
  function renderAdv(reply) {
    const f = fieldsOf(reply);
    const interval = named(f.mode, { fast: '快速', slow: '慢速' });
    $('advModeValue').textContent = f.policy === 'auto' ? `自动（${interval}）` : interval;
    $('advActiveValue').textContent = f.advertising === '1' ? `${quantity(f, 'active_min_us', 'ms', 1000)}–${quantity(f, 'active_max_us', 'ms', 1000)}` : f.advertising === '0' ? (f.connected === '1' ? '已连接，广播暂停' : '未广播') : '—';
    $('advNextValue').textContent = `${quantity(f, 'next_min_us', 'ms', 1000)}–${quantity(f, 'next_max_us', 'ms', 1000)}`;
    $('advPendingValue').textContent = choice(f.pending, '等待下次广播', '无模式变更');
    if (['fast', 'slow'].includes(f.mode)) {
      const select = $('advMode');
      const policy = f.policy === 'auto' ? 'auto' : f.mode;
      if (!availableSettings.has('adv') || select.value === select.dataset.reported) select.value = policy;
      select.dataset.reported = policy;
      availableSettings.add('adv');
    } else availableSettings.delete('adv');
    updateControls();
  }
  async function applySetting(command, prefix, render) {
    if (settingPending || !availableSettings.has(prefix)) return;
    const epoch = state.epoch;
    settingPending = true;
    updateControls();
    try {
      const reply = await control(command, { quiet: true });
      assertEpoch(epoch);
      render(reply);
      $(prefix + 'Support').textContent = prefix === 'adv' ? '已设置，下次广播生效' : '已应用';
      event(prefix === 'adv' ? 'BLE 广播模式已设置，下次广播生效。' : 'BMC 节能模式已应用。', 'success');
    } catch (error) {
      if (epoch === state.epoch) $(prefix + 'Support').textContent = '设置失败，请刷新确认当前状态';
      report(error);
    } finally {
      if (epoch === state.epoch) { settingPending = false; updateControls(); }
    }
  }
  function renderOta(reply) {
    const f = fieldsOf(reply);
    $('otaPendingValue').textContent = `${choice(f.pending, '待完成', '无待完成')} / ${choice(f.requested, '是', '否')}`;
    $('otaPendingValue').dataset.state = f.pending === '1' ? 'warn' : 'good';
    $('otaStateValue').textContent = `${num(f, 'stage')} / ${num(f, 'state')}`;
    $('otaSessionValue').textContent = `${num(f, 'session')} / ${num(f, 'ack')}`;
    $('otaBytesValue').textContent = `${bytesOf(f, 'consumed')} / ${bytesOf(f, 'durable')}`;
    $('otaErrorValue').textContent = num(f, 'error');
    if (f.pending === '1') $('otaSupport').textContent = '更新未完成，boot/reset 会被固件拒绝；请到更新页恢复上传。';
  }
  function renderWifi(reply) {
    const f = JSON.parse(reply);
    $('wifiStateValue').textContent = `${f.mode ?? '—'} / ${f.state ?? '—'}`;
    $('wifiSsidValue').textContent = f.ssid || '—';
    $('wifiIpValue').textContent = f.ip || '—';
    $('wifiErrorValue').textContent = f.error ?? '—';
  }
  async function refreshStatus() {
    if (refreshPending || traceReading) return;
    refreshPending = true;
    const epoch = state.epoch;
    try {
      await control('status', { quiet: true });
      for (const [command, prefix, render] of [['power-status', 'power', renderPower], ['charger-status', 'charger', renderCharger], ['pm-status', 'pm', renderPm], ['ble-adv-status', 'adv', renderAdv], ['ota-status', 'ota', renderOta], ['wifi-status', 'wifi', renderWifi]]) {
        assertEpoch(epoch);
        if (unsupported.has(command)) continue;
        try {
          const reply = await control(command, { quiet: true });
          assertEpoch(epoch);
          $(prefix + 'Support').textContent = `已更新 ${new Date().toLocaleTimeString('zh-CN', { hour12: false })}`;
          render(reply);
        } catch (error) {
          assertEpoch(epoch);
          availableSettings.delete(prefix);
          updateControls();
          if (prefix === 'power') {
            for (const id of ['batteryVoltageValue', 'batterySocValue', 'batteryRawValue', 'batteryAgeValue', 'chargeEtaValue', 'runtimeValue', 'estimatedMaValue']) $(id).textContent = '—';
            $('batterySupport').textContent = error.unsupported ? '此固件未提供电池读数，需更新 BMC 固件。' : '电池查询失败';
          }
          if (error.unsupported) {
            unsupported.add(command);
            $(prefix + 'Support').textContent = '当前固件不支持此查询';
          } else {
            $(prefix + 'Support').textContent = '查询失败，显示值可能过期';
            report(error);
          }
        }
      }
    } finally { if (epoch === state.epoch) refreshPending = false; }
  }
  async function readTrace() {
    if (traceReading) return;
    traceReading = true;
    const epoch = state.epoch;
    $('readTraceBtn').disabled = true;
    $('traceDetails').open = true;
    $('traceOutput').textContent = '';
    $('traceCount').textContent = '读取中';
    const rows = [];
    try {
      for (let index = 0; index < 256;) {
        assertEpoch(epoch);
        const reply = await control(`trace ${index}`, { quiet: true });
        assertEpoch(epoch);
        if (reply.trim() === 'end') break;
        const batch = reply.trim().split(/\r?\n/);
        if (!batch.length || batch.length > 8 || batch.some((row, i) => !/^\d+ [\da-f]{8} \d+ [\da-f]{8} [\da-f]{8}$/i.test(row) || Number(row.split(' ')[0]) !== index + i)) throw new Error('无法识别 SPI trace 回复');
        rows.push(...batch);
        index += batch.length;
        $('traceOutput').textContent = rows.join('\n');
      }
      $('traceCount').textContent = `${rows.length} 条`;
      if (!rows.length) $('traceOutput').textContent = '无事务记录。启用跟踪后重新启动 APP，再读取。';
    } catch (error) {
      if (epoch === state.epoch) $('traceCount').textContent = `读取中断，已获取 ${rows.length} 条`;
      throw error;
    } finally { if (epoch === state.epoch) { traceReading = false; updateControls(); } }
  }
  function cleanup() {
    if ($('spNotice').open) $('spNotice').close('cancel');
    $('spEnableBtn').disabled = true;
    $('spEnableBtn').textContent = '擦身总开关 · 未读取';
    if (state.device && state.disconnectListener) state.device.removeEventListener('gattserverdisconnected', state.disconnectListener);
    state.disconnectListener = null;
    const old = state.chars;
    if (old) {
      old.tx.removeEventListener('characteristicvaluechanged', old.onApp);
      old.log.removeEventListener('characteristicvaluechanged', old.onLog);
    }
    if (state.cleanupAuth) { try { state.cleanupAuth(); } catch (_) {} }
    state.cleanupAuth = null; state.cipher = null; state.hello = null;
    state.chars = null; state.connected = false; state.connecting = false; state.epoch++;
    refreshPending = false; traceReading = false; settingPending = false; unsupported = new Set(); availableSettings.clear();
    $('updatedAt').textContent = '已断开 · 状态为历史快照';
    for (const prefix of ['power', 'charger', 'battery', 'pm', 'adv', 'ota', 'wifi']) $(prefix + 'Support').textContent = '已断开 · 状态为历史快照';
    $('traceToggle').checked = false;
    $('traceToggle').indeterminate = true;
    $('traceState').textContent = '设备不回报开关状态；切换后生效。';
    if ($('traceCount').textContent === '读取中') $('traceCount').textContent = '已断开 · 记录不完整';
    state.queue = Promise.resolve();
    updateControls();
  }
  function disconnected() {
    const expected = state.expectedDisconnect;
    cleanup();
    notice(expected ? 'BLE 已断开。下载模式尚需通过电脑 USB/FEL 工具确认；网页不会自动执行这些操作。' : '设备已断开，已收到的日志仍保留在当前页面。', expected ? 'info' : 'warn');
    state.expectedDisconnect = false;
    updateControls();
  }
  async function connect() {
    if (!navigator.bluetooth || !window.isSecureContext) return;
    state.connecting = true; state.expectedDisconnect = false; updateControls();
    try {
      const device = await navigator.bluetooth.requestDevice({ filters: [{ services: [uuid(1)] }] });
      state.device = device;
      document.querySelectorAll('.metric strong, .diagnostic-grid dd').forEach(el => { el.textContent = '—'; delete el.dataset.state; });
      for (const prefix of ['power', 'charger', 'battery', 'pm', 'adv', 'ota', 'wifi']) $(prefix + 'Support').textContent = '等待设备查询';
      const epoch = ++state.epoch;
      state.disconnectListener = () => { if (state.device === device && state.epoch === epoch) disconnected(); };
      device.addEventListener('gattserverdisconnected', state.disconnectListener);
      const server = await device.gatt.connect();
      const service = await server.getPrimaryService(uuid(1));
      notice('正在建立加密 BLE 会话…');
      const authResult = await BleSec.authenticate(service, {
        clientName: 'web-console',
        onNcCode: code => notice(`请核对设备屏幕上的 6 位配对码：${code.slice(0, 3)} ${code.slice(3)}，并在设备侧键确认。`, 'warn'),
        onRescueWait: () => notice('设备处于统一齿轮救援态：请在 15 秒内短按一次设备电源键确认配对。', 'warn'),
      });
      if (!device.gatt.connected || epoch !== state.epoch) { authResult.cleanupAuth(); throw new Error('建立连接时设备已断开。'); }
      state.cipher = authResult.cipher;
      state.hello = authResult.hello;
      state.cleanupAuth = authResult.cleanupAuth;
      const rx = await service.getCharacteristic(uuid(2));
      const tx = await service.getCharacteristic(uuid(3));
      const ctrl = await service.getCharacteristic(uuid(4));
      const log = await service.getCharacteristic(uuid(5));
      let appChain = Promise.resolve(), logChain = Promise.resolve();
      const onApp = e => {
        const raw = new Uint8Array(e.target.value.buffer, e.target.value.byteOffset, e.target.value.byteLength).slice();
        appChain = appChain.then(async () => {
          if (state.epoch !== epoch || !state.cipher) return;
          const plain = await state.cipher.openS2c(3, raw, false);
          if (state.epoch === epoch) append('app', plain);
        }).catch(err => { if (state.epoch === epoch) report(err); });
      };
      const onLog = e => {
        const raw = new Uint8Array(e.target.value.buffer, e.target.value.byteOffset, e.target.value.byteLength).slice();
        logChain = logChain.then(async () => {
          if (state.epoch !== epoch || !state.cipher) return;
          const plain = await state.cipher.openS2c(5, raw, false);
          if (state.epoch === epoch) append('bmc', plain);
        }).catch(err => { if (state.epoch === epoch) report(err); });
      };
      state.chars = { rx, tx, control: ctrl, log, onApp, onLog };
      tx.addEventListener('characteristicvaluechanged', onApp);
      log.addEventListener('characteristicvaluechanged', onLog);
      await tx.startNotifications();
      await log.startNotifications();
      if (!device.gatt.connected || epoch !== state.epoch) throw new Error('建立连接时设备已断开。');
      state.connected = true; state.connecting = false;
      $('deviceName').textContent = authResult.hello.alias || authResult.hello.default_name || device.name || 'EPASS';
      $('deviceId').textContent = authResult.hello.id || device.id || '浏览器授权设备';
      updateControls();
      notice('已连接。APP 终端和 BMC 日志分别显示；点击 APP 终端可直接输入。', 'success');
      const now = new Date();
      await control(`time ${Math.floor(now.getTime() / 1000)} ${-now.getTimezoneOffset()}`, { quiet: true })
        .catch(error => { if (!error.unsupported && state.epoch === epoch) report(error); });
      await refreshStatus();
      await control('uart-replay', { quiet: true });
      await control('log-replay', { quiet: true });
      if ($('streetpassDetails').open) await refreshSpStatus();
    } catch (error) {
      if (!state.connected) {
        if (state.device?.gatt.connected) state.device.gatt.disconnect();
        cleanup();
      }
      report(error);
    }
  }
  const recoveryInfo = {
    'c3-download': {
      title: '让 C3 进入下载模式',
      text: 'C3 将在约 1 秒后关闭 BLE 并进入 ROM 下载。请先确认 APP 已运行 uopbridge；如果尚未准备好，请取消并使用“救援下载”。本网页不能加载 USB 桥接程序。',
      command: 'python -m esptool --chip esp32c3 --port /dev/ttyACM0 --before no-reset --after no-reset chip-id'
    },
    'rescue-download': {
      title: '启动救援下载',
      text: '这会中断 APP：C3 保持 APP 复位后进入 ROM，APP 随后在 SPI 静默状态下回退 FEL。BLE 会断开。请在 epass_bmc 目录的电脑终端执行下面步骤；只有实际检测到 FEL 后才能继续。',
      command: 'sleep 2\nxfel version\nbash ../uopbridge/boot.sh\npython -m esptool --chip esp32c3 --port /dev/ttyACM0 --before no-reset --after no-reset chip-id'
    }
  };
  function showRecovery(command) {
    state.recovery = command;
    const info = recoveryInfo[command];
    $('recoveryTitle').textContent = info.title; $('recoveryText').textContent = info.text;
    $('recoveryCommand').textContent = info.command;
    $('recoveryConfirm').disabled = !state.connected;
    $('recoveryDialog').showModal();
  }
  async function confirmRecovery() {
    const command = state.recovery;
    const epoch = state.epoch;
    if (!state.connected || state.expectedDisconnect) return;
    const waiting = () => state.epoch === epoch && state.connected && state.expectedDisconnect;
    $('recoveryConfirm').disabled = true;
    state.expectedDisconnect = true; updateControls();
    try {
      const reply = await control(command, { recovery: true });
      if (!waiting()) return;
      notice(`${reply} 请保留下面的电脑操作步骤。`, 'warn');
      setTimeout(() => { if (waiting()) { state.expectedDisconnect = false; updateControls(); notice('设备仍在线，不能确认已进入下载模式；请刷新状态。', 'warn'); } }, 6000);
    } catch (error) {
      if (!waiting()) return;
      state.expectedDisconnect = false; updateControls();
      $('recoveryConfirm').disabled = !state.connected; report(error);
    }
  }
  addChannel('app'); addChannel('bmc');
  $('connectBtn').addEventListener('click', connect);
  $('disconnectBtn').addEventListener('click', () => { state.expectedDisconnect = false; state.device?.gatt.disconnect(); });
  $('renameDeviceBtn')?.addEventListener('click', async () => {
    if (!state.connected || !state.hello) return;
    const current = state.hello.alias || '';
    const next = window.prompt('输入设备自定义名称（最多 32 字节 UTF-8，留空恢复默认名）：', current);
    if (next === null) return;
    const trimmed = next.trim();
    if (enc.encode(trimmed).length > 32) { notice('设备名称超过 32 字节 UTF-8 上限。', 'error'); return; }
    try {
      await control(trimmed ? `ble-name-set ${trimmed}` : 'ble-name-set');
      state.hello.alias = trimmed;
      $('deviceName').textContent = trimmed || state.hello.default_name || 'EPASS';
      const bond = BleSec.getBond(state.hello.id);
      if (bond) { bond.alias = trimmed; BleSec.putBond(state.hello.id, bond); }
      notice(trimmed ? `设备名已更新为「${trimmed}」` : '已恢复默认设备名', 'success');
    } catch (error) { report(error); }
  });
  $('forgetBondBtn')?.addEventListener('click', () => {
    if (!state.hello?.id) return;
    BleSec.deleteBond(state.hello.id);
    notice('已清除本浏览器保存的设备绑定，断开后需重新配对。', 'warn');
    state.device?.gatt.disconnect();
  });
  $('refreshBtn').addEventListener('click', () => refreshStatus().catch(report));
  $('readTraceBtn').addEventListener('click', () => readTrace().catch(report));
  $('applyPmBtn').addEventListener('click', () => applySetting(`pm ${$('pmMode').value}`, 'pm', renderPm));
  $('applyAdvBtn').addEventListener('click', () => applySetting(`ble-adv ${$('advMode').value}`, 'adv', renderAdv));
  $('openOtaBtn').addEventListener('click', () => { state.device?.gatt.disconnect(); window.location.assign('ota.html'); });
  document.querySelectorAll('[data-command]').forEach(el => el.addEventListener('click', async () => { try { await control(el.dataset.command); await refreshStatus(); } catch (error) { report(error); } }));
  document.querySelectorAll('[data-recovery]').forEach(el => el.addEventListener('click', () => showRecovery(el.dataset.recovery)));
  document.querySelectorAll('[data-replay]').forEach(el => el.addEventListener('click', () => control(el.dataset.replay === 'app' ? 'uart-replay' : 'log-replay').catch(report)));
  document.querySelectorAll('[data-clear]').forEach(el => el.addEventListener('click', () => clear(el.dataset.clear)));
  document.querySelectorAll('[data-save]').forEach(el => el.addEventListener('click', () => save(el.dataset.save)));
  document.querySelectorAll('[data-follow]').forEach(el => el.addEventListener('click', () => { const c = channels[el.dataset.follow]; c.follow = !c.follow; el.setAttribute('aria-pressed', String(c.follow)); if (c.follow) c.term.scrollToBottom(); }));
  const keys = { 'ctrl-c': '\x03', 'ctrl-d': '\x04', tab: '\t', escape: '\x1b', enter: '\r' };
  document.querySelectorAll('[data-key]').forEach(el => el.addEventListener('click', () => { const value = el.dataset.key === 'resize' ? `stty cols ${channels.app.term.cols} rows ${channels.app.term.rows}\r` : keys[el.dataset.key]; if (value) sendUart(value).catch(report); }));
  $('traceToggle').indeterminate = true;
  $('traceToggle').addEventListener('change', async e => { const enabled = e.target.checked; try { await control(enabled ? 'trace-on' : 'trace-off'); $('traceState').textContent = enabled ? '本次已请求启用；重启 APP 后读取。' : '本次已请求关闭跟踪。'; } catch (error) { e.target.checked = false; e.target.indeterminate = true; report(error); } });
  const history = []; let historyIndex = 0; let draft = '';
  $('commandForm').addEventListener('submit', async e => {
    e.preventDefault();
    const input = $('commandInput'); const value = input.value;
    if (enc.encode(value).length > 8192) return notice('单条命令最多 8 KiB。', 'error');
    if (value && history.at(-1) !== value) { history.push(value); if (history.length > 50) history.shift(); }
    historyIndex = history.length; draft = ''; input.value = '';
    try { await sendUart(value + '\r'); input.focus(); } catch (error) { report(error); }
  });
  $('commandInput').addEventListener('keydown', e => {
    if (e.key !== 'ArrowUp' && e.key !== 'ArrowDown') return;
    e.preventDefault(); if (historyIndex === history.length) draft = e.target.value;
    historyIndex = Math.max(0, Math.min(history.length, historyIndex + (e.key === 'ArrowUp' ? -1 : 1)));
    e.target.value = historyIndex === history.length ? draft : history[historyIndex];
  });
  $('recoveryCancel').addEventListener('click', () => $('recoveryDialog').close());
  $('recoveryConfirm').addEventListener('click', confirmRecovery);
  $('copyRecoveryBtn').addEventListener('click', async () => { try { await navigator.clipboard.writeText($('recoveryCommand').textContent); event('已复制电脑操作步骤。', 'success'); } catch (_) { notice('无法访问剪贴板，请手动选择并复制上面的命令。', 'warn'); } });

  // ---- 纯离线擦身通信 · 32x32 四色像素名片工坊 ----
  const sp = {
    peerId: crypto.getRandomValues(new Uint8Array(8)),
    pen: 2,
    drawing: false,
    palette: [],
    pixels: new Uint8Array(32 * 32),
  };
  if (sp.peerId.every(b => b === 0)) sp.peerId[0] = 0x52;

  const hexToRgb = hex => [parseInt(hex.slice(1, 3), 16), parseInt(hex.slice(3, 5), 16), parseInt(hex.slice(5, 7), 16)];
  const rgbToHex = (r, g, b) => '#' + [r, g, b].map(v => Math.max(0, Math.min(255, v | 0)).toString(16).padStart(2, '0')).join('');
  const hexTo565 = hex => { const [r, g, b] = hexToRgb(hex); return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3); };
  const rgb565ToHex = c => rgbToHex(((c >> 11) & 31) * 255 / 31, ((c >> 5) & 63) * 255 / 63, (c & 31) * 255 / 31);
  const toB64 = u8 => { let s = ''; for (let i = 0; i < u8.length; i++) s += String.fromCharCode(u8[i]); return btoa(s); };
  const fromB64 = s => Uint8Array.from(atob(s), c => c.charCodeAt(0));
  const hexId = u8 => Array.from(u8, b => b.toString(16).padStart(2, '0')).join('');

  function crc16Ccitt(u8) {
    let crc = 0xffff;
    for (let i = 0; i < u8.length; i++) {
      crc ^= u8[i] << 8;
      for (let b = 0; b < 8; b++) crc = (crc & 0x8000) ? ((crc << 1) ^ 0x1021) & 0xffff : (crc << 1) & 0xffff;
    }
    return crc;
  }
  function sanitizeUtf8Bytes(str, maxBytes) {
    let out = '';
    for (const ch of (str || '')) {
      const code = ch.codePointAt(0);
      if (code < 0x20 || code === 0x7f) continue;
      if (enc.encode(out + ch).length > maxBytes) break;
      out += ch;
    }
    return enc.encode(out);
  }
  function packPixels2bpp() {
    const out = new Uint8Array(256);
    for (let i = 0; i < 1024; i++) out[i >> 2] |= (sp.pixels[i] & 3) << ((3 - (i & 3)) * 2);
    return out;
  }
  function decodeSpBadge(icon) {
    if (icon.length === 2) {
      const id = icon[0] | (icon[1] << 8);
      icon = fromB64((streetpassBadges[id] ?? streetpassBadges[0])[1]);
    }
    const palette = Array.from({ length: 4 }, (_, i) => rgb565ToHex(icon[i * 2] | (icon[i * 2 + 1] << 8)));
    const pixels = new Uint8Array(1024);
    for (let i = 0; i < pixels.length; i++) pixels[i] = (icon[8 + (i >> 2)] >> (6 - 2 * (i & 3))) & 3;
    return { palette, pixels };
  }
  function drawSpCanvas(cvs = $('spCanvas'), { palette, pixels } = sp) {
    const ctx = cvs.getContext('2d');
    const img = ctx.createImageData(32, 32);
    const rgbs = palette.map(hexToRgb);
    for (let i = 0; i < 1024; i++) {
      const [r, g, b] = rgbs[pixels[i]];
      img.data[i * 4] = r; img.data[i * 4 + 1] = g; img.data[i * 4 + 2] = b; img.data[i * 4 + 3] = 255;
    }
    ctx.putImageData(img, 0, 0);
  }
  function setSpBadge({ palette, pixels }) {
    sp.palette = palette.slice();
    sp.pixels.set(pixels);
    sp.palette.forEach((hex, idx) => { document.querySelector(`[data-color="${idx}"]`).value = hex; });
    drawSpCanvas();
  }
  async function rawDeflate(u8) {
    if (typeof CompressionStream === 'undefined') return null;
    try {
      const cs = new CompressionStream('deflate-raw');
      const writer = cs.writable.getWriter();
      writer.write(u8); writer.close();
      return new Uint8Array(await new Response(cs.readable).arrayBuffer());
    } catch (_) { return null; }
  }
  async function rawInflate(u8) {
    if (typeof DecompressionStream === 'undefined') return null;
    const ds = new DecompressionStream('deflate-raw');
    const writer = ds.writable.getWriter();
    writer.write(u8); writer.close();
    return new Uint8Array(await new Response(ds.readable).arrayBuffer());
  }
  async function buildSpFrame() {
    const nameB = sanitizeUtf8Bytes($('spNameInput').value.trim() || '罗德岛博士', 48);
    const bioB = sanitizeUtf8Bytes($('spBioInput').value.trim(), 153);
    $('spNameCount').textContent = `${nameB.length} / 48 B`;
    $('spBioCount').textContent = `${bioB.length} / 153 B`;
    const rawBody = new Uint8Array(3 + nameB.length + bioB.length + 264);
    let p = 0;
    rawBody[p++] = 1; rawBody[p++] = nameB.length; rawBody[p++] = bioB.length;
    rawBody.set(nameB, p); p += nameB.length;
    rawBody.set(bioB, p); p += bioB.length;
    for (let i = 0; i < 4; i++) { const c = hexTo565(sp.palette[i]); rawBody[p++] = c & 0xff; rawBody[p++] = (c >> 8) & 0xff; }
    rawBody.set(packPixels2bpp(), p);
    const comp = await rawDeflate(rawBody);
    const useDeflate = comp && comp.length < rawBody.length;
    const body = useDeflate ? comp : rawBody;
    const frame = new Uint8Array(12 + body.length);
    frame[0] = 0x02; frame[1] = useDeflate ? 0x02 : 0x00;
    frame.set(sp.peerId, 2);
    frame.set(body, 10);
    const crc = crc16Ccitt(frame.subarray(0, 10 + body.length));
    frame[10 + body.length] = crc & 0xff;
    frame[11 + body.length] = (crc >> 8) & 0xff;
    return { frame, rawLen: 12 + rawBody.length, deflated: useDeflate };
  }
  let spPreviewSeq = 0;
  async function refreshSpPreview() {
    if (!$('spSizePreview')) return;
    const seq = ++spPreviewSeq;
    const { frame, rawLen, deflated } = await buildSpFrame();
    if (seq !== spPreviewSeq) return;
    const pkts = frame.length <= 238 ? '1 包直达 (AUX_ADV_IND)' : '2 包链式 (<=480B)';
    $('spSizePreview').textContent = `打包后 ${frame.length} / 480 B（原长 ${rawLen} B，${deflated ? '裸 DEFLATE 已压缩' : '未压缩原文'}）· ${pkts}`;
    $('spPeerIdValue').textContent = hexId(sp.peerId);
  }
  function renderSpStatusObj(st) {
    const toggle = $('spEnableBtn');
    toggle.disabled = typeof st.enabled !== 'boolean' || typeof st.confirmed !== 'boolean';
    toggle.setAttribute('aria-checked', String(st.enabled === true));
    toggle.textContent = '擦身总开关 · ' + (toggle.disabled ? '未知' : st.enabled ? '已开启' : '已关闭');
    const modeNames = { auto: '漫展高频 + 揣包 24h', awake: '仅开机漫展' };
    $('spModeValue').textContent = modeNames[st.mode] || st.mode || '—';
    if ($('spModeSelect') && st.mode) $('spModeSelect').value = st.mode;
    $('spStateValue').textContent = `${st.configured ? '已配置' : '未配置'} / ${st.rf || 'off'}`;
    if (st.peer_id && st.peer_id !== '0000000000000000') $('spPeerIdValue').textContent = st.peer_id;
    $('spUnreadValue').textContent = st.unread !== undefined ? `${st.unread} 条` : '—';
  }
  async function refreshSpStatus() {
    const st = JSON.parse(await control('ble-pass-status', { quiet: true }));
    renderSpStatusObj(st);
    return st;
  }
  async function loadSpFromDevice() {
    await refreshSpStatus();
    const got = JSON.parse(await control('ble-pass-get', { quiet: true }));
    if (got.configured && got.b64) {
      const frame = fromB64(got.b64);
      if (frame.length >= 14 && frame[0] === 0x02) {
        sp.peerId = frame.slice(2, 10);
        const bodySlice = frame.subarray(10, frame.length - 2);
        const body = (frame[1] & 0x02) ? await rawInflate(bodySlice) : bodySlice;
        if (body && body.length >= 5) {
          const ik = body[0], nl = body[1], bl = body[2];
          const dec = new TextDecoder();
          $('spNameInput').value = dec.decode(body.subarray(3, 3 + nl));
          $('spBioInput').value = dec.decode(body.subarray(3 + nl, 3 + nl + bl));
          const icon = body.subarray(3 + nl + bl);
          if ((ik === 1 && icon.length === 264) || (ik === 0 && icon.length === 2))
            setSpBadge(decodeSpBadge(icon));
          await refreshSpPreview();
        }
      }
    }
    notice('已从设备读取擦身状态与名片。', 'success');
  }
  async function toggleSp() {
    const epoch = state.epoch;
    const enable = $('spEnableBtn').getAttribute('aria-checked') !== 'true';
    const current = await refreshSpStatus();
    if ($('spEnableBtn').disabled || current.enabled === enable) return;
    const confirm = enable && !current.confirmed;
    if (confirm) {
      const dialog = $('spNotice');
      dialog.returnValue = 'cancel';
      dialog.showModal();
      await new Promise(resolve => dialog.addEventListener('close', resolve, { once: true }));
      if (dialog.returnValue !== 'confirm') return;
    }
    assertEpoch(epoch);
    const value = !enable ? 'off' : confirm ? 'on confirm' : 'on';
    renderSpStatusObj(JSON.parse(await control(`ble-pass-enable ${value}`)));
  }
  if ($('spCanvas')) {
    const paintAt = e => {
      const rect = $('spCanvas').getBoundingClientRect();
      const x = Math.max(0, Math.min(31, Math.floor((e.clientX - rect.left) * 32 / rect.width)));
      const y = Math.max(0, Math.min(31, Math.floor((e.clientY - rect.top) * 32 / rect.height)));
      sp.pixels[y * 32 + x] = sp.pen;
      drawSpCanvas();
    };
    $('spCanvas').addEventListener('pointerdown', e => { sp.drawing = true; $('spCanvas').setPointerCapture(e.pointerId); paintAt(e); });
    $('spCanvas').addEventListener('pointermove', e => { if (sp.drawing) paintAt(e); });
    const endDraw = () => { if (sp.drawing) { sp.drawing = false; refreshSpPreview(); } };
    $('spCanvas').addEventListener('pointerup', endDraw);
    $('spCanvas').addEventListener('pointercancel', endDraw);
    document.querySelectorAll('[data-pen]').forEach(btn => btn.addEventListener('click', () => {
      sp.pen = Number(btn.dataset.pen) & 3;
      document.querySelectorAll('[data-pen]').forEach(b => b.classList.toggle('active', b === btn));
    }));
    document.querySelectorAll('[data-color]').forEach(inp => inp.addEventListener('input', () => {
      sp.palette[Number(inp.dataset.color) & 3] = inp.value;
      drawSpCanvas(); refreshSpPreview();
    }));
    streetpassBadges.forEach(([name, encoded], index) => {
      const badge = decodeSpBadge(fromB64(encoded));
      const btn = document.createElement('button');
      btn.type = 'button';
      btn.dataset.spPreset = index;
      const icon = document.createElement('canvas');
      icon.width = icon.height = 32;
      drawSpCanvas(icon, badge);
      btn.append(icon, name);
      btn.addEventListener('click', () => { setSpBadge(badge); refreshSpPreview(); });
      $('spPresets').append(btn);
      if (index === 0) setSpBadge(badge);
    });
    $('spNameInput').addEventListener('input', refreshSpPreview);
    $('spBioInput').addEventListener('input', refreshSpPreview);
    $('spNewIdBtn').addEventListener('click', () => {
      crypto.getRandomValues(sp.peerId);
      if (sp.peerId.every(b => b === 0)) sp.peerId[0] = 0x52;
      refreshSpPreview();
    });
    $('spImageInput').addEventListener('change', e => {
      const file = e.target.files?.[0];
      if (!file) return;
      const img = new Image();
      const url = URL.createObjectURL(file);
      img.onload = () => {
        URL.revokeObjectURL(url);
        const tmp = document.createElement('canvas'); tmp.width = 32; tmp.height = 32;
        const tctx = tmp.getContext('2d');
        const side = Math.min(img.width, img.height);
        tctx.drawImage(img, (img.width - side) / 2, (img.height - side) / 2, side, side, 0, 0, 32, 32);
        const buf = new Float32Array(32 * 32 * 3);
        const raw = tctx.getImageData(0, 0, 32, 32).data;
        for (let i = 0; i < 1024; i++) { buf[i * 3] = raw[i * 4]; buf[i * 3 + 1] = raw[i * 4 + 1]; buf[i * 3 + 2] = raw[i * 4 + 2]; }
        const pal = sp.palette.map(hexToRgb);
        const nearest = (r, g, b) => {
          let best = 0, bd = Infinity;
          for (let k = 0; k < 4; k++) { const dr = r - pal[k][0], dg = g - pal[k][1], db = b - pal[k][2], d = dr * dr + dg * dg + db * db; if (d < bd) { bd = d; best = k; } }
          return best;
        };
        const addErr = (x, y, er, eg, eb, w) => {
          if (x < 0 || x >= 32 || y < 0 || y >= 32) return;
          const idx = (y * 32 + x) * 3;
          buf[idx] += er * w; buf[idx + 1] += eg * w; buf[idx + 2] += eb * w;
        };
        for (let y = 0; y < 32; y++) {
          for (let x = 0; x < 32; x++) {
            const idx = (y * 32 + x) * 3;
            const r = buf[idx], g = buf[idx + 1], b = buf[idx + 2];
            const k = nearest(r, g, b);
            sp.pixels[y * 32 + x] = k;
            const er = r - pal[k][0], eg = g - pal[k][1], eb = b - pal[k][2];
            addErr(x + 1, y, er, eg, eb, 7 / 16);
            addErr(x - 1, y + 1, er, eg, eb, 3 / 16);
            addErr(x, y + 1, er, eg, eb, 5 / 16);
            addErr(x + 1, y + 1, er, eg, eb, 1 / 16);
          }
        }
        drawSpCanvas(); refreshSpPreview();
      };
      img.src = url;
    });
    $('spLoadBtn').addEventListener('click', () => loadSpFromDevice().catch(report));
    $('streetpassDetails').addEventListener('toggle', () => {
      if (state.connected && $('streetpassDetails').open) refreshSpStatus().catch(report);
    });
    $('spEnableBtn').addEventListener('click', () => toggleSp().catch(report));
    $('spApplyModeBtn').addEventListener('click', async () => {
      try {
        renderSpStatusObj(JSON.parse(await control(`ble-pass-mode ${$('spModeSelect').value}`)));
      } catch (err) { report(err); }
    });
    $('spCommitBtn').addEventListener('click', async () => {
      const epoch = state.epoch;
      try {
        const { frame } = await buildSpFrame();
        for (let off = 0; off < frame.length; off += 108) {
          assertEpoch(epoch);
          const chunk = frame.subarray(off, off + 108);
          await control(`ble-pass-put ${off} b64:${toB64(chunk)}`, { quiet: true });
        }
        assertEpoch(epoch);
        renderSpStatusObj(JSON.parse(await control(`ble-pass-commit ${frame.length}`)));
        notice(`擦身名片已写入挂牌（${frame.length} B）。`, 'success');
      } catch (err) { report(err); }
    });
    refreshSpPreview();
  }
  setInterval(() => { if (state.connected && !state.expectedDisconnect && !settingPending && !state.busy && !state.uartPending && !document.hidden) refreshStatus().catch(report); }, 3000);
  if (!navigator.bluetooth || !window.isSecureContext) {
    $('capabilityNotice').hidden = false;
    $('capabilityNotice').textContent = !window.isSecureContext ? '蓝牙访问需要安全页面：请通过 localhost 或 HTTPS 打开。' : '此浏览器未开放 Web Bluetooth。请使用支持它的 Chrome/Edge；Linux 可能需要启用 experimental-web-platform-features。';
  }
  updateControls();
  $('events').replaceChildren();
  event('控制台就绪，等待选择 EPASS-BMC。');
})();
