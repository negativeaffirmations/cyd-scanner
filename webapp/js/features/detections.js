// Live detections (DETS stream) + the shared detection-row renderer (used by the live list and
// the Explore Scan Viewer).
//
// DETS: "D:<seq>:<n>" header then n rows (seq-tagged atomic snapshot, one row per MAC):
// seq tier mac bestRssi ie name srcList ("tag:rssi,tag:rssi") [ftier fscore muted flags cat cidLabel cid uuid sig] —
// v4 appended the decimal flag bits (iBeacon 8, Find My 16, Pwnagotchi 32, Evil Twin 64, Drone RID 128);
// the ftier/fscore/muted three (follow tier 0/1/2, follow score, muted flag) were added in v3;
// v5 appended the category id; v7 appends the BLE company maker label (empty if unknown), shown on the
// live list in addition to the MAC. Rows from older firmware have only the first 7 fields and parse fine.
// v8 appends the raw company ID (4 hex), the primary service UUID and the sig label (live-POST fields).
// v6 appends a trailing "R:<n>" Remote-ID block (n rows: mac uas dlat dlon olat olon h alt spd hdg oid).
import { state } from '../state.js';
import { $, esc } from '../util/dom.js';
import { onUnitReset } from '../unitreset.js';
import { tierNum, fmtTimecode, flagBadges } from '../util/format.js';
import { wifiRoles } from '../util/format.js';
import { renderCatChips, renderScanCounts, openLiveDetail } from './categories.js';
import { recordSightings } from './sightings.js';
import { maybePostLive } from './remote.js';
import { viaColor } from './unitcolors.js';   // one colour per scanner (by sid), the same everywhere in the app
import { threatTag } from './threattag.js';   // the threat named in its row
// Fleet "seen by" (DETS v9 `via`: bit 0 = the connected scanner, bit k = fleet member slot k). Names come from the
// Fleet card's member list (state.fleetMembers, set by features/fleet.js). Kept local to this module on purpose: a
// new export in a shared module would break a phone still holding a cached copy of it.
function viaUnits(via){
  const out = [];
  for (let k = 0; k < 8; k++) {
    if (!(via & (1 << k))) continue;
    const m = k === 0 || k === 7 ? null : (state.fleetMembers || []).find(x => x.slot === k);
    const name = k === 0 ? (state.scannerName || "this scanner") : k === 7 ? "this phone" : (m ? m.name : "member " + k);   // bit 7 = the phone's own scan (phonefeed.js)
    const tail = String(name).split(/[-\s]/).filter(Boolean).pop() || "?";
    out.push({ k, name, letter: tail[0].toUpperCase() });
  }
  return out;
}
// DETS v10 per-unit RSSI list "<bit>:<rssi>,..." -> {bit: rssi}; null when empty (non-fleet row / older firmware).
function unitRssi(s){
  const o = {};
  for (const x of (s||"").split(",")) { const [b, r] = x.split(":"); if (b !== undefined && r !== undefined && r !== "") o[+b] = +r; }
  return Object.keys(o).length ? o : null;
}


let detState = { expect:0, rows:[], rendered:false };
let curSeq = -1;
let emptyStreak = 0;

// If the current snapshot accumulated rows but never reached its expected count
// (a row or the header was lost over BLE), show what we have instead of dropping it.
function flushPendingDets(){
  if (detState.rows.length && !detState.rendered) {
    renderDets(detState.rows); detState.rendered = true; emptyStreak = 0;
  }
}
// DETS v6 Remote-ID block ("R:<n>" + n 11-field rows, after the detection rows). Staged until complete,
// then swapped into state.rids atomically. ridDone = the current snapshot delivered a complete block; a
// snapshot that doesn't (emitter gone) clears state.rids when the next "D:" header arrives.
let ridExpect = 0, ridStage = null, ridDone = false;
const rnum = s => { const v = parseFloat(s); return Number.isFinite(v) ? v : null; };
function onRidRow(p){
  if (!ridStage || p.length < 11) return;
  const mac = p[0];
  ridStage[mac.toLowerCase()] = { mac, uas:p[1], dlat:rnum(p[2]), dlon:rnum(p[3]), olat:rnum(p[4]), olon:rnum(p[5]),
                                  h:rnum(p[6]), alt:rnum(p[7]), spd:rnum(p[8]), hdg:rnum(p[9]), oid:p[10] };
  if (Object.keys(ridStage).length >= ridExpect) {  // complete batch -> atomic replace
    state.rids = ridStage; ridStage = null; ridExpect = 0; ridDone = true;
  }
}
export function onDets(ev){
  const txt = new TextDecoder().decode(ev.target.value);
  if (txt.startsWith("R:")) {                       // Remote-ID block header: R:<n>
    ridExpect = parseInt(txt.slice(2),10) || 0;
    ridStage = ridExpect > 0 ? {} : null;
    return;
  }
  if (txt.startsWith("D:")) {                       // new snapshot header: D:<seq>:<n>
    const h = txt.slice(2).split(":");
    if (!ridDone) state.rids = {};                  // prior snapshot carried no (complete) RID block -> no stale RIDs
    ridDone = false; ridStage = null; ridExpect = 0;
    flushPendingDets();                             // render prior partial before starting fresh
    curSeq = parseInt(h[0],10);
    detState = { expect: parseInt(h[1],10) || 0, rows:[], rendered:false };
    if (detState.expect === 0 && ++emptyStreak >= 3) { renderDets([]); detState.rendered = true; }
    return;
  }
  const p = txt.split("\t");                        // seq tier mac rssi ie name srcList
  if (!Number.isFinite(+p[0])) {                    // not a detection row (seq is numeric): a RID row (MAC first)
    if (ridStage) onRidRow(p);                      // ...else its R: header was lost -> ignore
    return;
  }
  if (p.length < 7) return;                         // malformed/truncated
  const seq = +p[0];
  if (seq !== curSeq) {                             // header was lost -> rows start the snapshot
    flushPendingDets();
    curSeq = seq; detState = { expect:0, rows:[], rendered:false };
  }
  if (detState.rows.some(r => r.mac === p[2])) return;  // dedup by MAC within the snapshot
  const sources = p[6].split(",").filter(Boolean).map(x=>{
    const k = x.lastIndexOf(":");
    return {tag:x.slice(0,k), rssi:+x.slice(k+1)};
  });
  detState.rows.push({seq, tier:+p[1], mac:p[2], rssi:+p[3], ie:p[4], name:p[5], sources,
                      ftier: p.length>7 ? (+p[7]||0) : 0,   // DETS v3: follow tier (0/1/2)
                      fscore: p.length>8 ? (+p[8]||0) : 0,   // follow score 0..100
                      muted: p.length>9 ? p[9]==="1" : false,
                      flags: p.length>10 ? (+p[10]||0) : 0,     // DETS v4: notable flag bits
                      cat: p.length>11 ? (+p[11]||0) : 0,       // DETS v5: threat category id
                      cid: p.length>12 ? (p[12]||"") : "",      // DETS v7: BLE company maker label ("" if unknown)
                      cidHex: p.length>13 ? (p[13]||"") : "",   // DETS v8: raw company ID, 4 hex (live-POST `cid`)
                      uuid: p.length>14 ? (p[14]||"") : "",     // DETS v8: primary service UUID (4 or 32 hex)
                      sig: p.length>15 ? (p[15]||"") : "",      // DETS v8: sigdb/flag label (live-POST `sig`)
                      via: p.length>16 ? (+p[16]||1) : 1,       // DETS v9: fleet "seen by" mask (1 = this scanner only)
                      units: p.length>17 ? unitRssi(p[17]) : null,   // DETS v10: {viaBit: that unit's own RSSI}, fleet rows only
                      nsrc: p.length>18 ? (p[18]||"") : ""});  // DETS v11 (fw 0.47.0): name source g = GATT read, c = C5 name cache, "" = advertised
  if (detState.expect && detState.rows.length >= detState.expect) {
    renderDets(detState.rows); detState.rendered = true; emptyStreak = 0;  // atomic full replace
  }
}

const srcClass  = {"2.4":"src24", "5G":"src5", "BLE":"srcble", "PRB":"srcprb", "154":"src154"};  // row tint
const pillClass = {"2.4":"p24",   "5G":"p5",  "BLE":"pble",   "PRB":"pprb",   "154":"p154"};    // band pill

// Who made a row's device, for its vendor line: the BLE company (the scanner's label, else the Bluetooth SIG list), else
// the IEEE maker of the MAC's prefix (analysis/vendors.js; both lists load on first use, "…" until then). Never for a made-up
// address: locally administered (makerFor), random by the phone's address type, or a BLE address in the rotating-private
// range (top bits 01) when no type is known -- the firmware's vendor rule (groupName). "" = unknown.
function vendorOf(r, viewer){
  const v = state.vendors;
  // Explore rows carry the raw 4-hex id; live rows a label (or cidHex); a phone Classic row's cid is its device class, not a maker.
  const hex = viewer ? r.cid : r.cidHex;
  const mk = r.classic ? "" : (!viewer && r.cid) || (hex && /^[0-9a-f]{1,4}$/i.test(hex) && !/^0+$/.test(hex) && v ? v.companyFor(hex) : "");
  if (mk === null) return "…";
  if (mk && !/^0x[0-9a-f]+$/i.test(mk)) return mk;
  const ble = viewer ? r.source === "BLE" : (r.sources || []).some(s => s.tag === "BLE");
  const b0 = parseInt(String(r.mac || "").slice(0, 2), 16);
  if (r.atype === 1 || (ble && r.atype == null && (b0 & 0xC0) === 0x40)) return "";
  const m = v && r.mac ? v.makerFor(r.mac) : "";
  return m === null ? "…" : m || "";
}

// Shared detection-row renderer (live list + Explore viewer): TALL, 2-line, whole-row tappable ->
// opts.onRowClick(row). Line 1 = name (+ follow/flag markers) and strongest RSSI; line 2 = source
// pills + MAC (+ channel / timecode for viewer rows). Same .detrow styling for both so the two lists
// look identical (ui-component-reuse). Row is tinted + left-barred by its strongest source.
export function renderDetList(el, rows, opts){
  const viewer = opts.mode === "viewer";
  if (!rows.length){ el.innerHTML = '<div class="sub" style="padding:8px">'+opts.empty+'</div>'; return; }
  el.innerHTML = rows.map((r,ri)=>{
    const tn = typeof r.tier === "number" ? r.tier : tierNum(r.tier);
    const ft = viewer ? 0 : (r.ftier||0);                 // follow tier (live rows only)
    const muted = !viewer && r.muted;
    const fmk = ft>=1 ? `<span class="fmark f${ft}" title="${ft===2?'Possible follower':'Persistent'}">${ft===2?'⚑':'•'}</span> ` : "";
    const nm = fmk + (esc(r.name) || esc(r.mac) || "&lt;hidden&gt;") + (viewer ? "" : flagBadges(r.flags||0));
    const srcs = (viewer ? [{tag:r.source, rssi:r.rssi}] : (r.sources||[])).slice().sort((a,b)=>b.rssi-a.rssi);
    const tags = []; srcs.forEach(s=>{ if(!tags.includes(s.tag)) tags.push(s.tag); });  // distinct bands
    const pills = tags.map(t=>`<span class="sp ${pillClass[t]||""}">${esc(t)}</span>`).join("") || "?";
    const roles = wifiRoles(tags).map(x=>`<span class="sp prole">${x}</span>`).join("");  // AP / CLIENT pill(s)
    // Fleet: one small chip per unit that heard it -- only when a member did (a lone scanner looks unchanged).
    const vias = (!viewer && (r.via & ~1)) ? `<span class="vias">` + viaUnits(r.via).map(u =>
      `<span class="via" style="background:${viaColor(u.k)}" title="Seen by ${esc(u.name)}">${esc(u.letter)}</span>`).join("") + `</span>` : "";
    const sc = srcs.length ? (srcClass[srcs[0].tag] || "") : "";  // tint row by strongest source
    const extra = [esc(r.mac || "")];
    const vd = vendorOf(r, viewer);
    if (viewer && r.channel) extra.push("ch"+esc(r.channel));
    if (viewer) extra.push(fmtTimecode(r));
    const tt = threatTag(r);
    return `<div class="detrow clk ${sc}${muted?" muted":""}${ft===2?" following":""}" data-ri="${ri}">`+
           `<span class="tiercol"><span class="badge b${tn}"></span></span>`+
           `<div class="detmain">`+
             `<div class="r1"><span class="nm t${tn}">${nm}</span><span class="rssi">${r.rssi} dBm</span></div>`+
             `<div class="r2"><span class="sigcol">${pills}${roles}${vias}</span><span class="r2sub">${extra.filter(Boolean).join("  ·  ")}</span></div>`+
             `<div class="rv${vd ? "" : " none"}">${vd ? esc(vd) : "Unknown vendor"}</div>`+   // always there: rows keep one height
             (tt ? `<div class="r3">${tt}</div>` : "")+   // the threat itself (threattag.js), only on threat / alerted rows
           `</div></div>`;
  }).join("");
  el.querySelectorAll(".detrow[data-ri]").forEach(d=>{ d.onclick = ()=> opts.onRowClick && opts.onRowClick(rows[+d.dataset.ri]); });
}
// Live-list filter (from the Filters modal): keep rows whose tier/source pass. Counts + threat strip
// still reflect ALL detections — only the on-screen list is filtered.
function liveFilter(rows){
  const f = state.liveFilter; if (!f) return rows;
  return rows.filter(r=>{
    if (f.threats && (typeof r.tier==="number" ? r.tier : tierNum(r.tier)) < 1) return false;
    const tags = (r.sources||[]).map(s=>s.tag);
    if (tags.length && !tags.some(t=> f.src[t] !== false)) return false;
    return true;
  });
}
export function applyLiveFilter(){   // called when a Filters-modal control changes
  state.liveFilter = { threats: $("lfThreats").checked, src: {
    "2.4":$("lf24").checked, "5G":$("lf5").checked, "BLE":$("lfble").checked,
    "PRB":$("lfprb").checked, "154":$("lf154").checked } };
  renderDets(state.lastDetRows || []);
}
// Scan title indicator: 'radar' (live scan, sweeping) vs 'description' (a loaded log file).
export function setScanMode(live){
  const el = $("scanModeIcon"); if (!el) return;
  el.textContent = live ? "radar" : "description";
  el.title = live ? "Live scan" : "Loaded log";
}
export function renderDets(rows){   // live view
  state.lastDetRows = rows;
  recordSightings(rows);   // log each seen MAC at the phone's current GPS fix (for the detail-modal trail)
  maybePostLive(rows);     // opt-in: batch-POST this snapshot to the paired scan-analyzer server
  setScanMode(true);
  renderCatChips(rows);       // counts + strip reflect ALL detections, not the filtered subset
  renderScanCounts(rows);
  // PAUSE (mirrors the CYD g_viewFrozen): freeze only the list on the snapshot at pause time; the
  // counts/strip, sightings trail, and scanning/logging all keep running above.
  if (state.paused) return;
  const shown = liveFilter(rows);
  renderDetList($("dets"), shown, {mode:"live", onRowClick: openLiveDetail,
    empty: rows.length ? "No devices match the filters…" : "No devices in range yet…"});
}
// Pause/resume the live list view (CYD PAUSE). Freezes the on-screen rows while the scan keeps
// running; resume re-renders from the latest snapshot. Counts/strip/sightings never pause.
export function togglePause(){
  state.paused = !state.paused;
  paintPauseBtn();
  if (!state.paused) renderDets(state.lastDetRows || []);   // resume -> refresh to current data
}
onUnitReset(()=>{   // a different scanner is about to connect: forget the old one's snapshot buffers + Remote-ID
  detState = { expect:0, rows:[], rendered:false }; curSeq = -1; emptyStreak = 0;
  ridExpect = 0; ridStage = null; ridDone = false;
  state.rids = {}; state.lastDetRows = [];
});
export function resetPause(){ state.paused = false; paintPauseBtn(); }   // called on disconnect
function paintPauseBtn(){
  const b = $("pauseBtn"); if (!b) return;
  b.classList.toggle("paused", state.paused);
  const ic = b.querySelector(".material-symbols-outlined");
  if (ic) ic.textContent = state.paused ? "play_arrow" : "pause";
  b.title = state.paused ? "Resume the live list" : "Pause the live list";
  b.setAttribute("aria-label", b.title);
}
