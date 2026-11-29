// "Fleet coverage" dialog (fleet correlation, increment 3): a health check of this scan across the fleet units, from the
// phone's live copy of the leader's logs (analysis/engine.js per-unit records -> analysis/fleetcorr.js coverage(),
// geometry(), multiUnitThreats()). Together / spread status; per unit: devices this scan, in range now, heard only by
// it, per source; overlap per source; GAPS = 5-min stretches where a unit was logging but nothing for a source its plan
// covered (a phone holding its BLE is marked, by design); threats heard by 2+ units (tap -> device popup).
// Opened from Settings → Fleet ("Coverage this scan") and the Scan summary dialog. Computes only while open (every 5 s).
// Creates its own dialog and buttons: no hooks in old modules (stale-module rule). NEW file.
import { $, esc } from '../util/dom.js';
import { state } from '../state.js';
import { unitColor } from './unitcolors.js';
import { openLiveDetail } from './categories.js';
import { coverage, geometry, multiUnitThreats, unitsFor } from '../analysis/fleetcorr.js';

const hm = t=>{ if(!isFinite(t) || !t) return "now"; const d = new Date(t * 1000); return String(d.getUTCHours()).padStart(2, "0") + ":" + String(d.getUTCMinutes()).padStart(2, "0"); };
const nowLocal = ()=>Date.now() / 1000 - new Date().getTimezoneOffset() * 60;
const TIERN = { suspect:1, likely:2, confirmed:3 };
let timer = 0, threats = [];

function unitName(sid){
  if(sid === state.scannerId) return state.scannerName || "this scanner";
  const m = (state.fleetMembers || []).find(x=>String(x.sid || "").toLowerCase() === String(sid).toLowerCase());
  return m ? m.name : "unit " + String(sid).slice(-4);
}
const short = n=>String(n).replace(/^CFLO-(MINI-|CYD-)?/i, "");
const dot = sid=>`<span class="unitdot" style="background:${unitColor(sid)}"></span>`;

function render(){
  const body = $("fleetCovBody"); if(!body) return;
  const eng = state.engine;
  if(!eng || !eng.fleetRaw){ body.innerHTML = '<div class="sub">Needs the phone analysis (reload the page).</div>'; return; }
  const raw = eng.fleetRaw(), now = nowLocal();
  if(!raw.units.size){ body.innerHTML = '<div class="sub">Nothing in this scan\'s log copy yet. Connect to the fleet leader and keep the live copy on (Data page).</div>'; return; }
  const cov = coverage(raw, now), g = geometry(raw, now);
  let h = "";
  h += `<div class="sub fcstat">${esc(g.mode === "spread" ? `Units spread out, up to ${g.sepM} m apart.`
        : g.mode === "near" ? `Units ${g.sepM} m apart.`
        : g.mode === "together" ? `Units together (${g.sepM} m apart).`
        : "Assumed together: joined units are within fleet radio range; no unit's own GPS to compare.")}</div>`;
  h += `<table class="fctab"><thead><tr><th>Unit</th><th>Devices</th><th>In range</th><th>Only it</th><th>By source (only it)</th></tr></thead><tbody>`;
  for(const u of cov.units){
    const src = Object.entries(u.bySrc).sort().map(([t, b])=>`${esc(t)} ${b.devices} (${b.only})`).join(" · ");
    h += `<tr><td>${dot(u.sid)}${esc(short(unitName(u.sid)))}</td><td>${u.devices}</td><td>${u.here}</td><td>${u.only}</td><td class="sub">${src}</td></tr>`;
  }
  h += `</tbody></table>`;
  const ov = Object.entries(cov.overlap).sort();
  if(ov.length) h += `<div class="sub" style="margin-top:.4em">Overlap: ${ov.map(([t, o])=>`${esc(t)} ${o.multi} of ${o.one + o.multi} by 2+ units`).join(" · ")}. Units split the work by role, so little overlap is normal.</div>`;
  // gaps, newest first, the last 3 per unit
  let gh = "";
  for(const u of cov.units){
    const gs = u.gaps.slice(-3).reverse();
    for(const x of gs) gh += `<div class="kv"><span class="k">${dot(u.sid)}${esc(short(unitName(u.sid)))}</span><span class="vv${x.phone ? "" : " warn"}">${esc(x.src)} quiet ${hm(x.t0)}–${hm(x.t1)}${x.phone ? " · the phone held its Bluetooth" : ""}</span></div>`;
  }
  h += `<div class="srvsub" style="margin-top:.6em">Gaps</div>` + (gh || `<div class="sub">None: every unit logged each source its role covers.</div>`);
  threats = multiUnitThreats(raw);
  h += `<div class="srvsub" style="margin-top:.6em">Threats heard by several units</div>`;
  if(!threats.length) h += `<div class="sub">None.</div>`;
  else h += threats.slice(0, 20).map((d, i)=>`<div class="sessrow fcthreat" role="button" tabindex="0" data-i="${i}"><span class="badge b${TIERN[d.tier] || 0}"></span>` +
    `<span class="grow">${esc(d.name || d.mac)}${d.sig ? ` <span class="sub">· ${esc(d.sig)}</span>` : ""}</span>` +
    `<span class="sub">${d.units.map(u=>dot(u.sid) + hm(u.first)).join(" ")}</span></div>`).join("");
  body.innerHTML = h;
}

function ensureDlg(){
  let dlg = $("fleetCovDlg");
  if(dlg) return dlg;
  dlg = document.createElement("dialog");
  dlg.id = "fleetCovDlg";
  dlg.innerHTML = `<div class="modalhdr"><strong>Fleet coverage <span class="sub">this scan</span></strong><button class="xbtn" data-r="x" aria-label="Close">&times;</button></div>` +
                  `<div id="fleetCovBody"></div>`;
  document.body.appendChild(dlg);
  dlg.querySelector('[data-r="x"]').addEventListener("click", ()=>dlg.close());
  dlg.addEventListener("close", ()=>{ clearInterval(timer); timer = 0; });
  dlg.addEventListener("click", e=>{
    const b = e.target.closest(".fcthreat"); if(!b) return;
    const d = threats[+b.dataset.i]; if(!d) return;
    const us = unitsFor(state.engine.fleetRaw(), d.mac);
    const best = us.reduce((m, u)=>Math.max(m, u.rmax), -999);
    dlg.close();
    openLiveDetail({ mac:d.mac, name:d.name || d.mac, tier:TIERN[d.tier] || 0, rssi:best > -999 ? best : "?", sources:[], flags:0, cat:0, via:1 });
  });
  return dlg;
}
export function openFleetCoverage(){
  const dlg = ensureDlg();
  render();
  if(!dlg.open) dlg.showModal();
  clearInterval(timer); timer = setInterval(render, 5000);
}

export function initFleetCover(){
  const card = $("fleetCard");
  if(card && !$("fleetCovBtn")){
    const b = document.createElement("button");
    b.id = "fleetCovBtn"; b.className = "secondary"; b.textContent = "Coverage this scan";
    b.addEventListener("click", openFleetCoverage);
    card.appendChild(b);
  }
  const cl = $("countsList");
  if(cl && !$("countsFleetBtn")){
    const b = document.createElement("button");
    b.id = "countsFleetBtn"; b.className = "secondary"; b.textContent = "Fleet coverage";
    b.style.marginTop = ".6em";
    b.addEventListener("click", ()=>{ const d = $("countsDlg"); if(d && d.open) d.close(); openFleetCoverage(); });
    cl.after(b);
  }
}
