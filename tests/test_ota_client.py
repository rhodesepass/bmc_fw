import hashlib
import importlib.util
import struct
import unittest
import tempfile
import shutil
import subprocess
import types
from unittest.mock import AsyncMock, Mock, patch
import zlib
from pathlib import Path

spec = importlib.util.spec_from_file_location('bmc_ota', Path(__file__).resolve().parents[1] / 'tools/bmc_ota.py')
ota = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ota)


class ProtocolTests(unittest.TestCase):
    def test_bmc_image_and_stage_boundaries(self):
        self.assertEqual(ota.TARGETS['bmc'], 7)
        for size in (288, 0x180000, 0x1e0000):
            ota.validate_image(b'\xe9' + bytes(size - 1), 7)
        for data in (b'', b'\xe9' + bytes(286), bytes(288), b'\xe9' + bytes(0x1e0000)):
            with self.assertRaises(ValueError):
                ota.validate_image(data, 7)
        self.assertEqual(ota.status(struct.pack('<8I', ota.MAGIC, 1, 1, 288, 288, 4, 0, 3))['stage'], 3)

    def test_removed_touch_target(self):
        self.assertNotIn("touch", ota.TARGETS)
        with self.assertRaises(ValueError):
            list(ota.image_frames(bytes(4),6,42))

    def test_frame_stream_and_fragment_reassembly(self):
        data = bytes(range(256)) * 20
        packets = list(ota.image_frames(data, 5, 123))
        received = bytearray()
        for seq, packet in enumerate(packets, 1):
            self.assertEqual(len(packet), 2052)
            self.assertEqual(zlib.crc32(packet[:2048]), struct.unpack_from('<I', packet, 2048)[0])
            magic, op, session, actual_seq, offset, length, _, _ = struct.unpack_from('<8I', packet)
            self.assertEqual((magic, session, actual_seq), (ota.MAGIC, 123, seq))
            rebuilt = bytearray()
            for part in ota.fragments(packet):
                self.assertLessEqual(len(part), 20)
                self.assertEqual(struct.unpack_from('<I', part)[0], len(rebuilt))
                rebuilt.extend(part[4:])
            self.assertEqual(rebuilt, packet)
            if op == 11:
                self.assertEqual(offset, len(received))
                received.extend(packet[32:32 + length])
        self.assertEqual(received, data)
        self.assertEqual(struct.unpack_from('<I', packets[-1], 4)[0], 12)

    def test_reject_invalid_inputs(self):
        for target, data in [(0, b'x'), (4, b''), (3, bytes((1 << 20) + 1))]:
            with self.assertRaises(ValueError):
                list(ota.image_frames(data, target, 1))
        with self.assertRaises(ValueError):
            ota.status(bytes(32))
        with self.assertRaises(ValueError):
            ota.status(struct.pack('<8I', ota.MAGIC, 1, 1, 0, 1, 3, 0, 2))


class FakeClient:
    is_connected = True

    def __init__(self, complete=True):
        self.s = [ota.MAGIC, 0, 0, 0, 0, 0, 0, 2]
        self.buffer = bytearray()
        self.writes = 0
        self.complete = complete

    async def read_gatt_char(self, uuid):
        return struct.pack('<8I', *self.s)

    async def write_gatt_char(self, uuid, part, response):
        self.writes += 1
        offset = struct.unpack_from('<I', part)[0]
        if offset == 0:
            self.buffer.clear()
        assert offset == len(self.buffer)
        self.buffer.extend(part[4:])
        if len(self.buffer) == 2052:
            _, op, session, seq, offset, length, _, _ = struct.unpack_from('<8I', self.buffer)
            self.s = [ota.MAGIC, session, seq, offset + (length if op == 11 else 0), 0, 4 if op == 12 and self.complete else 3, 0, 2]


class UploadTests(unittest.IsolatedAsyncioTestCase):
    async def test_opensbi_end_requires_full_durability(self):
        for cls in (ota.Uploader, ota.HttpUploader):
            for durable in (0, 4):
                uploader = object.__new__(cls)
                uploader.progress = lambda _: None
                async def limit(target):
                    return 16
                uploader.image_batch_limit = limit
                async def send(packet):
                    return {'durable': durable}
                uploader.send = send
                uploader.send_batch = lambda packets: send(packets[-1])
                if durable:
                    await uploader.upload(b'SBI!', 3)
                else:
                    with self.assertRaisesRegex(RuntimeError, '持久化'):
                        await uploader.upload(b'SBI!', 3)

    async def test_complete_and_duplicate_ack(self):
        client = FakeClient()
        uploader = ota.Uploader(client, timeout=1, progress=lambda _: None)
        packets = list(ota.image_frames(b'abc', 5, 42))
        for packet in packets:
            await uploader.send(packet)
        writes = client.writes
        await uploader.send(packets[-1])
        self.assertEqual(client.writes, writes)

    async def test_disconnect_after_device_ack_queries_before_resend(self):
        class DisconnectAfterAck(FakeClient):
            dropped = False

            async def connect(self):
                self.is_connected = True

            async def write_gatt_char(self, *args, **kwargs):
                await super().write_gatt_char(*args, **kwargs)
                if len(self.buffer) == 2052 and not self.dropped:
                    self.dropped = True
                    self.is_connected = False
                    raise RuntimeError('模拟 BLE 链路断开')

        client = DisconnectAfterAck()
        uploader = ota.Uploader(client, timeout=2, progress=lambda _: None)
        packet = next(ota.image_frames(b'abc', 5, 42))
        await uploader.send(packet)
        self.assertEqual(client.writes, len(list(ota.fragments(packet))))

    async def test_att_write_is_not_completion(self):
        client = FakeClient(complete=False)
        uploader = ota.Uploader(client, timeout=1, progress=lambda _: None)
        with self.assertRaisesRegex(RuntimeError, 'END'):
            for packet in ota.image_frames(b'abc', 5, 42):
                await uploader.send(packet)


class TransactionTests(unittest.IsolatedAsyncioTestCase):
    async def test_bmc_preflight_rejects_before_maintenance_or_upload(self):
        small = b"\xe9" + bytes(287)
        tagged = small + b"EPN-LAY2"
        large = tagged.ljust(0x180001, b"\xff")
        known = {"bmc_layout": 2, "bmc_slot_size": 0x1e0000}
        for info, data in (({}, large), (known, small), (known, small + b"EPN-MIG2"),
                           (dict(known, bmc_migration=1), tagged), (dict(known, bmc_layout=0), tagged),
                           (dict(known, bmc_slot_size=0x180000), tagged), ({"bmc_layout": 2}, large)):
            with self.subTest(info=info, size=len(data)):
                ble = ota.Uploader(None)
                ble.control = AsyncMock(return_value=ota.json.dumps(info))
                with self.assertRaises(ValueError):
                    await ota.update_transaction(ble, types.SimpleNamespace(boot=False), [(data,7),(b'fit',1)])
                ble.control.assert_awaited_once_with("device-info")
                http = ota.HttpUploader("http://127.0.0.1", "test")
                self.addCleanup(http.close)
                http.request = AsyncMock(return_value=ota.json.dumps(info).encode())
                with self.assertRaises(ValueError):
                    await ota.update_transaction(http, types.SimpleNamespace(boot=False), [(data,7),(b'fit',1)])
                http.request.assert_awaited_once_with("GET","/v1/bmc/firmware")
        for info, data in (({}, small), ({}, tagged), (known, large)):
            ota.esp.validate_reported_target(data, info)

    async def test_bmc_mixed_transaction_order_and_failure(self):
        for targets in ((7,), (1, 3, 7)):
            for fail_target in (None, *targets, 'ota-finish'):
                events = []
                class Updater:
                    check_bmc = AsyncMock()
                    async def control(self, command):
                        events.append(command)
                        if command == fail_target:
                            raise RuntimeError('failed')
                    async def wait_stage(self, stage):
                        events.append(('stage', stage))
                    async def upload(self, data, target):
                        events.append(('image', target))
                        if target == fail_target:
                            raise RuntimeError('failed')
                operation = ota.update_transaction(Updater(), types.SimpleNamespace(boot=True), [(b'image', target) for target in targets])
                if fail_target is not None:
                    with self.assertRaisesRegex(RuntimeError, 'failed'):
                        await operation
                    self.assertNotIn('ota-reboot', events)
                    if fail_target != 'ota-finish':
                        self.assertNotIn('ota-finish', events)
                else:
                    await operation
                    expected = ['ota-bmc', ('stage', 3), ('image', 7)]
                    if len(targets) > 1:
                        expected += ['ota', ('stage', 2), ('image', 1), ('image', 3)]
                    self.assertEqual(events, expected + ['ota-finish', 'ota-reboot'])

    async def test_bmc_only_needs_no_fit_and_invalid_other_image_prevents_upload(self):
        with tempfile.TemporaryDirectory() as directory:
            bmc = Path(directory) / 'bmc.bin'
            touch = Path(directory) / 'touch.bin'
            bmc.write_bytes(b'\xe9' + bytes(287))
            touch.write_bytes(b'bad')
            args = types.SimpleNamespace(target='bmc', image=bmc, extra_images=[], sha256=None,
                                         boot=False, url='http://device', token='secret', timeout=1)
            with patch.object(ota, 'update_transaction') as transaction, patch.object(ota, 'HttpUploader'):
                await ota.run(args)
                self.assertEqual(transaction.call_args.args[2], [(bmc.read_bytes(), 7)])
                transaction.reset_mock()
                args.extra_images = [f'touch={touch}']
                with self.assertRaisesRegex(ValueError, '--image'):
                    await ota.run(args)
                transaction.assert_not_called()

    async def test_previous_bmc_stage_is_never_inherited_by_nand_only(self):
        for states, result in [([False, False], ['ota', 'ota-finish']),
                               ([True, False, False], ['ota-abort', 'ota', 'ota-finish']),
                               ([True, True], ['ota-abort']), ([False, True], ['ota'])]:
            with self.subTest(states=states):
                events = []
                uploader = ota.Uploader(None)
                async def control(command):
                    if command == 'ota-status':
                        return f'bmc_staged={int(states.pop(0))} bmc_committed=0'
                    events.append(command)
                uploader.control = control
                uploader.wait_stage = AsyncMock()
                uploader.upload = AsyncMock()
                operation = ota.update_transaction(uploader, types.SimpleNamespace(boot=False), [(b'fit', 1)])
                if 'ota-finish' in result:
                    await operation
                else:
                    with self.assertRaises(RuntimeError):
                        await operation
                self.assertEqual(events, result)
                self.assertFalse(states)

    async def test_combination_reply_binds_session_and_digest(self):
        for capable in (False, True):
            uploader = ota.HttpUploader('http://192.0.2.1', 'test')
            self.addCleanup(uploader.close)
            events = []
            async def request(method, path, body=None):
                if path == '/v1/bmc/firmware':
                    return b'{}'
                self.assertEqual(path, '/v1/control')
                events.append(body.decode())
                return b'OK ota-bmc: ESP_OK combine=1' if capable else b'OK ota-bmc: ESP_OK'
            uploader.request = request
            uploader.upload = AsyncMock(return_value=99)
            uploader.wait_stage = AsyncMock()
            await ota.update_transaction(uploader, types.SimpleNamespace(boot=False),
                                         [(b'bmc', 7), (b'boot', 1), (b'sbi', 3)])
            command = 'ota-combine 00000063 5 ' + hashlib.sha256(b'bmc').hexdigest() if capable else 'ota'
            self.assertEqual(events, ['ota-bmc', command, 'ota-finish'])

    async def test_http_stage_flags_are_required(self):
        uploader = ota.HttpUploader('http://192.0.2.1', 'test')
        self.addCleanup(uploader.close)
        for bad in (b'{}', b'{"staged":0,"committed":false}', b'{"staged":true,"committed":true}'):
            uploader.request = AsyncMock(return_value=bad)
            with self.assertRaises(RuntimeError):
                await uploader.bmc_staged()
        uploader.request = AsyncMock(return_value=b'{"staged":true,"committed":false}')
        self.assertTrue(await uploader.bmc_staged())

    async def test_opensbi_only_transaction_success_and_failure(self):
        for fail in (False, True):
            events = []
            class Updater:
                async def bmc_staged(self):
                    return False

                async def control(self, command):
                    events.append(command)
                async def wait_stage(self, stage):
                    events.append(('stage', stage))
                async def upload(self, data, target):
                    events.append(('image', target))
                    if target == 3 and fail:
                        raise RuntimeError('OpenSBI readback failed')
            args = types.SimpleNamespace(boot=False)
            if fail:
                with self.assertRaisesRegex(RuntimeError, 'OpenSBI'):
                    await ota.update_transaction(Updater(), args, [(b'SBI!', 3)])
                self.assertNotIn('ota-finish', events)
            else:
                await ota.update_transaction(Updater(), args, [(b'SBI!', 3)])
                self.assertEqual(events, ['ota', ('stage', 2), ('image', 3), 'ota-finish'])

    async def test_mtu_checked_before_ota_control(self):
        for negotiated, succeeds in ((23, False), (247, True)):
            events = []

            class Client:
                mtu_size = 23

                def __init__(self, *args, **kwargs):
                    self._backend = types.SimpleNamespace(_acquire_mtu=self.acquire)

                async def acquire(self):
                    events.append('mtu')
                    self.mtu_size = negotiated

                async def __aenter__(self):
                    return self

                async def __aexit__(self, *args):
                    pass

                async def write_gatt_char(self, uuid, data, response):
                    events.append(data.decode())
                    raise RuntimeError('reached control')

            with tempfile.TemporaryDirectory() as directory:
                args = types.SimpleNamespace(address='fake', timeout=1, att_payload=244)
                passthrough = types.SimpleNamespace(EncryptedBleClient=lambda raw, **_kw: raw)
                with patch.object(ota, 'load_images', return_value=[(b'test', 5)]), \
                        patch.object(ota, '_load_ble_session', return_value=passthrough), \
                        patch.dict('sys.modules', {'bleak': types.SimpleNamespace(BleakClient=Client)}):
                    with self.assertRaisesRegex(RuntimeError if succeeds else ValueError, 'reached control' if succeeds else '尚未开始 OTA'):
                        await ota.run(args)
                self.assertEqual(events, ['mtu', 'ota'] if succeeds else ['mtu'])

    async def test_multi_image_finishes_only_once(self):
        events = []

        class Client:
            def __init__(self, *args, **kwargs):
                pass

            async def __aenter__(self):
                return self

            async def __aexit__(self, *args):
                pass

        class Updater:
            async def bmc_staged(self):
                return False

            def __init__(self, *args):
                pass

            async def control(self, command):
                events.append(command)

            async def wait_stage(self, stage):
                events.append(('stage', stage))

            async def upload(self, data, target):
                events.append(('image', target))

        with tempfile.TemporaryDirectory() as directory:
            boot = Path(directory) / 'boot'
            rootfs = Path(directory) / 'rootfs'
            boot.write_bytes(b'boot')
            rootfs.write_bytes(bytes(128 << 10))
            args = types.SimpleNamespace(target=None, image=None, extra_images=[f'boot={boot}', f'rootfs={rootfs}'], sha256=None, boot=True, address='fake', timeout=1, att_payload=20)
            passthrough = types.SimpleNamespace(EncryptedBleClient=lambda raw, **_kw: raw)
            with patch.object(ota, '_load_ble_session', return_value=passthrough), \
                    patch.dict('sys.modules', {'bleak': types.SimpleNamespace(BleakClient=Client)}), patch.object(ota, 'Uploader', Updater):
                await ota.run(args)
            self.assertEqual(events, ['ota', ('stage', 2), ('image', 1), ('image', 2), 'ota-finish', 'boot'])
            rootfs.write_bytes(b'not aligned')
            with self.assertRaisesRegex(ValueError, '128 KiB'):
                ota.load_images(args)

    async def test_ble_and_wifi_provisioning_require_explicit_address(self):
        for route in ({}, {'wifi_sta': 'test-network'}, {'wifi_ap': True}):
            with self.subTest(route=route):
                client = Mock(side_effect=AssertionError('must not connect'))
                args = types.SimpleNamespace(address=None, **route)
                with patch.object(ota, 'load_images', return_value=[(b'app', 7)]), \
                        patch.dict('sys.modules', {'bleak': types.SimpleNamespace(BleakClient=client)}):
                    with self.assertRaisesRegex(ValueError, '--address'):
                        await ota.run(args)
                client.assert_not_called()

    async def test_http_session_does_not_require_ble_address(self):
        args = types.SimpleNamespace(url='http://192.0.2.1', token='test-token', timeout=1)
        images = [(b'app', 7)]
        client = Mock(side_effect=AssertionError('HTTP must not connect BLE'))
        updater = Mock()
        transaction = AsyncMock()
        with patch.object(ota, 'load_images', return_value=images), \
                patch.object(ota, 'HttpUploader', return_value=updater) as http, \
                patch.object(ota, 'update_transaction', transaction), \
                patch.dict('sys.modules', {'bleak': types.SimpleNamespace(BleakClient=client)}):
            await ota.run(args)
        http.assert_called_once_with(args.url, args.token, args.timeout)
        transaction.assert_awaited_once_with(updater, args, images)
        updater.close.assert_called_once_with()
        client.assert_not_called()


class CliTests(unittest.TestCase):
    def test_bmc_payload_limit_checked_before_run(self):
        for payload in (4, 245, 512):
            with patch('sys.argv', ['bmc_ota.py', 'verify', 'test.bin', '--att-payload', str(payload)]), patch.object(ota, 'run') as run:
                with self.assertRaises(SystemExit) as caught:
                    ota.main()
                self.assertEqual(caught.exception.code, 2)
                run.assert_not_called()
        with self.assertRaisesRegex(ValueError, '5..244'):
            ota.Uploader(FakeClient(), att_payload=245)

    def test_boot_needs_only_image(self):
        async def check(args):
            self.assertEqual(args.target, "boot")
        with patch('sys.argv', ['bmc_ota.py', 'boot', 'boot.bin']), patch.object(ota, 'run', check):
            ota.main()


class WebClientTests(unittest.TestCase):
    @unittest.skipUnless(shutil.which('node'), 'Node.js unavailable')
    def test_web_multi_image_mock_gatt(self):
        script = r"""
const fs=require('fs'), vm=require('vm'), assert=require('assert'), crypto=require('crypto');
const elements=new Map(), el=id=>{if(!elements.has(id))elements.set(id,{value:'',files:[],disabled:false});return elements.get(id);};
const bytesFile=data=>({size:data.length,arrayBuffer:async()=>Uint8Array.from(data).buffer});
el('target').value='1';el('file').files=[bytesFile(Buffer.from('boot'))];
el('extraRootfs').files=[bytesFile(Buffer.alloc(128*1024))];
const wc=crypto.webcrypto, enc=new TextEncoder(), dec=new TextDecoder();
const cat=(...a)=>{const o=new Uint8Array(a.reduce((s,x)=>s+x.length,0));let p=0;for(const x of a){o.set(x,p);p+=x.length;}return o;};
const le32=n=>{const b=new Uint8Array(4);new DataView(b.buffer).setUint32(0,n>>>0,true);return b;};
const hmac256=async(k,m)=>new Uint8Array(await wc.subtle.sign('HMAC',await wc.subtle.importKey('raw',k,{name:'HMAC',hash:'SHA-256'},false,['sign']),m));
const hkdf256=async(salt,ikm,info,len)=>{const prk=await hmac256(salt,ikm);const out=[];let prev=new Uint8Array(0),tot=0,c=1;while(tot<len){prev=await hmac256(prk,cat(prev,info,new Uint8Array([c++])));out.push(prev);tot+=prev.length;}return cat(...out).subarray(0,len);};
const devMac=Uint8Array.from([2,0,0,0,0x12,0x34]), bondId=Uint8Array.from([1,2,3,4,5,6,7,8]);
let authListeners=[], authReply=enc.encode(JSON.stringify({v:1,id:'020000001234',model:'ePass NEXT',name:'',pairable:true,rescue:true,app_ready:false}));
let srvSalt=null, srvC2s=null, srvS2c=null, hs={}, c2sSeq={4:0,6:0}, s2cSeq={4:0,7:0}, ctrlSealed=null;
const sealS2c=async(id,pt)=>{const q=++s2cSeq[id], s=le32(q), iv=cat(new Uint8Array([1,id,0,0]),srvSalt,s), aad=cat(new Uint8Array([1,id]),s);const ct=new Uint8Array(await wc.subtle.encrypt({name:'AES-GCM',iv,additionalData:aad,tagLength:128},srvS2c,pt));return cat(s,ct);};
const openC2s=async(id,raw)=>{const p=new Uint8Array(raw.buffer||raw,raw.byteOffset||0,raw.byteLength), q=new DataView(p.buffer,p.byteOffset,4).getUint32(0,true);assert.equal(q,++c2sSeq[id]);const s=le32(q), iv=cat(new Uint8Array([0,id,0,0]),srvSalt,s), aad=cat(new Uint8Array([0,id]),s);return new Uint8Array(await wc.subtle.decrypt({name:'AES-GCM',iv,additionalData:aad,tagLength:128},srvC2s,p.subarray(4)));};
const emitAuth=b=>{authReply=b;for(const fn of authListeners)fn({target:{value:new DataView(b.buffer,b.byteOffset,b.byteLength)}});};
let s=[0x31555042,0,0,0,0,0,0,2], assembly=Buffer.alloc(0), active=null, events=[], response='';
let deviceInfo={bmc_layout:2,bmc_slot_size:0x1e0000,bmc_migration:0};
const characteristics={
10:{
  addEventListener:(t,fn)=>{if(t==='characteristicvaluechanged')authListeners.push(fn);},
  removeEventListener:(t,fn)=>{authListeners=authListeners.filter(x=>x!==fn);},
  startNotifications:async()=>{},
  readValue:async()=>new DataView(authReply.buffer,authReply.byteOffset,authReply.byteLength),
  writeValueWithResponse:async raw=>{
    const p=new Uint8Array(raw.buffer||raw,raw.byteOffset||0,raw.byteLength), op=p[0];
    if(op===0x20){const mode=p[2], pkC=p.subarray(3,68), kp=await wc.subtle.generateKey({name:'ECDH',namedCurve:'P-256'},true,['deriveBits']);const pkS=new Uint8Array(await wc.subtle.exportKey('raw',kp.publicKey)), ns=Uint8Array.from({length:16},(_,i)=>i+1);const cmt=new Uint8Array(await wc.subtle.digest('SHA-256',cat(enc.encode('epass-ble-commit-v1'),pkS,pkC,ns)));hs={mode,pkC,kp,pkS,ns};emitAuth(cat(new Uint8Array([0x21,mode]),pkS,cmt));}
    else if(op===0x22){hs.nc=p.subarray(1,17);emitAuth(cat(new Uint8Array([0x23]),hs.ns));}
    else if(op===0x24){const peer=await wc.subtle.importKey('raw',hs.pkC,{name:'ECDH',namedCurve:'P-256'},false,[]);const z=new Uint8Array(await wc.subtle.deriveBits({name:'ECDH',public:peer},hs.kp.privateKey,256));const okm=await hkdf256(cat(hs.nc,hs.ns),z,cat(enc.encode('epass-ble-pair-v1'),new Uint8Array([hs.mode]),devMac,hs.pkC,hs.pkS),100);srvC2s=await wc.subtle.importKey('raw',okm.subarray(32,48),'AES-GCM',false,['decrypt']);srvS2c=await wc.subtle.importKey('raw',okm.subarray(48,64),'AES-GCM',false,['encrypt']);const kConf=okm.subarray(64,96);srvSalt=okm.subarray(96,100);const tagS=(await hmac256(kConf,cat(enc.encode('PAIR-S2C'),bondId,hs.nc,hs.ns))).subarray(0,16);emitAuth(cat(new Uint8Array([0x25,0]),bondId,tagS));}
  }
},
4:{writeValueWithResponse:async data=>{
  const cmd=dec.decode(await openC2s(4,data));
  response='OK '+(cmd==='device-info'?JSON.stringify(deviceInfo):cmd==='ota-status'?'bmc_staged=0 bmc_committed=0':cmd);
  events.push(cmd);
  if(cmd==='ota' || cmd==='ota-bmc')s=[0x31555042,0,0,0,0,0,0,cmd==='ota'?2:3];
  ctrlSealed=await sealS2c(4,enc.encode(response));
},readValue:async()=>new DataView(ctrlSealed.buffer,ctrlSealed.byteOffset,ctrlSealed.byteLength)},
7:{readValue:async()=>{const b=new ArrayBuffer(32),v=new DataView(b);s.forEach((n,i)=>v.setUint32(i*4,n,true));const out=await sealS2c(7,new Uint8Array(b));return new DataView(out.buffer,out.byteOffset,out.byteLength);}},
6:{writeValueWithResponse:async fragment=>{
  const plain=await openC2s(6,fragment);
  assert(plain.length<=20);const part=Buffer.from(plain),at=part.readUInt32LE();if(at===0)assembly=Buffer.alloc(0);assert.equal(at,assembly.length);assembly=Buffer.concat([assembly,part.subarray(4)]);
  if(assembly.length!==2052)return;
  const f=assembly,op=f.readUInt32LE(4),session=f.readUInt32LE(8),seq=f.readUInt32LE(12),offset=f.readUInt32LE(16),len=f.readUInt32LE(20);
  assert.equal(f.readUInt32LE(),0x31555042);
  if(op===10){assert.equal(seq,1);active={session,seq:1,total:f.readUInt32LE(32),target:f.readUInt32LE(36),hash:f.subarray(40,72),data:Buffer.alloc(0)};}
  else{assert.equal(session,active.session);assert.equal(seq,++active.seq);assert.equal(offset,active.data.length);if(op===11)active.data=Buffer.concat([active.data,f.subarray(32,32+len)]);else{assert.equal(op,12);assert.equal(active.data.length,active.total);assert(crypto.createHash('sha256').update(active.data).digest().equals(active.hash));events.push('END '+active.target);}}
  s=[0x31555042,session,seq,active.data.length,active.data.length,op===12?4:3,0,2];
}}
};
const storage=new Map(), localStorage={getItem:k=>storage.get(k)??null,setItem:(k,v)=>storage.set(k,String(v))};
const device={addEventListener:()=>{},gatt:{connected:true,connect:async()=>({getPrimaryService:async()=>({getCharacteristic:async uuid=>characteristics[parseInt(uuid.slice(6,8),16)]})})}};
const context={document:{getElementById:el},navigator:{bluetooth:{requestDevice:async()=>device}},crypto:wc,Map,localStorage,TextEncoder,TextDecoder,DataView,Uint8Array,Uint32Array,Set,Date,Error,Promise,Number,Array,setTimeout:fn=>{fn();},clearTimeout:()=>{},window:{addEventListener:()=>{}}};
vm.createContext(context);vm.runInContext(fs.readFileSync(process.argv[1],'utf8'),context);
(async()=>{
  await el('connect').onclick();await el('start').onclick();
  assert.deepEqual(events,['ota-status','ota','END 1','END 2','ota-status','ota-finish']);
  assert.equal(el('boot').disabled,false);assert(el('notice').textContent.includes('已提交'));
  events=[];el('extraRootfs').files=[];el('target').value='6';el('file').files=[bytesFile(Buffer.from('CH32'))];
  await el('start').onclick();assert.deepEqual(events,[]);assert(el('notice').textContent.includes('更新未完成'));
  const app=Buffer.alloc(512);app[0]=0xe9;
  el('target').value='1';el('file').files=[bytesFile(Buffer.from('boot'))];el('extraBmc').files=[bytesFile(app)];
  await el('start').onclick();
  assert.deepEqual(events,['device-info']);assert(el('notice').textContent.includes('不兼容'));
  events=[];app.write('EPN-MIG2',288);await el('start').onclick();
  assert.deepEqual(events,[]);assert(el('notice').textContent.includes('不兼容'));
  app.write('EPN-LAY2',288);await el('start').onclick();
  assert.deepEqual(events,['device-info','ota-bmc','END 7','ota','END 1','ota-finish']);
  for(const info of [{bmc_layout:1},{bmc_layout:0,bmc_slot_size:0x180000},{...deviceInfo,bmc_migration:1}]) {
    deviceInfo=info;events=[];await el('start').onclick();
    assert.deepEqual(events,['device-info']);assert.equal(el('boot').disabled,true);
  }
  events=[];deviceInfo={};app.fill(0,288);el('target').value='7';el('extraBmc').files=[];el('file').files=[bytesFile(app)];
  await el('start').onclick();
  assert.deepEqual(events,['device-info','ota-bmc','END 7','ota-finish']);
})().catch(e=>{console.error(e);process.exitCode=1;});
"""
        result = subprocess.run(['node', '-e', script, str(Path(__file__).resolve().parents[1] / 'web/ota.js')], capture_output=True, text=True, timeout=15)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == '__main__':
    unittest.main()
