// Device popup (#detDlg) "Fleet" section: what each fleet unit logged about this device, from the phone's live copy of
// the leader's logs (analysis/engine.js per-unit records, analysis/fleetcorr.js). One line per unit (its colour,
// first-last heard, rows, strongest / latest RSSI, presence periods) and one shared-axis RSSI timeline, a polyline per
// unit. Shown when 2+ units logged the device, or this scanner is in a fleet. Same hooking as phoneview.js: it
// watches #detInfo and reads the MAC; the engine is reached through state.engine only (one instance). NEW file.
// Log rows are sparse (first sight, then every 5 min while in range), so the timeline is coarse by nature.
import { $, esc } from '../util/dom.js';
import { state } from '../state.js';
import { unitColor } from './unitcolors.js';
import { unitsFor, geometry } from '../analysis/fleetcorr.js';

let curMac = "";
const hm = t=>{ if(!t) return "?"; const d = new Date(t * 1000); return String(d.getUTCHours()).padStart(2, "0") + ":" + String(d.getUTCMinutes()).padStart(2, "0"); };

function popupMac(){
  for(const row of document.querySelectorAll("#detInfo .kv")){
    const k = row.querySelector(".k"), v = row.querySelector(".vv");
    if(k && v && k.textContent.trim() === "MAC") return v.textContent.trim().toUpperCase();
  }
  return "";
}
function unitName(sid){
  if(sid === state.scannerId) return state.scannerName || "this scanner";
  const m = (state.fleetMembers || []).find(x=>String(x.sid || "").toLowerCase() === String(sid).toLowerCase());
  return m ? m.name : "unit " + String(sid).slice(-4);
}
const short = n=>String(n).replace(/^CFLO-(MINI-|CYD-)?/i, "");

// Shared-axis RSSI timeline: x = time over all units' samples, y = -100..-30 dBm. Inline SVG, theme colours via CSS.
function timeline(us){
  const pts = us.flatMap(u=>u.rs);
  if(pts.length < 2) return "";
  const t0 = Math.min(...pts.map(p=>p[0])), t1 = Math.max(...pts.map(p=>p[0]));
  if(t1 <= t0) return "";
  const W = 300, H = 70, x = t=>((t - t0) / (t1 - t0)) * (W - 8) + 4, y = r=>H - 4 - ((Math.max(-100, Math.min(-30, r)) + 100) / 70) * (H - 8);
  let svg = `<svg class="fltl" viewBox="0 0 ${W} ${H}" preserveAspectRatio="none" role="img" aria-label="Signal per unit over time">`;
  svg += `<line class="fltlax" x1="4" y1="${H - 4}" x2="${W - 4}" y2="${H - 4}"/>`;
  for(const u of us){
    if(!u.rs.length) continue;
    const c = unitColor(u.sid);
    const d = u.rs.map((p, i)=>(i ? "L" : "M") + x(p[0]).toFixed(1) + " " + y(p[1]).toFixed(1)).join(" ");
    if(u.rs.length > 1) svg += `<path d="${d}" fill="none" stroke="${c}" stroke-width="1.5"/>`;
    for(const p of u.rs) svg += `<circle cx="${x(p[0]).toFixed(1)}" cy="${y(p[1]).toFixed(1)}" r="2.2" fill="${c}"/>`;
  }
  svg += `</svg><div class="fltlx sub"><span>${hm(t0)}</span><span>-30 … -100 dBm</span><span>${hm(t1)}</span></div>`;
  return svg;
}

function render(){
  const el = ensureBox();
  if(!el) return;
  const eng = state.engine;
  const mac = curMac;
  if(!mac || !eng || !eng.fleetRaw){ el.innerHTML = ""; return; }
  const raw = eng.fleetRaw();
  const us = unitsFor(raw, mac);
  const inFleet = !!state.fleetRole || raw.units.size >= 2;
  if(!us.length || (us.length < 2 && !inFleet)){ el.innerHTML = ""; return; }
  let h = `<div class="srvhead"><span class="material-symbols-outlined">hub</span><strong>Fleet</strong><span class="sub">&nbsp;${us.length} unit${us.length === 1 ? "" : "s"} logged it</span></div>`;
  for(const u of us){
    const per = u.periods.length ? " · " + u.periods.length + " visit" + (u.periods.length === 1 ? "" : "s") : "";
    h += `<div class="kv"><span class="k"><span class="unitdot" style="background:${unitColor(u.sid)}"></span>${esc(short(unitName(u.sid)))}</span>` +
         `<span class="vv">${hm(u.first)}${u.last > u.first ? "–" + hm(u.last) : ""} · ${u.n} row${u.n === 1 ? "" : "s"} · ` +
         `${u.rmax > -999 ? "max " + u.rmax + " / last " + u.rLast + " dBm" : "no RSSI"}${per} · ${esc(u.src.join(" "))}</span></div>`;
  }
  h += timeline(us);
  const last = Math.max(...us.map(u=>u.last || 0));
  const g = geometry(raw, last);
  const geo = g.mode === "spread" ? `The units were spread out (up to ${g.sepM} m apart): the stronger unit was probably nearer.`
    : g.mode === "near" ? `The units were ${g.sepM} m apart: signal differences mean little.`
    : g.mode === "together" ? `The units were together (${g.sepM} m apart): signal differences are antenna and placement, not distance.`
    : `Assumed together (joined units are within fleet radio range; no unit's own GPS to compare): signal differences mean little.`;
  h += `<div class="sub" style="margin-top:.3em">${esc(geo)} From the log: rows are written on first sight and every 5 min.</div>`;
  el.innerHTML = h;
}

function ensureBox(){
  let el = $("detFleet");
  if(el) return el;
  const after = $("detPhone") || $("detInfo");
  if(!after) return null;
  el = document.createElement("div");
  el.id = "detFleet"; el.className = "srvhist";
  after.after(el);
  return el;
}

function onPopup(){ curMac = popupMac(); render(); }

export function initFleetView(){
  const info = $("detInfo");
  if(info) new MutationObserver(onPopup).observe(info, { childList:true });
  const dlg = $("detDlg");
  if(dlg) dlg.addEventListener("close", ()=>{ curMac = ""; });
  if(state.engine) state.engine.onEngineChange(()=>{ const d = $("detDlg"); if(curMac && d && d.open) render(); });
}
