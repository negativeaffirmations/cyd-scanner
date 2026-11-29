// The phone's OWN scan log (features/phonescan.js): the phone is one more scanner in the logs, with its own scanner_id
// and one NDJSON file per phone scan, in the same row schema as the units (src/host_common/host_log.cpp
// logNewDetections). Agreed with scan-analyzer on the bridge 2026-11-28 22:00 (no contract change):
//   meta (line 1): {"evt":"meta","scanner_id","fw","db_gen","file_id","scanner_kind":"phone"}
//   scanner_id = random 48 bits made once per install, locally administered bit set, multicast bit clear, so it can
//                never equal a unit's factory base MAC
//   rows: src "BLE" or "BTC" (Classic; + "cod" = Class of Device), epoch = LOCAL seconds (never 0: the phone's clock is
//         synced), ms = since this phone scan started, lat/lon/fix_age + pos_src "phone" from the phone's own fix
//   a device is logged when first heard, then again every 5 min while still heard (the firmware's RELOG_MS)
//   + one {"evt":"lastseen"} departure line per presence period (60 s unheard, or the scan ends), the firmware shape
// The file lives in the phone's log cache (data/logcache.js) like the units' live copies; features/loglines.js streams
// it to the server through state.phoneLogFiles (alone or beside a connected scanner).
// Bystander data: stays on the phone + the owner's server, like every other log. NEW file (stale-module rule).
import { state } from '../state.js';
import { put } from '../data/logcache.js';
import { DB_GEN, TIER, F, uuidKey } from '../analysis/sigdb.js';

// "atype" (public / random LE address) on BLE rows: proposed to scan-analyzer 2026-11-29 11:40, written once they agree.
const LOG_ATYPE = true;   // agreed by scan-analyzer 2026-11-29 13:10 (BLE rows + their lastseen; never BTC / Wi-Fi)
const RELOG_MS = 5 * 60000, DEPART_MS = 60000, FLUSH_MS = 5000, FIX_LIVE_MS = 10000, KEEP_FILES = 8;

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

let cur = null;          // {sid, fid, path, t0, parts:[], pending:[], seen:Map(src|mac -> {logged, heard, first, rmax, present}), rows, dirty}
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
  departures(f, Date.now(), true);   // the scan ends: close every presence period (fix still known)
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
  const blob = new Blob(f.parts, { type:"application/x-ndjson" });
  // After the first save only the new lines are written (logcache chunks); a failed save writes it whole next time.
  const rec = await put(f.sid, f.path, blob, f.saved ? { base:f.saved } : undefined);
  f.saved = rec && rec.size === blob.size ? blob.size : 0;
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
function addPos(o, now){
  if(!fix) return;
  o.lat = +fix.lat.toFixed(6); o.lon = +fix.lon.toFixed(6);
  const age = now - fix.t;
  if(age > FIX_LIVE_MS) o.fix_age = Math.floor(age / 1000);
  o.pos_src = "phone";
}
// Departure lines, the firmware's {"evt":"lastseen"} (host_log.cpp lastSeenLine): one per presence period, written once
// a device has not been heard for DEPART_MS, and for every present device when the phone scan ends.
// first_ms / last_ms are on the file's own ms clock (since this phone scan started), like every row's ms.
function departures(f, now, all){
  for(const [key, s] of f.seen){
    if(!s.present || !(all || now - s.heard >= DEPART_MS)) continue;
    s.present = false;
    const i = key.indexOf("|");
    const o = { epoch:localEpoch(now), ms:now - f.t0 };
    addPos(o, now);
    o.evt = "lastseen"; o.src = key.slice(0, i); o.mac = key.slice(i + 1);
    o.first_ms = Math.max(0, s.first - f.t0); o.last_ms = Math.max(0, s.heard - f.t0); o.rssi_max = s.rmax;
    if(LOG_ATYPE && o.src === "BLE" && (s.atype === 0 || s.atype === 1)) o.atype = s.atype ? "random" : "public";
    f.pending.push(JSON.stringify(o) + "\n");
  }
}

export function logRows(rows){
  const f = cur; if(!f) return;
  const now = Date.now();
  for(const r of rows){
    if(!r.last) continue;
    const src = r.classic ? "BTC" : r.wsrc || "BLE";   // wsrc: a passive Wi-Fi AP row ("2.4" / "5G", phonescan.js)
    const key = src + "|" + r.mac;
    let s = f.seen.get(key);
    if(!s){ s = { logged:0, heard:0, first:r.last, rmax:-127, present:true }; f.seen.set(key, s); }
    if(r.atype === 0 || r.atype === 1) s.atype = r.atype;
    const fresh = r.last > s.heard;
    if(fresh){
      if(!s.present){ s.present = true; s.first = r.last; s.rmax = -127; }   // back after a departure: a new presence period
      s.heard = r.last;
      if(r.rssi > s.rmax) s.rmax = r.rssi;
    }
    if(s.logged && (!fresh || now - s.logged < RELOG_MS)) continue;   // nothing new, or logged recently
    s.logged = now;
    const t = r.wsrc ? Math.max(r.last, f.t0) : now;   // a passive Wi-Fi row: when Android heard the AP (<= 10 s before this read; never before the file began)
    const o = { epoch:localEpoch(t), ms:t - f.t0 };
    addPos(o, now);
    o.src = src; o.mac = r.mac; o.rssi = r.rssi;
    if(r.wsrc && r.ch) o.ch = r.ch;
    if(LOG_ATYPE && src === "BLE" && (r.atype === 0 || r.atype === 1)) o.atype = r.atype ? "random" : "public";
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
  departures(f, now, false);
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
