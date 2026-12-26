(() => {
  'use strict';
  const $ = id => document.getElementById(id), uuid = n => `6e4000${n.toString(16).padStart(2, '0')}-b5a3-f393-e0a9-e50e24dcca9e`;
  const LEGACY_SLOT=0x180000, LARGE_SLOT=0x1e0000;
  const MAGIC = 0x31555042, limits = {1: 10<<20, 2: 28<<20, 3: 1<<20, 5: 32<<20, 7: LARGE_SLOT};
  const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));
  let device, chars, bleCipher = null, cleanupAuth = null, httpToken = null, busy = false, abortable = false, cancelled = false, completed = false, completedBmc = false;
  const connected = () => Boolean(httpToken || (device?.gatt.connected && bleCipher));
  const bleEnc = new TextEncoder(), bleDec = new TextDecoder(), BOND_STORE = 'epass_ble_bonds_v1';
  const toU8 = v => v instanceof Uint8Array ? v : new Uint8Array(v.buffer, v.byteOffset || 0, v.byteLength);
  const cat = (...a) => { const o = new Uint8Array(a.reduce((s, x) => s + x.length, 0)); let p = 0; for (const x of a) { o.set(x, p); p += x.length; } return o; };
  const hexOf = b => Array.from(b, x => x.toString(16).padStart(2, '0')).join('');
  const unhex = h => Uint8Array.from({ length: h.length / 2 }, (_, i) => parseInt(h.slice(i * 2, i * 2 + 2), 16));
  const u8eq = (a, b) => a.length === b.length && a.every((v, i) => v === b[i]);
  const le32 = n => { const b = new Uint8Array(4); new DataView(b.buffer).setUint32(0, n >>> 0, true); return b; };
  const loadBonds = () => { try { return JSON.parse(globalThis.localStorage?.getItem(BOND_STORE) || '{}').bonds || {}; } catch (_) { return {}; } };
  const saveBonds = bonds => { try { globalThis.localStorage?.setItem(BOND_STORE, JSON.stringify({ version: 1, bonds })); } catch (_) {} };
  const hmac256 = async (k, m) => new Uint8Array(await crypto.subtle.sign('HMAC', await crypto.subtle.importKey('raw', k, { name: 'HMAC', hash: 'SHA-256' }, false, ['sign']), m));
  const hkdf256 = async (salt, ikm, info, len) => {
    const prk = await hmac256(salt.length ? salt : new Uint8Array(32), ikm);
    const out = []; let prev = new Uint8Array(0), tot = 0, c = 1;
    while (tot < len) { prev = await hmac256(prk, cat(prev, info, new Uint8Array([c++]))); out.push(prev); tot += prev.length; }
    return cat(...out).subarray(0, len);
  };
  async function makeCipher(kC2s, kS2c, salt) {
    const encK = await crypto.subtle.importKey('raw', kC2s, 'AES-GCM', false, ['encrypt']);
    const decK = await crypto.subtle.importKey('raw', kS2c, 'AES-GCM', false, ['decrypt']);
    const c2s = new Map(), s2c = new Map(), cache = new Map();
    const na = (d, id, q) => { const s = le32(q); return { iv: cat(new Uint8Array([d, id, 0, 0]), salt, s), aad: cat(new Uint8Array([d, id]), s) }; };
    return {
      async seal(id, plain) {
        const q = (c2s.get(id) || 0) + 1, { iv, aad } = na(0, id, q);
        const ct = new Uint8Array(await crypto.subtle.encrypt({ name: 'AES-GCM', iv, additionalData: aad, tagLength: 128 }, encK, plain));
        c2s.set(id, q); return cat(le32(q), ct);
      },
      async open(id, raw, allowRepeat = false) {
        const p = toU8(raw); if (p.length < 20) throw Error('AEAD 帧过短');
        const q = new DataView(p.buffer, p.byteOffset, 4).getUint32(0, true);
        if (!q || q === 0xffffffff) throw Error('AEAD 序号无效');
        const c = cache.get(id);
        if (allowRepeat && c && c.q === q) { if (u8eq(c.p, p)) return c.pt.slice(); throw Error('AEAD 重放被篡改'); }
        if (q <= (s2c.get(id) || 0)) throw Error('AEAD 序号回退');
        const { iv, aad } = na(1, id, q);
        const pt = new Uint8Array(await crypto.subtle.decrypt({ name: 'AES-GCM', iv, additionalData: aad, tagLength: 128 }, decK, p.subarray(4)));
        s2c.set(id, q); if (allowRepeat) cache.set(id, { q, p: p.slice(), pt: pt.slice() }); return pt;
      }
    };
  }
  async function authBle(service) {
    if (!crypto.subtle) throw Error('Web Bluetooth 加密会话需要 HTTPS 或 localhost');
    if (cleanupAuth) { try { cleanupAuth(); } catch (_) {} cleanupAuth = null; }
    const auth = await service.getCharacteristic(uuid(10));
    const queue = []; let waiter = null;
    const onAuth = e => { const b = toU8(e.target.value).slice(); if (waiter) { const r = waiter; waiter = null; r(b); } else queue.push(b); };
    auth.addEventListener('characteristicvaluechanged', onAuth);
    await auth.startNotifications();
    cleanupAuth = () => auth.removeEventListener('characteristicvaluechanged', onAuth);
    const nextAuth = (ms = 15000) => new Promise((res, rej) => {
      if (queue.length) return res(queue.shift());
      const t = setTimeout(async () => { waiter = null; try { res(toU8(await auth.readValue()).slice()); } catch (e) { rej(e); } }, ms);
      waiter = b => { clearTimeout(t); res(b); };
    });
    const exch = async (p, ms = 15000) => { queue.length = 0; await auth.writeValueWithResponse(p); return nextAuth(ms); };
    const chk = p => { if (p.length >= 2 && p[0] === 0x7f) { const e = Error(`BLE 认证错误 (0x${p[1].toString(16)})`); e.code = p[1]; throw e; } };
    const hello = JSON.parse(bleDec.decode(toU8(await auth.readValue())));
    if ((hello.v ?? hello.ver) !== 1 || !hello.id) throw Error('无效的 HELLO');
    const devId = String(hello.id).toLowerCase(), devMac = unhex(devId), bonds = loadBonds();
    hello.alias = String(('name' in hello ? hello.name : hello.alias) || '');
    hello.default_name = String(hello.default_name || `EPASS-${devId.slice(-4).toUpperCase()}`);
    let bond = bonds[devId] || null;
    if (bond) {
      try {
        const kp = await crypto.subtle.generateKey({ name: 'ECDH', namedCurve: 'P-256' }, true, ['deriveBits']);
        const pkC = new Uint8Array(await crypto.subtle.exportKey('raw', kp.publicKey));
        const nc = crypto.getRandomValues(new Uint8Array(16)), bid = unhex(bond.bond_id), ltk = unhex(bond.ltk);
        const ack = await exch(cat(new Uint8Array([0x10, 1]), bid, nc, pkC)); chk(ack);
        const salt = ack.subarray(2, 6), ns = ack.subarray(6, 22), pkS = ack.subarray(22, 87), tagS = ack.subarray(87, 103);
        const peer = await crypto.subtle.importKey('raw', pkS, { name: 'ECDH', namedCurve: 'P-256' }, false, []);
        const z = new Uint8Array(await crypto.subtle.deriveBits({ name: 'ECDH', public: peer }, kp.privateKey, 256));
        const okm = await hkdf256(cat(nc, ns), cat(z, ltk), cat(bleEnc.encode('epass-ble-resume-v1'), devMac, bid, pkC, pkS, salt), 64);
        const kC2s = okm.subarray(0, 16), kS2c = okm.subarray(16, 32), kConf = okm.subarray(32, 64);
        if (!u8eq((await hmac256(kConf, cat(bleEnc.encode('S2C'), nc, ns))).subarray(0, 16), tagS)) throw Error('设备认证校验失败');
        const okPkt = await exch(cat(new Uint8Array([0x12]), (await hmac256(kConf, cat(bleEnc.encode('C2S'), nc, ns))).subarray(0, 16))); chk(okPkt);
        return makeCipher(kC2s, kS2c, salt);
      } catch (e) { if (e.code === 4) { delete bonds[devId]; saveBonds(bonds); bond = null; } else throw e; }
    }
    const mode = hello.rescue ? 3 : hello.pairable ? 2 : 0;
    if (!mode) throw Error('设备尚未配对：请在设备「设置 → 蓝牙与设备 → 配对新设备」或长按电源键 5 秒进入齿轮救援态。');
    const kp = await crypto.subtle.generateKey({ name: 'ECDH', namedCurve: 'P-256' }, true, ['deriveBits']);
    const pkC = new Uint8Array(await crypto.subtle.exportKey('raw', kp.publicKey)), nm = bleEnc.encode('web-ota');
    const cmt = await exch(cat(new Uint8Array([0x20, 1, mode]), pkC, new Uint8Array([nm.length]), nm)); chk(cmt);
    const pkS = cmt.subarray(2, 67), commit = cmt.subarray(67, 99), nc = crypto.getRandomValues(new Uint8Array(16));
    const rev = await exch(cat(new Uint8Array([0x22]), nc)); chk(rev);
    const ns = rev.subarray(1, 17);
    if (!u8eq(await sha256(cat(bleEnc.encode('epass-ble-commit-v1'), pkS, pkC, ns)), commit)) throw Error('PAIR 承诺校验失败');
    const peer = await crypto.subtle.importKey('raw', pkS, { name: 'ECDH', namedCurve: 'P-256' }, false, []);
    const z = new Uint8Array(await crypto.subtle.deriveBits({ name: 'ECDH', public: peer }, kp.privateKey, 256));
    const okm = await hkdf256(cat(nc, ns), z, cat(bleEnc.encode('epass-ble-pair-v1'), new Uint8Array([mode]), devMac, pkC, pkS), 100);
    const ltk = okm.subarray(0, 32), kC2s = okm.subarray(32, 48), kS2c = okm.subarray(48, 64), kConf = okm.subarray(64, 96), salt = okm.subarray(96, 100);
    if (mode === 2) {
      const h = await sha256(cat(bleEnc.encode('epass-ble-nc-v1'), devMac, pkC, pkS, nc, ns));
      const code = String(new DataView(h.buffer, h.byteOffset, 4).getUint32(0, false) % 1000000).padStart(6, '0');
      notice(`请核对设备屏幕上的 6 位配对码：${code.slice(0, 3)} ${code.slice(3)}，并在设备侧键确认。`);
    } else notice('设备处于统一齿轮救援态：请在 15 秒内短按一次设备电源键确认配对…');
    let st = await exch(cat(new Uint8Array([0x24]), new Uint8Array(8), (await hmac256(kConf, cat(bleEnc.encode('PAIR-C2S'), nc, ns))).subarray(0, 16))); chk(st);
    const dl = Date.now() + 35000;
    while (st.length === 2 && st[0] === 0x25 && st[1] === 1) { if (Date.now() > dl) throw Error('配对确认超时'); st = await nextAuth(1000); chk(st); }
    const bid = st.subarray(2, 10), tagS = st.subarray(10, 26);
    if (!u8eq((await hmac256(kConf, cat(bleEnc.encode('PAIR-S2C'), bid, nc, ns))).subarray(0, 16), tagS)) throw Error('PAIR 确认校验失败');
    bonds[devId] = { device_id: devId, bond_id: hexOf(bid), ltk: hexOf(ltk), alias: hello.alias || '', default_name: hello.default_name || '' };
    saveBonds(bonds);
    return makeCipher(kC2s, kS2c, salt);
  }
  function isOpenSbiFit(data) {
    if (data.length < 40) return false;
    const header = new DataView(data.buffer, data.byteOffset, data.byteLength);
    return header.getUint32(0) === 0xd00dfeed &&
           header.getUint32(4) === data.length &&
           new TextDecoder().decode(data.subarray(0, 512)).includes('ePass Next OpenSBI\0');
  }
  function notice(text) { $('notice').textContent = text; }
  function controls() { $('connect').disabled = busy || Boolean(httpToken); for (const id of ['wifiSta','wifiAp','wifiStop']) $(id).disabled = busy || !device?.gatt.connected; $('start').disabled = busy || !connected(); $('abort').disabled = !abortable || cancelled; $('boot').disabled = busy || !completed || !connected(); }
  function crc32(bytes) { let crc = 0xffffffff; for (const byte of bytes) { crc ^= byte; for (let i = 0; i < 8; i++) crc = (crc >>> 1) ^ (0xedb88320 & -(crc & 1)); } return (crc ^ 0xffffffff) >>> 0; }
  function frame(op, session, seq, offset, payload = new Uint8Array()) {
    if (payload.length > 2016) throw Error('帧载荷过长');
    const packet = new Uint8Array(2052), view = new DataView(packet.buffer);
    [MAGIC, op, session, seq, offset, payload.length, 0, 0].forEach((v, i) => view.setUint32(i * 4, v, true));
    packet.set(payload, 32); view.setUint32(2048, crc32(packet.subarray(0, 2048)), true); return packet;
  }
  async function bind() { const server = await device.gatt.connect(), service = await server.getPrimaryService(uuid(1)); bleCipher = await authBle(service); chars = {}; for (const n of [4,6,7]) chars[n] = await service.getCharacteristic(uuid(n)); }
  async function read() {
    if (httpToken) return decodeStatus(new DataView(await request('/v1/status')));
    const pt = await bleCipher.open(7, await chars[7].readValue(), false);
    return decodeStatus(new DataView(pt.buffer, pt.byteOffset, pt.byteLength));
  }
  function decodeStatus(data) {
    if (data.byteLength !== 32 || data.getUint32(0, true) !== MAGIC) throw Error('OTA 状态格式不兼容');
    const s = {}; ['magic','session','seq','consumed','durable','state','error','stage'].forEach((key,i) => s[key] = data.getUint32(i*4,true));
    if (s.error || s.state === 5) throw Error(`设备错误 ${s.error}，stage=${s.stage} seq=${s.seq}`);
    if (s.state > 5 || s.stage > 3 || s.durable > s.consumed) throw Error('OTA 状态字段错误');
    return s;
  }
  async function control(command) {
    if(httpToken) { const reply=new TextDecoder().decode(await request('/v1/control',command)); if(!reply.startsWith('OK ')) throw Error('设备未确认控制命令'); return reply.slice(3).trim(); }
    await chars[4].writeValueWithResponse(await bleCipher.seal(4, new TextEncoder().encode(command)));
    const deadline = Date.now()+60000;
    while (Date.now()<deadline) { const reply = new TextDecoder().decode(await bleCipher.open(4, await chars[4].readValue(), true)); if (reply.startsWith('OK ')) return reply.slice(3).trim(); if (/^(ERR|ERROR)/.test(reply)) throw Error(reply); await sleep(100); }
    throw Error(`${command} 控制回复超时`);
  }
  async function stage(expected) { const deadline = Date.now()+60000; while(Date.now()<deadline) { if(cancelled) throw Error('用户中止'); if((await read()).stage===expected) return; await sleep(100); } throw Error(`等待 stage ${expected} 超时`); }
  async function send(packet) {
    const v = new DataView(packet.buffer), op=v.getUint32(4,true), session=v.getUint32(8,true), seq=v.getUint32(12,true), expected=v.getUint32(16,true)+(op===11?v.getUint32(20,true):0);
    if(httpToken) return sendBatch([packet]);
    let sent=false; const deadline=Date.now()+60000;
    while(Date.now()<deadline) {
      if(cancelled) throw Error('用户中止');
      try {
        const s=await read();
        if(s.session===session && s.seq===seq) { if(s.consumed!==expected || (op===12 && s.state!==4)) throw Error('ACK 进度或 END 状态不符'); showProgress(s,session,seq); return s; }
        if(s.session===session && s.seq>seq) throw Error('设备序号超过当前帧');
        if(!sent && s.state!==2) {
          // 20 字节明文 + 20 字节 AEAD = 40 字节线缆帧，远低于认证后最小 MTU 128。
          for(let offset=0;offset<packet.length;offset+=16) { if(cancelled) throw Error('用户中止'); const bytes=packet.subarray(offset,offset+16), part=new Uint8Array(4+bytes.length); new DataView(part.buffer).setUint32(0,offset,true); part.set(bytes,4); await chars[6].writeValueWithResponse(await bleCipher.seal(6, part)); }
          sent=true;
        }
        await sleep(50);
      } catch(error) {
        if(device.gatt.connected || cancelled) throw error;
        notice('连接中断，重连后查询同一会话状态…'); await sleep(500); await bind(); const s=await read();
        if(s.session!==session) throw Error('会话已丢失，请重新开始，从偏移 0 重刷'); sent=s.state===2;
      }
    }
    throw Error(`等待 seq ${seq} ACK 超时；尚未确认成功`);
  }
  function checkPrefix(packets,s,complete=false) {
    const headers=packets.map(packet=>new DataView(packet.buffer,packet.byteOffset,packet.byteLength)), first=headers[0], last=headers[headers.length-1], start=first.getUint32(12,true);
    if(s.session!==first.getUint32(8,true) || s.seq<start-1 || s.seq>last.getUint32(12,true)) throw Error('HTTP ACK 会话或序号不符');
    const count=s.seq-start+1;
    if(complete && count!==packets.length) throw Error('HTTP 回复没有确认整个批次');
    const header=count?headers[count-1]:first, op=header.getUint32(4,true), expected=header.getUint32(16,true)+(count && op===11?header.getUint32(20,true):0);
    if(s.consumed!==expected || (count && op===12 && s.state!==4)) throw Error('ACK 进度或 END 状态不符');
    return count;
  }
  async function sendBatch(packets,limit=16) {
    if(packets.length<1 || packets.length>limit) throw Error(`HTTP 批次必须为 1..${limit} 帧`);
    const first=new DataView(packets[0].buffer), session=first.getUint32(8,true), seq=first.getUint32(12,true);
    packets.forEach((packet,i)=>{const view=new DataView(packet.buffer);if(packet.length!==2052 || view.getUint32(8,true)!==session || view.getUint32(12,true)!==seq+i || (packets.length>1 && view.getUint32(4,true)!==11)) throw Error('HTTP 批次必须为同会话连续 DATA 帧');});
    const deadline=Date.now()+180000;let recovering=false, pending=packets, confirmed=0;
    for(let attempt=0;attempt<3;attempt++) {
      if(cancelled) throw Error('用户中止');
      const remaining=deadline-Date.now();if(remaining<=0) break;
      let reply;
      try {
        if(recovering) {
          const current=decodeStatus(new DataView(await request('/v1/status',undefined,Math.min(60000,remaining)))), count=checkPrefix(packets,current);
          if(count<confirmed) throw Error('HTTP ACK 进度倒退');confirmed=count;
          if(count===packets.length) {showProgress(current,session,current.seq);return current;}
          pending=packets.slice(count);
        }
        const body=new Uint8Array(pending.length*2052);pending.forEach((packet,i)=>body.set(packet,i*2052));
        reply=await request('/v1/channels/ota',body,Math.min(60000,Math.max(1,deadline-Date.now())));
      }catch(error) {
        if(!error.retryable) throw error;
        if(attempt===2) throw Error('HTTP 批次重试耗尽；尚未确认，设备可能仍在处理');
        recovering=true;notice('HTTP 响应丢失，查询已确认进度后重传未确认帧');await sleep(Math.min(250,Math.max(0,deadline-Date.now())));continue;
      }
      const current=decodeStatus(new DataView(reply));checkPrefix(packets,current,true);showProgress(current,session,current.seq);return current;
    }
    throw Error('HTTP 批次超时；尚未确认，设备可能仍在处理');
  }
  async function load(file,target) {
    if(!Object.hasOwn(limits,target) || !file || file.size<1 || file.size>limits[target]) throw Error('请选择文件，且大小不得超过目标限制');
    if(target===2 && file.size % (128<<10)) throw Error('rootfs UBI 镜像必须按 128 KiB 对齐');
    const data=new Uint8Array(await file.arrayBuffer());
    if(data.length!==file.size) throw Error('文件读取不完整，请重新选择文件');
    if(target===7) {
      if(data.length<288 || data[0]!==0xe9) throw Error('BMC 固件必须是至少 288 字节、以 E9 开头的 ESP raw app 镜像');
      const tag=bleDec.decode(data.subarray(288,296));
      if(tag==='EPN-MIG2' || (data.length>LEGACY_SLOT && tag!=='EPN-LAY2'))
        throw Error('BMC 固件与设备分区布局不兼容，已停止更新。');
    }
    if(target===3 && !isOpenSbiFit(data)) throw Error('请选择独立的 opensbi.itb');
    const hash=await sha256(data);
    return {data,hash};
  }

  async function checkBmcTarget(data) {
    const reply=httpToken ? bleDec.decode(await request('/v1/bmc/firmware')) : await control('device-info');
    const unknown='无法确认 BMC 分区布局，已停止更新。';
    let info;
    try { info=JSON.parse(reply); } catch { throw Error(unknown); }
    if(!info || typeof info!=='object' || Array.isArray(info) ||
       (Object.hasOwn(info,'bmc_migration') && info.bmc_migration!==0)) throw Error(unknown);
    if(info.committed || info.reboot_pending) throw Error('BMC 已提交或暂存状态未知，请先核对设备状态');
    // 旧版没有这两个字段。只缺一个字段不能确定布局。
    const legacy=!Object.hasOwn(info,'bmc_layout') && !Object.hasOwn(info,'bmc_slot_size');
    const layout=legacy ? 1 : info.bmc_layout, limit=legacy ? LEGACY_SLOT : info.bmc_slot_size;
    if(!(layout===1 && limit===LEGACY_SLOT) && !(layout===2 && limit===LARGE_SLOT)) throw Error(unknown);
    if(data.length>limit) throw Error('BMC 镜像超过设备的应用槽容量，已停止更新。');
    if(layout===2 && bleDec.decode(data.subarray(288,296))!=='EPN-LAY2')
      throw Error('BMC 固件与设备分区布局不兼容，已停止更新。');
  }
  async function imageBatchLimit(target) {
    if(target===7) return 1;
    if(!httpToken || ![1,2,3,5].includes(target)) return 16;
    try {
      const raw=await request('/v1/capabilities');
      const caps=JSON.parse(new TextDecoder().decode(raw));
      const limit=caps?.ota_fast_batch;
      return Number.isInteger(limit) && limit>=1 && limit<=128 ? limit : 16;
    } catch(error) {
      if(error instanceof SyntaxError || [404,405].includes(error.status)) return 16;
      throw error;
    }
  }

  async function upload(image,target) {
    const {data,hash}=image; let session=0; while(!session) session=crypto.getRandomValues(new Uint32Array(1))[0];
    $('received').max=$('durable').max=data.length; $('received').value=$('durable').value=0;
    const payload=new Uint8Array(40), view=new DataView(payload.buffer); view.setUint32(0,data.length,true); view.setUint32(4,target,true); payload.set(hash,8);
    await send(frame(10,session,1,0,payload)); let seq=2;
    const limit=await imageBatchLimit(target);
    let batch=[];
    for(let offset=0;offset<data.length;offset+=2016) {
      const packet=frame(11,session,seq++,offset,data.subarray(offset,offset+2016));
      if(httpToken) {batch.push(packet);if(batch.length===limit){await sendBatch(batch,limit);batch=[];}} else await send(packet);
    }
    if(batch.length) await sendBatch(batch,limit);
    const end=await send(frame(12,session,seq,data.length));
    if(target!==5 && end.durable!==data.length) throw Error('END 持久化字节数不符');
    return session;
  }

  async function bmcStaged() {
    if(httpToken) {
      const status=JSON.parse(new TextDecoder().decode(await request('/v1/bmc/firmware')));
      if(typeof status?.staged!=='boolean' || status.committed!==false)
        throw Error('BMC 已提交或暂存状态未知，请先核对设备状态');
      return status.staged;
    }
    const fields=(await control('ota-status')).split(' ');
    const staged=fields.filter(field=>field.startsWith('bmc_staged='));
    if(!fields.includes('bmc_committed=0') || staged.length!==1 || !/^bmc_staged=[01]$/.test(staged[0]))
      throw Error('BMC 已提交或暂存状态未知，请先核对设备状态');
    return staged[0]==='bmc_staged=1';
  }

  async function commit(session, bmc) {
    notice('正在提交更新，提交期间无法中止…');
    try {
      await control('ota-finish');
    } catch(error) {
      // The device might already have committed before the final reply was lost.
      let reply='';
      try { reply=await control('ota-status'); } catch(_) {}
      const fields=new Set(reply.split(' '));
      if(!['session='+session,'pending=0','finished=1','bmc_committed='+Number(bmc)].every(key=>fields.has(key)))
        throw Error('提交结果未确认，请先检查设备状态，勿直接重传。'+error.message);
    }
    completed=true;
    completedBmc=bmc;
    notice('全部 END 已确认，更新已提交，尚未重启；可点击启动已更新系统。');
  }

  function showProgress(s,session,seq) { $('received').value=s.consumed; $('durable').value=s.durable; $('status').textContent=`session ${session.toString(16)} / seq ${seq}\n已接收 ${s.consumed} B\n已持久化 ${s.durable} B`; }
  async function request(path,body,timeoutMs=65000) {
    const controller=new AbortController(), timer=setTimeout(()=>controller.abort(),timeoutMs);
    try {
      const response=await fetch(path,{method:body===undefined?'GET':'POST',body,headers:{Authorization:`Bearer ${httpToken}`,'Content-Type':typeof body==='string'?'text/plain':'application/octet-stream'},signal:controller.signal,cache:'no-store',redirect:'error'});
      if(!response.ok) {const error=Error(`设备 HTTP ${response.status}；更新未确认`);error.status=response.status;error.retryable=response.status===504;throw error;}
      return await response.arrayBuffer();
    } catch(error) {if(error.name==='TypeError' || error.name==='AbortError') error.retryable=true;throw error;} finally { clearTimeout(timer); }
  }
  async function sha256(bytes) {
    if(crypto.subtle) return new Uint8Array(await crypto.subtle.digest('SHA-256',bytes));
    // 普通局域网 HTTP 没有 WebCrypto digest；本地摘要仍必须在开始刷写前完成。
    const k=[0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2];
    const h=new Uint32Array([0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19]), w=new Uint32Array(64);
    const padded=new Uint8Array(Math.ceil((bytes.length+9)/64)*64);padded.set(bytes);padded[bytes.length]=128;
    const view=new DataView(padded.buffer);view.setUint32(padded.length-8,Math.floor(bytes.length/0x20000000));view.setUint32(padded.length-4,(bytes.length*8)>>>0);
    const r=(x,n)=>(x>>>n)|(x<<(32-n));
    for(let offset=0;offset<padded.length;offset+=64) {
      for(let i=0;i<16;i++)w[i]=view.getUint32(offset+i*4);
      for(let i=16;i<64;i++) {const a=w[i-15],b=w[i-2];w[i]=w[i-16]+(r(a,7)^r(a,18)^(a>>>3))+w[i-7]+(r(b,17)^r(b,19)^(b>>>10));}
      let [a,b,c,d,e,f,g,j]=h;
      for(let i=0;i<64;i++){const t1=(j+(r(e,6)^r(e,11)^r(e,25))+((e&f)^(~e&g))+k[i]+w[i])>>>0,t2=((r(a,2)^r(a,13)^r(a,22))+((a&b)^(a&c)^(b&c)))>>>0;j=g;g=f;f=e;e=(d+t1)>>>0;d=c;c=b;b=a;a=(t1+t2)>>>0;}
      [a,b,c,d,e,f,g,j].forEach((v,i)=>h[i]=(h[i]+v)>>>0);
    }
    const out=new Uint8Array(32), result=new DataView(out.buffer);h.forEach((v,i)=>result.setUint32(i*4,v));return out;
  }
  const hexUtf8=text=>Array.from(new TextEncoder().encode(text),b=>b.toString(16).padStart(2,'0')).join('');
  async function wifiStart(ap) {
    busy=true;controls();
    try {
      if(!device?.gatt.connected) throw Error('请先通过蓝牙连接 BMC');
      const ssid=$('wifiSsid').value, password=$('wifiPassword').value, encoder=new TextEncoder();
      if(!ap && (ssid.includes('\0') || password.includes('\0'))) throw Error('SSID 和密码不能包含 NUL');
      if(!ap && (encoder.encode(ssid).length<1 || encoder.encode(ssid).length>32 || (password && (encoder.encode(password).length<8 || encoder.encode(password).length>63)))) throw Error('SSID 必须为 1..32 UTF-8 字节；密码为空或 8..63 字节');
      await control(ap?'wifi-ap':`wifi-sta ${hexUtf8(ssid)} ${hexUtf8(password)||'-'}`);
      $('wifiPassword').value='';notice('正在启动 Wi-Fi…'); const deadline=Date.now()+60000;
      while(Date.now()<deadline) {
        const info=JSON.parse(await control('wifi-status'));
        if(info.state==='ready') {
          if(!info.url || !info.token) throw Error('Wi-Fi 回复缺少地址或令牌');
          const destination=new URL(info.url);
          if(destination.protocol!=='http:' || destination.username || destination.password || destination.search || destination.hash || destination.pathname!=='/') throw Error('Wi-Fi 地址格式错误');
          $('wifiInfo').textContent=`${info.mode} · ${info.ssid} · ${info.ip}`;
          $('apPassword').value=info.ap_password||'';
          const link=$('wifiOpen');link.href=destination.href+'#token='+encodeURIComponent(info.token);link.hidden=false;
          notice(ap?'热点已开启。请在系统 Wi-Fi 设置中连接此热点，再打开上传页。':'已接入现有 Wi-Fi。请让电脑处于可访问此设备的网络，再打开上传页。');return;
        }
        if(info.state==='error' || info.error) throw Error(`Wi-Fi 失败：${info.error||'unknown'}`);
        await sleep(500);
      }
      throw Error('等待 Wi-Fi 超时');
    }catch(e){notice(e.message);}finally{busy=false;controls();}
  }
  $('showApPassword').onclick=()=>{const field=$('apPassword');field.type=field.type==='password'?'text':'password';};
  $('wifiSta').onclick=()=>wifiStart(false);$('wifiAp').onclick=()=>wifiStart(true);
  $('wifiStop').onclick=async()=>{busy=true;controls();try{await control('wifi-stop');$('wifiOpen').hidden=true;$('wifiOpen').removeAttribute('href');$('apPassword').value='';$('wifiInfo').textContent='Wi-Fi 已停止';notice('Wi-Fi 已停止');}catch(e){notice(e.message);}finally{busy=false;controls();}};
  if(typeof location!=='undefined' && location.protocol==='http:') {
    const params=new URLSearchParams(location.hash.slice(1)), token=params.get('token');
    if(token) {httpToken=token;history.replaceState(null,'',location.pathname+location.search);notice('已接入设备 Wi-Fi 上传页；请选择更新镜像。');$('wifiSetup').hidden=true;}
  }
  $('connect').onclick=async()=>{ try { if(!navigator.bluetooth) throw Error('此浏览器不支持 Web Bluetooth，请使用支持的 Chrome / Edge'); device=await navigator.bluetooth.requestDevice({filters:[{services:[uuid(1)]}]}); device.addEventListener('gattserverdisconnected',()=>{bleCipher=null;notice('蓝牙已断开');controls();}); await bind(); await read(); notice('BMC 已连接'); } catch(e){notice(e.message);} finally{controls();} };
  $('start').onclick=async()=>{
    busy=true;cancelled=false;completed=false;completedBmc=false;controls();
    try {
      const target=Number($('target').value), image=await load($('file').files[0],target);
      const images=[{image,target}], seen=new Set([target]);
      for(const [id,extraTarget] of [['extraBoot',1],['extraRootfs',2],['extraOpensbi',3],['extraBmc',7]]) {const file=$(id).files[0];if(!file) continue;if(target===5 || seen.has(extraTarget)) throw Error('仅校验不能追加目标，且更新目标不能重复');images.push({image:await load(file,extraTarget),target:extraTarget});seen.add(extraTarget);}
      const bmc=images.find(entry=>entry.target===7), others=images.filter(entry=>entry.target!==7);
      const hex=Array.from(image.hash,b=>b.toString(16).padStart(2,'0')).join(''), expected=$('hash').value.trim().toLowerCase();
      if(expected && (!/^[0-9a-f]{64}$/.test(expected) || expected!==hex)) throw Error('预期 SHA256 与文件不符');
      if(bmc) await checkBmcTarget(bmc.image.data);
      notice(`SHA256 ${hex} · 正在进入更新模式`);
      let session, nandCommand='ota';
      if(!bmc && target!==5 && await bmcStaged()) {
        notice('仅更新系统，正在清除上轮未提交的 BMC 暂存…');
        await control('ota-abort');
        if(await bmcStaged()) throw Error('上轮 BMC 暂存未清除，停止更新');
      }
      abortable=true;
      controls();
      if(bmc) {
        const reply=await control('ota-bmc');
        await stage(3);
        notice('正在写入 BMC 备用槽，END 后暂存，不切槽、不重启');
        session=await upload(bmc.image,7);
        if(others.length && reply.split(' ').includes('combine=1')) {
          const mask=others.reduce((bits,entry)=>bits | (1<<(entry.target-1)),0);
          nandCommand=`ota-combine ${session.toString(16).padStart(8,'0')} ${mask} ${hexOf(bmc.image.hash)}`;
        }
      }
      if(others.length && !cancelled) {
        await control(nandCommand);
        await stage(2);
        for(const entry of others) {
          notice(`正在传输目标 ${entry.target}，共 ${images.length} 个镜像`);
          session=await upload(entry.image,entry.target);
        }
      }
      // Honour a click received while the last END was still in flight.
      // No more images remain, so freeze cancellation before the next await.
      if(cancelled) throw Error('用户中止');
      abortable=false;
      controls();
      if(!bmc && target!==5) {
        notice('正在核对更新目标，无法中止…');
        if(await bmcStaged()) throw Error('设备出现本轮未选择的 BMC 暂存，停止提交');
      }
      if(target!==5) await commit(session,Boolean(bmc)); else notice('END 已确认，传输及 SHA256 校验通过；未写入 NAND，保持更新模式。');
    } catch(e){notice(`更新未完成：${e.message}`);} finally{
      abortable=false;controls();
      if(cancelled && !completed && connected()) { try{await control('ota-abort');notice('已中止，设备保持更新状态');}catch(e){notice(e.message);} }
      cancelled=false;busy=false;controls();
    }
  };
  $('abort').onclick=()=>{if(!abortable || cancelled) return;cancelled=true;controls();notice('正在停止发送…');};
  $('boot').onclick=async()=>{busy=true;controls();try{await control(completedBmc?'ota-reboot':'boot');completed=false;notice('启动命令已确认；请重新连接设备验证新固件运行状态');}catch(e){notice(e.message);}finally{busy=false;controls();}};
  controls();
})();
