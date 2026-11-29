// Mock-plugin test of native/shim-bluetooth.js: node test/shim-bluetooth.test.mjs (no phone needed).
import { readFileSync } from "node:fs";
const src = readFileSync(new URL("../native/shim-bluetooth.js", import.meta.url), "utf8");
const listeners = new Map(); const calls = [];
let inFlight = 0, maxInFlight = 0, scanDelay = 0, hangConnect = false, refuseOnce = false;
const SVC="9a1e0000-2b7e-4c1a-9b00-1a2b3c4d5e6f", CH="9a1e0003-2b7e-4c1a-9b00-1a2b3c4d5e6f", ST="9a1e0004-2b7e-4c1a-9b00-1a2b3c4d5e6f";
const emit = (ev, d) => (listeners.get(ev)||[]).forEach(f=>f(d));
const slow = async (name, ret) => { calls.push(name); inFlight++; maxInFlight=Math.max(maxInFlight,inFlight); await new Promise(r=>setTimeout(r,20)); inFlight--; return ret; };
const BLE = {
  initialize: async()=>{ calls.push("init"); }, isEnabled: async()=>({value:true}),
  connect: (o)=>{ calls.push("connect "+o.deviceId); return hangConnect ? new Promise(r=>setTimeout(r, 15000)) : Promise.resolve(); },
  disconnect: async(o)=>{ calls.push("disconnect"); emit("disconnected|"+o.deviceId); },
  getServices: async()=>({services:[{uuid:SVC,characteristics:[{uuid:CH,properties:{write:true}},{uuid:ST,properties:{read:true,notify:true}}]}]}),
  read: (o)=>{ if(refuseOnce){ refuseOnce=false; return Promise.reject(new Error("Reading characteristic failed.")); } return slow("read",{value:"6869"}); }, write:(o)=>slow("write "+o.value), writeWithoutResponse:(o)=>slow("wnr "+o.value),
  startNotifications:(o)=>slow("startN"), stopNotifications:(o)=>slow("stopN"),
  requestLEScan: async()=>{ calls.push("scan"); await new Promise(r=>setTimeout(r, scanDelay)); }, stopLEScan: async()=>{ calls.push("stopscan"); },
};
globalThis.window = globalThis;
globalThis.localStorage = { m:{}, getItem(k){return this.m[k]??null}, setItem(k,v){this.m[k]=String(v)} };
globalThis.Capacitor = { Plugins:{BluetoothLe:BLE, CfloBg:{}}, addListener:(p,ev,cb)=>{ if(!listeners.has(ev)) listeners.set(ev,[]); listeners.get(ev).push(cb); return {remove(){ const a=listeners.get(ev); a.splice(a.indexOf(cb),1);} }; } };
Object.defineProperty(globalThis,"navigator",{value:{},configurable:true,writable:true});
eval(src);
const ok = (c,m)=>{ console.log((c?"PASS ":"FAIL ")+m); if(!c) process.exitCode=1; };
const [d] = [await (async()=>{ const B=navigator.bluetooth; ok(!!B,"navigator.bluetooth defined"); ok(typeof BluetoothDevice.prototype.watchAdvertisements==="function","presence supported"); return [null]; })()];
// device via getDevices after a remembered entry
localStorage.setItem("cflo.app.devices", JSON.stringify([{id:"AA:BB:CC:DD:EE:FF",name:"CFLO"}]));
const devs = await navigator.bluetooth.getDevices(); const dev = devs[0];
ok(dev.id==="AA:BB:CC:DD:EE:FF" && (await navigator.bluetooth.getDevices())[0]===dev, "same device object per id");
let discEvents = 0; dev.addEventListener("gattserverdisconnected", ()=>discEvents++);
const server = await dev.gatt.connect(); ok(dev.gatt.connected, "connected");
const svc = await server.getPrimaryService(SVC.toUpperCase());
let nf; try{ await svc.getCharacteristic("9a1e0099-2b7e-4c1a-9b00-1a2b3c4d5e6f"); }catch(e){ nf=e.name; } ok(nf==="NotFoundError","missing char -> NotFoundError");
const cmd = await svc.getCharacteristic(CH), st = await svc.getCharacteristic(ST);
// concurrent ops are serialized
await Promise.all([cmd.writeValue(new TextEncoder().encode("G")), st.readValue(), cmd.writeValue(new Uint8Array([1,2])), st.startNotifications()]);
ok(maxInFlight===1, "GATT ops serialized (max in flight "+maxInFlight+")");
ok(calls.includes("write 47") && calls.includes("write 0102"), "hex encoding of writes");
const v = await st.readValue(); ok(new TextDecoder().decode(v)==="hi" && st.value===v, "readValue -> DataView");
let got=""; st.addEventListener("characteristicvaluechanged", ev=>{ got = new TextDecoder().decode(ev.target.value); });
emit(`notification|${dev.id}|${SVC}|${ST}`, {value:"4f4b"}); ok(got==="OK", "notification -> characteristicvaluechanged with target.value");
// local disconnect: connected false at once, one event, then a quick reconnect survives
dev.gatt.disconnect(); ok(!dev.gatt.connected, "disconnect: connected=false immediately");
await new Promise(r=>setTimeout(r,30)); ok(discEvents===1, "one gattserverdisconnected after local disconnect ("+discEvents+")");
await dev.gatt.connect(); await new Promise(r=>setTimeout(r,3200)); ok(dev.gatt.connected && discEvents===1, "reconnect not torn down by the old disconnect / fallback timer");
// remote drop
emit("disconnected|"+dev.id); await new Promise(r=>setTimeout(r,10)); ok(!dev.gatt.connected && discEvents===2, "remote drop -> event");
let ne; try{ await cmd.writeValue(new Uint8Array([1])); }catch(e){ ne=e.name; } ok(ne==="NetworkError","write after drop -> NetworkError");
// presence
let adv=0; dev.addEventListener("advertisementreceived", e=>{ if(e.rssi===-50) adv++; });
const ctl = new AbortController(); await dev.watchAdvertisements({signal:ctl.signal});
emit("onScanResult",{device:{deviceId:dev.id},rssi:-50}); emit("onScanResult",{device:{deviceId:"other"},rssi:-50});
ok(adv===1, "advertisementreceived only for its own id"); ctl.abort();
ok(calls.at(-1)!=="stopscan", "scan keeps running for a while after the last watcher leaves");
await new Promise(r=>setTimeout(r,10200)); ok(calls.at(-1)==="stopscan","then stops (10 s later)");
// REV-001: an abort while the scan is still starting stops it again
scanDelay = 300; const c2 = new AbortController(); const w = dev.watchAdvertisements({signal:c2.signal}); c2.abort();
let ab; try{ await w; }catch(e){ ab=e.name; } ok(ab==="AbortError" && !dev.watchingAdvertisements, "abort during start -> AbortError, not watching");
await new Promise(r=>setTimeout(r,10500)); ok(calls.filter(c=>c==="scan").length===calls.filter(c=>c==="stopscan").length, "every scan start has its stop (none left running)");
scanDelay = 0;
// REV-004: disconnect() during a pending connect rejects it at once
hangConnect = true; const t0 = Date.now(); const pc = dev.gatt.connect(); setTimeout(()=>dev.gatt.disconnect(), 50);
let ce; try{ await pc; }catch(e){ ce=e.name; } ok(ce==="AbortError" && Date.now()-t0 < 1000, "cancelled connect rejects at once ("+(Date.now()-t0)+" ms)");
hangConnect = false;
// REV-005: an op refused at once is retried once
await dev.gatt.connect(); const svc2 = await dev.gatt.getPrimaryService(SVC); const st2 = await svc2.getCharacteristic(ST);
refuseOnce = true; const v2 = await st2.readValue(); ok(new TextDecoder().decode(v2)==="hi", "refused read retried once and succeeds");
// Stage 2: presence scanning pauses while the app is in the background, resumes for the same watcher on return
{
  const before = calls.length;
  const c3 = new AbortController(); await dev.watchAdvertisements({signal:c3.signal});
  ok(calls.slice(before).includes("scan"), "watch starts the scan");
  emit("appState", { fg:false }); await new Promise(r=>setTimeout(r,20));
  ok(calls.at(-1)==="stopscan", "app in background -> presence scan stopped at once");
  let got=0; dev.addEventListener("advertisementreceived", ()=>got++);
  emit("appState", { fg:true }); await new Promise(r=>setTimeout(r,20));
  ok(calls.at(-1)==="scan", "app back on screen -> scan restarted");
  emit("onScanResult",{device:{deviceId:dev.id},rssi:-60});
  ok(got===1, "the same watcher still gets advertisements");
  c3.abort();
}
// Android's cached service list lacks a characteristic a firmware update added: rediscover once, then find it
{
  const PH = "9a1e0008-2b7e-4c1a-9b00-1a2b3c4d5e6f";
  let discovered = false, nDisc = 0;
  const oldGet = BLE.getServices;
  BLE.getServices = async()=>{ const r = await oldGet(); if(discovered) r.services[0].characteristics.push({uuid:PH,properties:{write:true}}); return r; };
  BLE.discoverServices = async()=>{ nDisc++; discovered = true; };
  dev.gatt.disconnect(); await new Promise(r=>setTimeout(r,30));
  await dev.gatt.connect(); const s3 = await dev.gatt.getPrimaryService(SVC);
  const ph = await s3.getCharacteristic(PH);
  ok(ph && ph.uuid===PH && nDisc===1, "missing char after a firmware update -> one rediscovery finds it");
  let nf2; try{ await s3.getCharacteristic("9a1e0099-2b7e-4c1a-9b00-1a2b3c4d5e6f"); }catch(e){ nf2=e.name; }
  ok(nf2==="NotFoundError" && nDisc===1, "a char that really is missing: NotFoundError, no second rediscovery");
  BLE.getServices = oldGet; delete BLE.discoverServices;
}
// diag counters
ok(window.__cfloApp.diag && window.__cfloApp.diag.ble > 0, "BLE notifications counted for the background log");
process.exit();
