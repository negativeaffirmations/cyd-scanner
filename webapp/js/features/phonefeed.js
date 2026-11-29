// Phone rows to the connected scanner (phone fleet member, phase 2; firmware src/host_common/phone_rows.h).
// While the phone's own BLE scan runs (features/phonescan.js, Android app only) and a scanner is connected + authed, the
// devices the phone hears go to the scanner's PHDET characteristic (9a1e0008) as raw link_protocol::Detection rows. The
// scanner merges them into its live view as one more "seen by" member (DETS via bit 7, the phone's RSSI as "7:<rssi>"),
// display only: never in the scanner's SD log (the phone logs its own file, features/phonelog.js), and live-POST already
// skips phone-only rows (remote.js unitsOf: no fleet member at bit 7).
// Rate: every 2 s, only rows that are new / moved >= 6 dB / changed flags or name, plus a 10 s refresh (the scanner drops
// a row 20 s after its last send); <= 24 rows per pass, 3 per write; while a log transfer runs only BUSY_ROWS per pass (the writes need no reply, so they don't disturb it,
// and a unit would drop a row it hears nothing about for 20 s: 2026-11-29 a client's catch-up paused the feed ~30 s at a time).
// Older firmware has no PHDET: the lookup fails once per connection and the feed stays off (phonemerge.js then keeps
// showing "Heard only by this phone"). NEW file (stale-module rule).
import { state } from '../state.js';
import { connGen, anyBusy } from '../ble/xfer.js';

const SVC = "9a1e0000-2b7e-4c1a-9b00-1a2b3c4d5e6f";
const PHDET = "9a1e0008-2b7e-4c1a-9b00-1a2b3c4d5e6f";
const TICK_MS = 2000, REFRESH_MS = 10000, HEARD_MS = 15000, RSSI_STEP = 6, MAX_ROWS = 24, PER_WRITE = 3, BUSY_ROWS = 6;
const DET = 81;                                   // sizeof(link_protocol::Detection), static_assert'ed in the firmware
const SRC_BLE = 1;
const FLAG_MASK = 8 | 16 | 128;                   // iBeacon / Find My / ODID: what phonescan.js decodes (DetFlags bits)
const BASE_TAIL = "00001000800000805f9b34fb";     // Bluetooth base UUID after the 16-bit part

let gen = -1, ch = null, lookup = null, sent = new Map(), seq = 0, busy = false, fg = true;

const hex = u => String(u || "").replace(/[^0-9a-f]/gi, "").toLowerCase();
function put16(b, o, v){ b[o] = v & 0xFF; b[o + 1] = (v >> 8) & 0xFF; }
const te = new TextEncoder();
function nameBytes(s){   // <= 31 bytes, cut on a character boundary
  let out = te.encode(s || "");
  if(out.length <= 31) return out;
  let n = 31; while(n > 0 && (out[n] & 0xC0) === 0x80) n--;
  return out.subarray(0, n);
}
function encode(d){
  const b = new Uint8Array(DET), dv = new DataView(b.buffer);
  b[0] = SRC_BLE;
  dv.setInt8(2, Math.max(-128, Math.min(127, d.rssi | 0)));
  put16(b, 3, (d.flags || 0) & FLAG_MASK);
  String(d.mac).split(":").forEach((h, i) => { if(i < 6) b[5 + i] = parseInt(h, 16) || 0; });
  put16(b, 15, d.cid || 0);
  const us = (d.uuids || []).map(hex).filter(u => u.length === 32);
  if(us[0]) for(let i = 0; i < 16; i++) b[19 + i] = parseInt(us[0].substr(i * 2, 2), 16);   // svc[16], big-endian
  b.set(nameBytes(d.name), 35);
  let k = 0;   // svc16[4]: the other advertised 16-bit (Bluetooth-base) service UUIDs
  for(const u of us.slice(1)){
    if(k >= 4) break;
    if(u.slice(8) === BASE_TAIL && u.startsWith("0000")){ put16(b, 67 + k * 2, parseInt(u.slice(4, 8), 16)); k++; }
  }
  return b;
}

async function charFor(g){
  if(g === gen) return lookup ? lookup : ch;   // one lookup per connection (null = this firmware has no PHDET)
  gen = g; ch = null; sent = new Map();
  lookup = (async () => {
    try{
      const svc = await state.device.gatt.getPrimaryService(SVC);
      ch = await svc.getCharacteristic(PHDET);   // the app's shim rediscovers once if Android's cached list is stale
    }catch(e){ ch = null; }
    lookup = null;
    return ch;
  })();
  return lookup;
}

async function tick(){
  if(busy) return;
  const ps = state.phoneScan;
  if(!state.connected || !state.device || !ps || !ps.running || !ps.running()){ state.phoneFeedOn = false; return; }
  busy = true;
  try{
    const g = connGen();
    const c = await charFor(g);
    state.phoneFeedOn = !!c;
    if(!c || g !== connGen()) return;
    const now = Date.now(), due = [];
    for(const d of ps.devices()){
      if(!d.mac || !d.last || now - d.last > HEARD_MS) continue;
      const s = sent.get(d.mac);
      const isNew = !s;
      if(s && Math.abs(d.rssi - s.rssi) < RSSI_STEP && s.flags === (d.flags || 0) && s.name === (d.name || "") && now - s.t < REFRESH_MS) continue;
      due.push({ d, isNew, tier:(d.score && d.score.tier) || 0 });
    }
    if(!due.length) return;
    due.sort((a, b) => (b.isNew - a.isNew) || (b.tier - a.tier) || (b.d.rssi - a.d.rssi));
    const pick = due.slice(0, anyBusy() ? BUSY_ROWS : MAX_ROWS);   // a log transfer runs: a trickle that keeps rows alive
    const hfl = fg ? 3 : 0;   // bit0 unfiltered scan, bit1 screen on (the app in the foreground)
    for(let i = 0; i < pick.length; i += PER_WRITE){
      if(g !== connGen()) break;
      const part = pick.slice(i, i + PER_WRITE);
      const f = new Uint8Array(4 + part.length * DET);
      f[0] = 1; f[1] = (seq = (seq + 1) & 0xFF); f[2] = hfl; f[3] = part.length;
      part.forEach((x, k) => f.set(encode(x.d), 4 + k * DET));
      try{ await c.writeValueWithoutResponse(f); }catch(e){ break; }
      for(const x of part) sent.set(x.d.mac, { rssi:x.d.rssi, flags:x.d.flags || 0, name:x.d.name || "", t:now });
    }
  }finally{ busy = false; }
}

export function initPhoneFeed(){
  const C = window.Capacitor;
  if(!C || !C.Plugins || !C.Plugins.BluetoothLe) return;   // the Android app only (phonescan.js needs it too)
  try{ if(C.addListener && C.Plugins.CfloBg) C.addListener("CfloBg", "appState", ev => { fg = !!(ev && ev.fg); }); }catch(e){}
  setInterval(() => { tick().catch(() => { busy = false; }); }, TICK_MS);
}
