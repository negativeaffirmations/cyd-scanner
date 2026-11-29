// Phone page: the phone's OWN BLE scan (increment 1: foreground, standalone, display only -- no scoring, no log yet).
// Only the Android app can scan (window.__cfloApp.phoneScan, android-app/native/shim-bluetooth.js: the shared LE scan
// runs unfiltered while this subscribes). A browser page gets a "needs the app" note: Web Bluetooth scanning hides
// real addresses, so it is useless for fingerprinting.
// Receive-only: an active LE scan, which devices answer by design (CLAUDE.md scope).
// Rows use the live list's renderer (renderDetList) so they look like the scanner's. NEW file (stale-module rule).
import { $, esc } from '../util/dom.js';
import { state } from '../state.js';
import { renderDetList } from './detections.js';
import { openLiveDetail, renderCatChips } from './categories.js';
import { initPhoneMerge } from './phonemerge.js';
import { logRows, phoneLogStart, phoneLogEnd } from './phonelog.js';
import { score, category, TIER, bgFilter } from '../analysis/sigdb.js?v=20261128b';   // versioned: bgFilter is a newer export (stale-module rule)

const CAT_NAMES = ["","Flock","Axon","ALPR","Cam","Ring","Raven","Glass","Tracker","Drone","Deauth","Flipper","Skim","Other"];   // categories.js

const AGE_MS = 60000;          // drop a device not heard for this long
const PAINT_MS = 1000;
const APPLE = "76";            // 0x004C as the plugin's decimal key
const ODID_SVC = "0000fffa-0000-1000-8000-00805f9b34fb";
const OUR_SVC = "9a1e0000-2b7e-4c1a-9b00-1a2b3c4d5e6f";   // our scanners' adverts are not detections
const F_IBEACON = 8, F_FINDMY = 16, F_ODID = 128;          // DetFlags bits (link_protocol.h), for flagBadges

const CLASSIC_AGE_MS = 5 * 60000;   // a manual Classic scan's results stay this long
const cdevs = new Map();       // Classic Bluetooth: mac -> {mac, name, rssi, cls, major, last}
let classicBusy = false;
const capi = () => window.__cfloApp && window.__cfloApp.classicScan;
// Bluetooth device class -> words (Assigned Numbers, Baseband: major classes + the common audio minor classes).
const MAJOR = { 0x100:"Computer", 0x200:"Phone", 0x300:"Network", 0x400:"Audio / video", 0x500:"Peripheral",
                0x600:"Imaging", 0x700:"Wearable", 0x800:"Toy", 0x900:"Health" };
const MINOR = { 0x404:"Headset", 0x408:"Hands-free", 0x414:"Speaker", 0x418:"Headphones", 0x420:"Car audio",
                0x428:"Hi-fi audio", 0x43c:"Video display", 0x204:"Cell phone", 0x20c:"Smartphone" };
const classOf = (cls, major) => MINOR[cls] || MAJOR[major] || "";
const devs = new Map();        // mac -> {mac, name, rssi, max, first, last, cidHex, flags, uuids}
let lastOut = [];   // the last painted rows (state.phoneScan.rows(), for phonemerge.js)
let running = false, paused = false, paintTimer = 0;   // paused: the list stays put (devices still collected)
const api = () => window.__cfloApp && window.__cfloApp.phoneScan;
// Passive Wi-Fi (phone-only mode: no scanner connected, whose C5 covers Wi-Fi far better): Android's CACHED scan results,
// read through the app's CfloWifi plugin every WIFI_POLL_MS. The phone never scans Wi-Fi itself (no transmission).
// Only results Android heard <= WIFI_FRESH_MS ago are taken, timed by their own timestamp (d.last), so the log places
// an AP where the phone was when Android heard it (agreed with scan-analyzer 2026-11-29); they stay listed 2 min.
const WIFI_POLL_MS = 3000, WIFI_FRESH_MS = 10000, WIFI_MAX_AGE_MS = 120000;
const wdevs = new Map();       // bssid -> {mac, name, rssi, freq, last}
let wifiTimer = 0, wifiNote = "";
const wapi = () => window.Capacitor && window.Capacitor.Plugins && window.Capacitor.Plugins.CfloWifi;
const wifiBand = f => f >= 2400 && f < 2500 ? "2.4" : f >= 4900 && f < 5925 ? "5G" : "";   // 6 GHz: no tag in the log schema yet
const wifiCh = f => f === 2484 ? 14 : f < 2500 ? Math.round((f - 2407) / 5) : Math.round((f - 5000) / 5);
async function pollWifi(){
  const w = wapi();
  if(!w || !running || state.connected) return;
  let r; try{ r = await w.results(); }catch(e){ return; }
  if(!r || !r.ok){ wifiNote = r && r.error === "permission" ? "Wi-Fi: no location permission" : ""; return; }
  const now = Date.now();
  const newest = Math.min(...(r.items || []).map(i => i.ageMs));
  // Android scans Wi-Fi on its own schedule (opening its Wi-Fi settings makes it scan): say so when its cache is old.
  wifiNote = isFinite(newest) && newest > WIFI_MAX_AGE_MS ? `Android's last Wi-Fi scan ${Math.round(newest / 60000)} min ago` : "";
  for(const it of r.items || []){
    const band = wifiBand(it.freq), mac = String(it.bssid || "").toUpperCase();
    if(!band || !mac || it.ageMs > WIFI_FRESH_MS) continue;
    const heard = now - it.ageMs;
    let d = wdevs.get(mac);
    if(!d){ d = { mac }; wdevs.set(mac, d); }
    if(d.last && heard <= d.last) continue;   // the same cached result again
    d.last = heard; d.rssi = it.rssi; d.name = it.ssid || ""; d.freq = it.freq; d.band = band;
  }
}

const hex = v => String(v || "").replace(/[^0-9a-f]/gi, "").toLowerCase();
function flagsOf(r){
  let f = 0;
  const md = r.manufacturerData || {};
  const a = hex(md[APPLE]);
  if(a.startsWith("0215")) f |= F_IBEACON;
  if(a.startsWith("12") || a.startsWith("07")) f |= F_FINDMY;
  const sd = r.serviceData || {};
  if(Object.keys(sd).some(k => k.toLowerCase() === ODID_SVC)) f |= F_ODID;
  return f;
}
function onResult(r){
  if(!r || !r.device) return;
  const uuids = (r.uuids || []).map(u => String(u).toLowerCase());
  if(uuids.includes(OUR_SVC)) return;
  const mac = String(r.device.deviceId || "").toUpperCase();
  if(!mac) return;
  const now = Date.now();
  let d = devs.get(mac);
  if(!d){ d = { mac, first:now, max:-127 }; devs.set(mac, d); }
  d.last = now;
  d.rssi = r.rssi;
  if(r.rssi > d.max) d.max = r.rssi;
  const nm = r.localName || r.device.name;
  if(nm) d.name = nm;
  const cids = Object.keys(r.manufacturerData || {});
  if(cids.length){ d.cid = +cids[0]; d.cidHex = d.cid.toString(16).toUpperCase().padStart(4, "0"); }
  const sdKeys = Object.keys(r.serviceData || {});   // service-data UUIDs count as advertised services (e.g. FFFA Remote-ID)
  if(sdKeys.length) uuids.push(...sdKeys.map(k => String(k).toLowerCase()));
  d.flags = (d.flags || 0) | flagsOf(r);
  const at = r.device.addressType;   // the app's plugin patch (API 35+): 0 public, 1 random; absent = unknown
  if(at === 0 || at === 1) d.atype = at;
  if(uuids.length) d.uuids = uuids;
}

function paint(){
  const now = Date.now();
  for(const [k, d] of devs) if(now - d.last > AGE_MS) devs.delete(k);
  for(const [k, d] of cdevs) if(now - d.last > CLASSIC_AGE_MS) cdevs.delete(k);
  // Classic devices are scored like BLE ones (name + OUI rules; they carry no UUIDs / company IDs in an inquiry).
  for(const [k, d] of wdevs) if(state.connected || now - d.last > WIFI_MAX_AGE_MS) wdevs.delete(k);
  const wifi = [...wdevs.values()].map(d => {
    const det = { src:d.band, mac:d.mac, name:d.name, uuids:[], cid:0, flags:0 };
    const s = score(det);
    return { tier:s.tier, cat:category(det, s, false), sig:s.label, score:s.score, name:d.name || "", mac:d.mac, rssi:d.rssi,
             flags:0, cid:"", cidHex:"", via:0, sources:[{ tag:d.band, rssi:d.rssi }], wsrc:d.band, ch:wifiCh(d.freq), last:d.last };
  });
  const classic = [...cdevs.values()].map(d => {
    const det = { src:"BLE", mac:d.mac, name:d.name || "", uuids:[], cid:0, flags:0 };
    const s = score(det);
    return { tier:s.tier, cat:category(det, s, false), sig:s.label, score:s.score, name:d.name || "", mac:d.mac, rssi:d.rssi,
             flags:0, cid:classOf(d.cls, d.major), cidHex:"", via:0, sources:[{ tag:"BTC", rssi:d.rssi }], classic:true,
             last:d.last, cod:d.cod };
  });
  const rows = [...devs.values()].map(d => {
    const det = { src:"BLE", mac:d.mac, name:d.name || "", uuids:d.uuids || [], cid:d.cid || 0, flags:d.flags || 0 };
    const s = score(det);
    d.score = s; d.cat = category(det, s, false);   // no follow engine on the phone's own scan yet
    return { tier:s.tier, cat:d.cat, sig:s.flagLabel || s.label, score:s.score, name:d.name || "", mac:d.mac, rssi:d.rssi,
             flags:d.flags || 0, cidHex:d.cidHex || "", via:0, sources:[{ tag:"BLE", rssi:d.rssi }],
             last:d.last, uuid:(d.uuids || [])[0] || "", atype:d.atype };
  }).concat(classic, wifi).sort((a, b) => (b.tier - a.tier) || (b.rssi - a.rssi));   // threats first, like the scanner's list
  lastOut = rows;
  logRows(rows);   // the phone's own log (phonelog.js): first sight, then every 5 min while heard
  renderCatChips(state.lastDetRows || []);   // Home tiles count the phone's threat rows too (categories.js withPhone)
  if(paused && running) return;   // the list stays put; logging above goes on
  const cats = {};
  rows.forEach(r => { if(r.tier >= 1 && r.cat && r.cat < 13) cats[r.cat] = (cats[r.cat] || 0) + 1; });
  const ct = Object.keys(cats).map(c => `${CAT_NAMES[c]} ${cats[c]}`).join(" · ");
  const nThreat = rows.filter(r => r.tier >= 1).length;
  const nb = rows.length - classic.length - wifi.length;
  $("phCount").textContent = (running || classic.length)
    ? (running ? `${nb} BLE device${nb === 1 ? "" : "s"} in the last minute` : "BLE scan off")
      + (classic.length ? ` · ${classic.length} Classic` : "") + (wifi.length ? ` · ${wifi.length} Wi-Fi` : "") + (wifiNote ? ` · ${wifiNote}` : "") + " · "
      + (nThreat ? `${nThreat} threat${nThreat === 1 ? "" : "s"}${ct ? " (" + ct + ")" : ""}` : "no threats")
      + (state.phoneLogNow && state.phoneLogNow() ? ` · ${state.phoneLogNow().rows} rows logged` : "") : "";
  renderDetList($("phList"), rows, { mode:"live", empty: running ? "Listening…" : "Not scanning.", onRowClick:openRow });
}

// Tap a row -> the same device popup as the Scanner list (its add-ons -- server history, phone analysis -- key on the MAC).
function openRow(r){
  if(r.classic){ openLiveDetail(Object.assign({}, r, { cid:"" , name:r.name || r.mac }));
    addKv("Bluetooth", "Classic (BR/EDR)" + (r.cid ? " · " + r.cid : "")); return; }
  const mk = r.cidHex && state.vendors ? state.vendors.companyFor(r.cidHex) || "" : "";
  openLiveDetail(Object.assign({}, r, { cid:mk ? `${mk} (0x${r.cidHex})` : r.cidHex ? "0x" + r.cidHex : "" }));
  if(r.atype === 0 || r.atype === 1) addKv("Address type", r.atype ? "random (from Android)" : "public (from Android)");
  if(r.wsrc) addKv("Wi-Fi", "Access point, channel " + r.ch + " (from Android's cached scan)");
}

function addKv(k, v){
  const el = $("detInfo"); if(!el) return;
  el.insertAdjacentHTML("beforeend", `<div class="kv"><span class="k">${esc(k)}</span><span class="vv">${esc(v)}</span></div>`);
}

// One user-started Classic Bluetooth inquiry (~12 s). Slows the BLE scan and any scanner link while it runs.
async function classicScan(){
  const c = capi(); if(!c || classicBusy) return;
  classicBusy = true; classicUi();
  phoneLogStart();   // no-op while a BLE scan already has a file open
  let n = 0;
  const kept = new Set();
  try{
    n = await c.discover(ev => {
      const mac = String(ev.mac || "").toUpperCase(); if(!mac) return;
      if(ev.type === 2) return;   // LE-only: discovery reports those too; the BLE scan covers them
      kept.add(mac);
      let d = cdevs.get(mac);
      if(!d){ d = { mac, rssi:-127 }; cdevs.set(mac, d); }
      d.last = Date.now();
      if(ev.name) d.name = ev.name;
      if(ev.rssi != null) d.rssi = ev.rssi;
      if(ev.cls != null){ d.cls = ev.cls; d.major = ev.major; }
      if(ev.cod != null) d.cod = ev.cod;
    });
    $("phMsg").textContent = n < 0 ? "Classic Bluetooth scan did not finish." : `Classic Bluetooth scan: ${kept.size} discoverable Classic device${kept.size === 1 ? "" : "s"}`
      + (n > kept.size ? ` (and ${n - kept.size} BLE-only, left to the BLE scan).` : ".");
  }catch(e){
    $("phMsg").textContent = "Classic Bluetooth scan failed: " + (e && e.message || String(e));
  }
  classicBusy = false; classicUi();
  paint();
  if(!running) phoneLogEnd();   // a Classic scan on its own is one short file
}
function classicUi(){
  const b = $("phClassic"); if(!b) return;
  b.disabled = classicBusy || !capi();
  b.classList.toggle("paused", classicBusy);   // accent fill while it runs
  if(classicBusy) $("phMsg").textContent = "Scanning Classic Bluetooth (about 12 s)…";
}

async function start(){
  const a = api(); if(!a || running) return;
  $("phStart").disabled = true;
  try{
    await a.start(onResult, bgFilter());   // with the screen off: a filtered scan for known threats (sigdb.js bgFilter)
    running = true;
    phoneLogStart();
    paintTimer = setInterval(paint, PAINT_MS);
    if(wapi()){ wifiTimer = setInterval(pollWifi, WIFI_POLL_MS); pollWifi(); }
  }catch(e){
    $("phMsg").textContent = "Could not start the scan: " + esc(e && e.message || String(e));
  }
  $("phStart").disabled = false;
  ui();
}
function stop(){
  const a = api(); if(!a || !running) return;
  a.stop(onResult);
  running = false;
  clearInterval(paintTimer); paintTimer = 0;
  clearInterval(wifiTimer); wifiTimer = 0;
  paint();   // the last rows reach the log
  if(!classicBusy) phoneLogEnd();
  ui();
}
function ui(){
  const b = $("phStart");
  b.querySelector(".material-symbols-outlined").textContent = running ? "stop" : "fiber_manual_record";
  b.title = running ? "Stop phone scan" : "Start phone scan";
  b.setAttribute("aria-label", b.title);
  b.classList.toggle("rec", !running);        // same look as the Scanner page's start / stop (#scanBtn)
  b.classList.toggle("scanning", running);
  if(!running) paused = false;
  const p = $("phPause");
  p.disabled = !running;
  p.classList.toggle("paused", paused);
  p.querySelector(".material-symbols-outlined").textContent = paused ? "play_arrow" : "pause";
  p.title = paused ? "Resume the list" : "Pause the list";
  p.setAttribute("aria-label", p.title);
  paint();
}

// Shows the Phone page. Does its own page switch so it works even while an older cached nav.js (without "phone")
// is still loaded; the other nav buttons hide it again through nav.js.
function showPhonePage(){
  document.querySelectorAll(".page").forEach(s => s.classList.toggle("visible", s.id === "page-phone"));
  document.querySelectorAll(".navbtn").forEach(b => b.classList.toggle("active", b.dataset.page === "phone"));
  window.scrollTo(0, 0);
}

export function initPhoneScan(){
  const nav = $("navPhone"); if(!nav) return;
  nav.onclick = showPhonePage;
  // Another nav button: hide this page (an older nav.js does not know it).
  document.querySelectorAll(".navbtn").forEach(b => { if(b !== nav) b.addEventListener("click", () => $("page-phone").classList.remove("visible")); });
  if(!api()){
    $("phMsg").textContent = "Scanning with the phone's own Bluetooth needs the COINTEL-FLO Android app: a browser can't see real device addresses.";
    $("phStart").disabled = true;
    $("phClassic").disabled = true;
    return;
  }
  $("phStart").onclick = () => running ? stop() : start();
  $("phPause").onclick = () => { paused = !paused; ui(); };
  $("phClassic").onclick = classicScan;
  classicUi();
  ui();
  state.phoneScan = { running:() => running, devices:() => [...devs.values()], rows:() => lastOut };
  setTimeout(() => initPhoneMerge(openRow), 0);   // after main.js's other inits, so 'Also in range' exists to sit under   // for later increments (log, fleet)
}
