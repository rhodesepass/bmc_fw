'use strict';
const assert=require('assert'),fs=require('fs'),vm=require('vm'),crypto=require('crypto'),path=require('path');
const elements=new Map(), el=id=>{if(!elements.has(id)) elements.set(id,{value:'',files:[],hidden:false,removeAttribute(name){delete this[name];}});return elements.get(id);};
let httpReply, cleared=false, fetched=[];
const context={document:{getElementById:el},navigator:{},crypto:{getRandomValues:a=>crypto.webcrypto.getRandomValues(a)},TextEncoder,TextDecoder,DataView,Uint8Array,Uint32Array,Set,Date,Error,Promise,Number,Array,Math,URL,URLSearchParams,AbortController,setTimeout,clearTimeout,
location:{protocol:'http:',hash:'#token=secret-token',pathname:'/',search:''},history:{replaceState:()=>{cleared=true;}},
fetch:async(url,options)=>{fetched.push([url,options]);return {ok:true,arrayBuffer:async()=>httpReply};}};
vm.createContext(context);
const source=fs.readFileSync(path.join(__dirname,'../web/ota.js'),'utf8').replace('  controls();\n})();','  controls();globalThis.api={sha256,send,sendBatch,frame,upload,control,load};\n})();');
vm.runInContext(source,context);
function ack(session,seq,consumed,state=3,durable=0,stage=2){const b=new ArrayBuffer(32),v=new DataView(b);[0x31555042,session,seq,consumed,durable,state,0,stage].forEach((n,i)=>v.setUint32(i*4,n,true));return b;}
(async()=>{
assert(cleared);assert(el('wifiSetup').hidden);assert.equal(el('start').disabled,false);
const fileOf=size=>({size,arrayBuffer:async()=>new Uint8Array(size).buffer});
for(const size of [0,1,3,4,5,63487,63488,63489,63492]) await assert.rejects(context.api.load(fileOf(size),6));
await assert.rejects(context.api.load(fileOf(4),7));
const bmcFile=(size,tag='')=>({size,arrayBuffer:async()=>{
  const bytes=new Uint8Array(size);bytes[0]=0xe9;
  if(tag) bytes.set(new TextEncoder().encode(tag),288);
  return bytes.buffer;
}});
for(const size of [288,1536<<10]) assert.equal((await context.api.load(bmcFile(size),7)).data.length,size);
for(const size of [287,(1536<<10)+1]) await assert.rejects(context.api.load(bmcFile(size),7));
await assert.rejects(context.api.load(bmcFile(0x1e0001,'EPN-LAY2'),7));
await assert.rejects(context.api.load(bmcFile(4096,'EPN-MIG2'),7),/不兼容/);
await assert.rejects(context.api.load(fileOf(288),7));
for(const count of [0,1,3,55,56,63,64,65,1000,131072]){const bytes=Uint8Array.from({length:count},(_,i)=>i%251);assert.equal(Buffer.from(await context.api.sha256(bytes)).toString('hex'),crypto.createHash('sha256').update(bytes).digest('hex'));}
httpReply=ack(42,2,3);await context.api.send(context.api.frame(11,42,2,0,Uint8Array.from([1,2,3])));
assert.equal(fetched.length,1);assert.equal(fetched[0][0],'/v1/channels/ota');assert.equal(fetched[0][1].headers.Authorization,'Bearer secret-token');assert.equal(fetched[0][1].body.length,2052);assert.equal(fetched[0][1].redirect,'error');
for(const response of [ack(43,2,3),ack(42,3,3),ack(42,2,2),ack(42,2,3,5),new ArrayBuffer(0)]){httpReply=response;await assert.rejects(context.api.send(context.api.frame(11,42,2,0,Uint8Array.from([1,2,3]))));}
httpReply=ack(42,3,3,3);await assert.rejects(context.api.send(context.api.frame(12,42,3,3)),/END/);
let events=[];context.fetch=async(url,options)=>{events.push(url);if(url==='/v1/capabilities')return{ok:false,status:404};if(url==='/v1/channels/ota'){const v=new DataView(options.body.buffer),op=v.getUint32(4,true);return{ok:true,arrayBuffer:async()=>ack(v.getUint32(8,true),v.getUint32(12,true),v.getUint32(16,true)+(op===11?v.getUint32(20,true):0),op===12?4:3)}};throw Error('unexpected')};
await assert.rejects(context.api.upload({data:Uint8Array.from([1,2,3]),hash:new Uint8Array(32)},3),/持久化/);
await assert.rejects(context.api.upload({data:new Uint8Array(4),hash:new Uint8Array(32)},1),/持久化/);
let replay=[];const packet=context.api.frame(11,42,2,0,Uint8Array.from([1,2,3]));
context.fetch=async(url,options)=>{if(url==='/v1/status')return{ok:true,arrayBuffer:async()=>ack(42,1,0)};replay.push(Buffer.from(options.body));if(replay.length===1)throw new TypeError('response lost after ACK');return{ok:true,arrayBuffer:async()=>ack(42,2,3)}};
await context.api.send(packet);assert.equal(replay.length,2);assert(replay[0].equals(replay[1]));
for(const status of [401,409,504]) {replay=[];context.fetch=async(url,options)=>{if(url==='/v1/status')return{ok:true,arrayBuffer:async()=>ack(42,1,0)};replay.push(Buffer.from(options.body));return{ok:false,status}};await assert.rejects(context.api.send(packet));assert.equal(replay.length,status===504?3:1);for(const bytes of replay)assert(bytes.equals(Buffer.from(packet)));}
const second=context.api.frame(11,42,3,3,Uint8Array.from([4,5,6]));replay=[];
context.fetch=async(url,options)=>{if(url==='/v1/status')return{ok:true,arrayBuffer:async()=>ack(42,2,3)};replay.push(Buffer.from(options.body));if(replay.length===1)throw new TypeError('partial batch ACK');return{ok:true,arrayBuffer:async()=>ack(42,3,6)}};
await context.api.sendBatch([packet,second]);assert.equal(replay.length,2);assert(replay[0].equals(Buffer.concat([Buffer.from(packet),Buffer.from(second)])));assert(replay[1].equals(Buffer.from(second)));
for(const bad of [ack(43,2,3),ack(42,2,2),ack(42,4,6)]){context.fetch=async(url,options)=>{if(url==='/v1/status')return{ok:true,arrayBuffer:async()=>bad};throw new TypeError('lost')};await assert.rejects(context.api.sendBatch([packet,second]));}
let lengths=[],cap=undefined,probes=[];
context.fetch=async(url,options)=>{
  if(url==='/v1/capabilities'){
    assert.equal(options.method,'GET'); probes.push(lengths.length);
    return {ok:true,arrayBuffer:async()=>new TextEncoder().encode(JSON.stringify({ota_fast_batch:cap})).buffer};
  }
  const body=options.body, view=new DataView(body.buffer,body.byteLength-2052),op=view.getUint32(4,true),consumed=view.getUint32(16,true)+(op===11?view.getUint32(20,true):0);
  lengths.push(body.length/2052);
  return{ok:true,arrayBuffer:async()=>ack(view.getUint32(8,true),view.getUint32(12,true),consumed,op===12?4:3,consumed)};
};
await context.api.upload({data:new Uint8Array(2016*17+5),hash:new Uint8Array(32)},3);assert.deepEqual(lengths,[1,16,2,1]);
cap=128;lengths=[];
await context.api.upload({data:new Uint8Array(2016*130),hash:new Uint8Array(32)},5);
assert.deepEqual(lengths,[1,128,2,1]);assert.deepEqual(probes,[1,1]);
context.fetch=async(url,options)=>{if(url==='/v1/capabilities')return{ok:false,status:404};const view=new DataView(options.body.buffer,options.body.byteLength-2052),op=view.getUint32(4,true),consumed=view.getUint32(16,true)+(op===11?view.getUint32(20,true):0);return{ok:true,arrayBuffer:async()=>ack(view.getUint32(8,true),view.getUint32(12,true),consumed,op===12?4:3,op===12?consumed:0)}};
await context.api.upload({data:new Uint8Array(63488),hash:new Uint8Array(32)},1);
function setupUpdate(target,extra={}) {
  el('target').value=String(target);el('file').files=[target===7?bmcFile(288):fileOf(4)];el('hash').value='';
  for(const id of ['extraBoot','extraRootfs','extraOpensbi','extraBmc']) el(id).files=extra[id]?[extra[id]]:[];
}
let updateEvents=[],updateStage=0,updateTarget=0,failTarget=0;
let bmcInfo={staged:false,committed:false}, probesBmc=0;
context.fetch=async(url,options)=>{
  let reply;
  if(url==='/v1/bmc/firmware') {
    assert.equal(options.method,'GET');probesBmc++;
    if(bmcInfo===undefined) return {ok:false,status:503};
    reply=new TextEncoder().encode(JSON.stringify(bmcInfo)).buffer;
  }
  else if(url==='/v1/control') {const command=options.body;updateEvents.push(command);if(command==='ota-bmc')updateStage=3;if(command==='ota')updateStage=2;reply=new TextEncoder().encode('OK '+command).buffer;}
  else if(url==='/v1/status') reply=ack(0,0,0,0,0,updateStage);
  else if(url==='/v1/capabilities') reply=new TextEncoder().encode('{}').buffer;
  else {const view=new DataView(options.body.buffer,options.body.byteLength-2052),op=view.getUint32(4,true),consumed=view.getUint32(16,true)+(op===11?view.getUint32(20,true):0);
    if(op===10){updateTarget=view.getUint32(36,true);updateEvents.push('target'+updateTarget);}
    if(op===12){updateEvents.push('end'+updateTarget);if(updateTarget===failTarget)return{ok:false,status:409};}
    reply=ack(view.getUint32(8,true),view.getUint32(12,true),consumed,op===12?4:3,updateTarget===5?0:consumed,updateStage);
  }
  return{ok:true,arrayBuffer:async()=>reply};
};
setupUpdate(7);await el('start').onclick();
assert.equal(probesBmc,1);
assert.deepEqual(updateEvents,['ota-bmc','target7','end7','ota-finish']);assert.equal(el('boot').disabled,false);assert(el('notice').textContent.includes('尚未重启'));
await el('boot').onclick();assert.equal(updateEvents.at(-1),'ota-reboot');
updateEvents=[];setupUpdate(1,{extraBmc:bmcFile(288)});await el('start').onclick();
assert.deepEqual(updateEvents,['ota-bmc','target7','end7','ota','target1','end1','ota-finish']);await el('boot').onclick();assert.equal(updateEvents.at(-1),'ota-reboot');
updateEvents=[];setupUpdate(1);await el('start').onclick();await el('boot').onclick();assert.equal(updateEvents.at(-1),'boot');
const small={bmc_layout:1,bmc_slot_size:0x180000}, large={bmc_layout:2,bmc_slot_size:0x1e0000,bmc_migration:0};
for(const [info,file] of [[{},bmcFile(0x180001,'EPN-LAY2')],[small,bmcFile(0x180001,'EPN-LAY2')],
  [large,bmcFile(4096)],[large,bmcFile(4096,'EPN-MIG2')],[small,bmcFile(4096,'EPN-MIG2')],
  ...[null,[],undefined,{bmc_layout:0,bmc_slot_size:0x180000},{bmc_layout:2},{bmc_slot_size:0x180000},
    {...large,bmc_slot_size:0x180000},{...small,bmc_slot_size:0x1e0000},{...large,bmc_layout:'2'},
    {...large,bmc_migration:1},{...large,committed:true}].map(info=>[info,bmcFile(4096,'EPN-LAY2')])]) {
  bmcInfo=info;updateEvents=[];setupUpdate(1,{extraBmc:file});
  await el('start').onclick();
  assert.deepEqual(updateEvents,[]);assert.equal(el('boot').disabled,true);
  assert.match(el('notice').textContent,/更新未完成/);
}
for(const [info,size] of [[{},0x180000],[small,0x180000],[large,0x1e0000]]) {
  bmcInfo=info;updateEvents=[];setupUpdate(7);el('file').files=[bmcFile(size,'EPN-LAY2')];
  await el('start').onclick();
  assert.deepEqual(updateEvents,['ota-bmc','target7','end7','ota-finish']);
  assert.equal(el('durable').value,size);assert.equal(el('boot').disabled,false);
}
bmcInfo={staged:false,committed:false};
for(const [target,extras] of [[7,{extraBmc:bmcFile(288)}],[5,{extraBmc:bmcFile(288)}],[6,{}]]) {
  updateEvents=[];setupUpdate(target,extras);await el('start').onclick();assert.deepEqual(updateEvents,[]);assert.equal(el('boot').disabled,true);
}
updateEvents=[];failTarget=1;setupUpdate(7,{extraBoot:fileOf(4)});await el('start').onclick();assert(updateEvents.includes('end7'));assert(!updateEvents.includes('ota-finish'));assert.equal(el('boot').disabled,true);
const bleElements=new Map(), bleEl=id=>{if(!bleElements.has(id))bleElements.set(id,{value:'',files:[],removeAttribute(name){delete this[name];}});return bleElements.get(id);};
let commands=[],response='';const ready={mode:'sta',state:'ready',ssid:'网络',ip:'192.0.2.1',url:'http://192.0.2.1',token:'session-secret',ap_password:''};
const webcrypto=crypto.webcrypto, enc=new TextEncoder(), dec=new TextDecoder();
const cat=(...a)=>{const o=new Uint8Array(a.reduce((s,x)=>s+x.length,0));let p=0;for(const x of a){o.set(x,p);p+=x.length;}return o;};
const le32=n=>{const b=new Uint8Array(4);new DataView(b.buffer).setUint32(0,n>>>0,true);return b;};
const hmac256=async(k,m)=>new Uint8Array(await webcrypto.subtle.sign('HMAC',await webcrypto.subtle.importKey('raw',k,{name:'HMAC',hash:'SHA-256'},false,['sign']),m));
const hkdf256=async(salt,ikm,info,len)=>{const prk=await hmac256(salt,ikm);const out=[];let prev=new Uint8Array(0),tot=0,c=1;while(tot<len){prev=await hmac256(prk,cat(prev,info,new Uint8Array([c++])));out.push(prev);tot+=prev.length;}return cat(...out).subarray(0,len);};
const devMac=Uint8Array.from([2,0,0,0,0x12,0x34]), bondId=Uint8Array.from([1,2,3,4,5,6,7,8]);
let authListeners=[], authReply=enc.encode(JSON.stringify({v:1,id:'020000001234',model:'ePass NEXT',name:'',pairable:true,rescue:true,app_ready:false}));
let srvKey=null, srvSalt=null, srvC2s=null, srvS2c=null, hs={}, c2sSeq={4:0,6:0}, s2cSeq={4:0,7:0}, ctrlSealed=null;
const sealS2c=async(id,pt)=>{const q=++s2cSeq[id], s=le32(q), iv=cat(new Uint8Array([1,id,0,0]),srvSalt,s), aad=cat(new Uint8Array([1,id]),s);const ct=new Uint8Array(await webcrypto.subtle.encrypt({name:'AES-GCM',iv,additionalData:aad,tagLength:128},srvS2c,pt));return cat(s,ct);};
const openC2s=async(id,raw)=>{const p=new Uint8Array(raw.buffer||raw,raw.byteOffset||0,raw.byteLength), q=new DataView(p.buffer,p.byteOffset,4).getUint32(0,true);assert.equal(q,++c2sSeq[id]);const s=le32(q), iv=cat(new Uint8Array([0,id,0,0]),srvSalt,s), aad=cat(new Uint8Array([0,id]),s);return new Uint8Array(await webcrypto.subtle.decrypt({name:'AES-GCM',iv,additionalData:aad,tagLength:128},srvC2s,p.subarray(4)));};
const emitAuth=b=>{authReply=b;for(const fn of authListeners)fn({target:{value:new DataView(b.buffer,b.byteOffset,b.byteLength)}});};
const chars={
  10:{
    addEventListener:(t,fn)=>{if(t==='characteristicvaluechanged')authListeners.push(fn);},
    removeEventListener:(t,fn)=>{authListeners=authListeners.filter(x=>x!==fn);},
    startNotifications:async()=>{},
    readValue:async()=>new DataView(authReply.buffer,authReply.byteOffset,authReply.byteLength),
    writeValueWithResponse:async raw=>{
      const p=new Uint8Array(raw.buffer||raw,raw.byteOffset||0,raw.byteLength), op=p[0];
      if(op===0x20){const mode=p[2], pkC=p.subarray(3,68), kp=await webcrypto.subtle.generateKey({name:'ECDH',namedCurve:'P-256'},true,['deriveBits']);const pkS=new Uint8Array(await webcrypto.subtle.exportKey('raw',kp.publicKey)), ns=Uint8Array.from({length:16},(_,i)=>i+1);const cmt=new Uint8Array(await webcrypto.subtle.digest('SHA-256',cat(enc.encode('epass-ble-commit-v1'),pkS,pkC,ns)));hs={mode,pkC,kp,pkS,ns};emitAuth(cat(new Uint8Array([0x21,mode]),pkS,cmt));}
      else if(op===0x22){hs.nc=p.subarray(1,17);emitAuth(cat(new Uint8Array([0x23]),hs.ns));}
      else if(op===0x24){const peer=await webcrypto.subtle.importKey('raw',hs.pkC,{name:'ECDH',namedCurve:'P-256'},false,[]);const z=new Uint8Array(await webcrypto.subtle.deriveBits({name:'ECDH',public:peer},hs.kp.privateKey,256));const okm=await hkdf256(cat(hs.nc,hs.ns),z,cat(enc.encode('epass-ble-pair-v1'),new Uint8Array([hs.mode]),devMac,hs.pkC,hs.pkS),100);srvC2s=await webcrypto.subtle.importKey('raw',okm.subarray(32,48),'AES-GCM',false,['decrypt']);srvS2c=await webcrypto.subtle.importKey('raw',okm.subarray(48,64),'AES-GCM',false,['encrypt']);const kConf=okm.subarray(64,96);srvSalt=okm.subarray(96,100);const tagS=(await hmac256(kConf,cat(enc.encode('PAIR-S2C'),bondId,hs.nc,hs.ns))).subarray(0,16);emitAuth(cat(new Uint8Array([0x25,0]),bondId,tagS));}
    }
  },
  4:{writeValueWithResponse:async data=>{const command=dec.decode(await openC2s(4,data));commands.push(command);response='OK '+(command==='wifi-status'?JSON.stringify(ready):'starting');ctrlSealed=await sealS2c(4,enc.encode(response));},readValue:async()=>new DataView(ctrlSealed.buffer,ctrlSealed.byteOffset,ctrlSealed.byteLength)},
  7:{readValue:async()=>{const s=await sealS2c(7,new Uint8Array(ack(0,0,0)));return new DataView(s.buffer,s.byteOffset,s.byteLength);}},
  6:{}
};
const storage=new Map(), localStorage={getItem:k=>storage.get(k)??null,setItem:(k,v)=>storage.set(k,String(v))};
const device={addEventListener:()=>{},gatt:{connected:true,connect:async()=>({getPrimaryService:async()=>({getCharacteristic:async u=>chars[parseInt(u.slice(6,8),16)]})})}};
const bleContext={...context,crypto:webcrypto,Map,localStorage,document:{getElementById:bleEl},navigator:{bluetooth:{requestDevice:async()=>device}},location:{protocol:'https:',hash:'',pathname:'/',search:''}};
vm.createContext(bleContext);vm.runInContext(source,bleContext);await bleEl('connect').onclick();
bleEl('wifiSsid').value='网络';bleEl('wifiPassword').value='';await bleEl('wifiSta').onclick();
assert.deepEqual(commands,['wifi-sta e7bd91e7bb9c -','wifi-status']);assert.equal(bleEl('wifiOpen').href,'http://192.0.2.1/#token=session-secret');assert.equal(bleEl('wifiOpen').hidden,false);
commands=[];ready.mode='ap';ready.ap_password='random-pass';await bleEl('wifiAp').onclick();assert.deepEqual(commands,['wifi-ap','wifi-status']);assert.equal(bleEl('apPassword').value,'random-pass');assert(bleEl('notice').textContent.includes('系统 Wi-Fi 设置'));
await bleEl('wifiStop').onclick();assert.equal(bleEl('wifiOpen').href,undefined);assert.equal(bleEl('apPassword').value,'');
console.log('HTTP 浏览器：SHA-256 回退、令牌、ACK、END 持久化边界 + BLE 加密握手通过');
})().catch(e=>{console.error(e);process.exitCode=1;});
