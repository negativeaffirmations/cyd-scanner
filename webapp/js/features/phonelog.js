// The phone's OWN scan log (features/phonescan.js): the phone is one more scanner in the logs, with its own scanner_id
// and one NDJSON file per phone scan, in the same row schema as the units (src/host_common/host_log.cpp
// logNewDetections). Agreed with scan-analyzer on the bridge 2026-11-28 22:00 (no contract change):
//   meta (line 1): {"evt":"meta","scanner_id","fw","db_gen","file_id","scanner_kind":"phone"}
//   scanner_id = random 48 bits made once per install, locally administered bit set, multicast bit clear, so it can
//                never equal a unit's factory base MAC
//   rows: src "BLE" or "BTC" (Classic; + "cod" = Class of Device), epoch = LOCAL seconds (never 0: the phone's clock is
//         synced), ms = since this phone scan started, lat/lon/fix_age + pos_src "phone" from the phone's own fix
//   a device is logged when first heard, then again every 5 min while still heard (the firmware's RELOG_MS)
// The file lives in the phone's log cache (data/logcache.js) like the units' live copies; features/loglines.js streams
// it to the server through state.phoneLogFiles (alone or beside a connected scanner).
// Bystander data: stays on the phone + the owner's server, like every other log. NEW file (stale-module rule).
import { state } from '../state.js';
import { put } from '../data/logcache.js';
import { DB_GEN, TIER, F, uuidKey } from '../analysis/sigdb.js';

const RELOG_MS = 5 * 60000, FLUSH_MS = 5000, FIX_LIVE_MS = 10000, KEEP_FILES = 8;

function lsGet(k){ try{ return localStorage.getItem(k) || ""; }catch(e){ return ""; } }
function lsSet(k, v){ try{ localStorage.setItem(k, v); }catch(e){} }
const hex = bytes => [...bytes].map(b => b.toString(16).padStart(2, "0")).join("");

// This install's scanner id (12 lowercase hex, like the units' STATUS sid).
export function phoneScannerId(){
  let id = lsGet("cflo.phoneSid");
  if(!/^[0-9a-f]{12}$/.test(id)){
    const b = crypto.getRandomValues(new Uint8Array(6));
    b[0] = (b[0] | 0x02) & 0xFE;
    id = hex(b);
    lsSet("cflo.phoneSid", id);
  }
  return id;
}
function fwTag(){
  const s = document.querySelector('script[src*="main.js?v="]');
  const v = s ? (s.getAttribute("src").match(/v=([^&]+)/) || [])[1] : "";
  return "phone-web-" + (v || "dev");
}
const localEpoch = t => Math.floor(t / 1000) - new Date(t).getTimezoneOffset() * 60;
function stamp(t){   // YYYYMMDD-HHMMSS local, the units' renamed-file style
  const d = new Date(t), p = n => String(n).padStart(2, "0");
  return `${d.getFullYear()}${p(d.getMonth() + 1)}${p(d.getDate())}-${p(d.getHours())}${p(d.getMinutes())}${p(d.getSeconds())}`;
}

let cur = null;          // {sid, fid, path, t0, parts:[], pending:[], seen:Map(mac -> {logged, heard}), rows, dirty}
const done = [];         // finished files this page session, newest last (still offered to the uploader)
let fix = null, watch = null, flushTimer = 0;

function startFix(){
  if(watch !== null || !navigator.geolocation) return;
  try{
    watch = navigator.geolocation.watchPosition(p => { fix = { t:Date.now(), lat:p.coords.latitude, lon:p.coords.longitude }; },
      () => {}, { enableHighAccuracy:true, maximumAge:5000 });
  }catch(e){ watch = null; }
}
function stopFix(){
  if(watch !== null && navigator.geolocation) try{ navigator.geolocation.clearWatch(watch); }catch(e){}
  watch = null;
}

export function phoneLogStart(){
  if(cur) return;
  const t0 = Date.now();
  const fid = hex(crypto.getRandomValues(new Uint8Array(4)));
  cur = { sid:phoneScannerId(), fid, path:`/phone/${stamp(t0)}.jsonl`, t0, parts:[], pending:[], seen:new Map(), rows:0 };
  cur.pending.push(JSON.stringify({ evt:"meta", scanner_id:cur.sid, fw:fwTag(), db_gen:DB_GEN, file_id:fid, scanner_kind:"phone", start:"user" }) + "\n");
  startFix();
  flushTimer = setInterval(flush, FLUSH_MS);
}

export async function phoneLogEnd(){
  if(!cur) return;
  const f = cur;
  clearInterval(flushTimer); flushTimer = 0;
  stopFix();
  await flush();
  cur = null;
  if(f.rows){ done.push(f); while(done.length > KEEP_FILES) done.shift(); }
}

async function flush(){
  const f = cur;
  if(!f || !f.pending.length) return;
  if(!f.rows) return;   // a file with only its meta line isn't worth keeping (yet)
  f.parts.push(...f.pending); f.pending = [];
  await put(f.sid, f.path, new Blob(f.parts, { type:"application/x-ndjson" }));
}

function uuidOut(u){   // the firmware's form: the primary service UUID as 32 uppercase hex
  const k = uuidKey(u);
  return k ? k.toUpperCase() : "";
}
function flagTokens(bits){
  const t = [];
  if(bits & F.FINDMY) t.push("findmy");
  if(bits & F.ODID) t.push("droneid");
  if(bits & F.IBEACON) t.push("ibeacon");
  return t.join("+");
}

// rows: the Phone page's computed rows (phonescan.js paint): {mac, rssi, name, tier, score, sig, flags, cidHex, uuid,
// last, classic, cod, sources}. Logs the ones first heard, or heard again >= 5 min after they were last logged.
export function logRows(rows){
  const f = cur; if(!f) return;
  const now = Date.now();
  for(const r of rows){
    if(!r.last) continue;
    const src = r.classic ? "BTC" : "BLE";
    const key = src + "|" + r.mac;
    const s = f.seen.get(key);
    if(s && (r.last <= s.heard || now - s.logged < RELOG_MS)) continue;   // nothing new, or logged recently
    f.seen.set(key, { logged:now, heard:r.last });
    const o = { epoch:localEpoch(now), ms:now - f.t0 };
    if(fix){
      o.lat = +fix.lat.toFixed(6); o.lon = +fix.lon.toFixed(6);
      const age = now - fix.t;
      if(age > FIX_LIVE_MS) o.fix_age = Math.floor(age / 1000);
      o.pos_src = "phone";
    }
    o.src = src; o.mac = r.mac; o.rssi = r.rssi;
    if(r.cidHex && !/^0+$/.test(r.cidHex)) o.cid = r.cidHex.toUpperCase();
    const u = r.uuid ? uuidOut(r.uuid) : "";
    if(u) o.uuid = u;
    if(r.name) o.name = r.name;
    if(r.classic && r.cod != null) o.cod = r.cod;
    o.score = r.score || 0; o.tier = TIER[r.tier] || "none";
    if(r.sig) o.sig = r.sig;
    const ft = flagTokens(r.flags || 0);
    if(ft) o.flags = ft;
    f.pending.push(JSON.stringify(o) + "\n");
    f.rows++;
  }
}

// For features/loglines.js: the phone's files to stream, the open one first ({sid, path, fid, label, ok, live, phone}).
// Only files with at least one row reach the cache, so only those are offered.
state.phoneLogFiles = () => {
  const out = [];
  if(cur && cur.parts.length) out.push({ sid:cur.sid, path:cur.path, fid:cur.fid, label:"phone", ok:true, live:true, phone:true });
  for(const f of done) out.push({ sid:f.sid, path:f.path, fid:f.fid, label:"phone", ok:true, live:false, phone:true });
  return out;
};
state.phoneLogNow = () => cur ? { path:cur.path, rows:cur.rows, fid:cur.fid } : null;   // for the Phone page's status line
