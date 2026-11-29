// Threat-category breakdown (mirrors the CYD HOME readout): one chip per category with a live
// threat device, coloured by its worst tier, severity-sorted. Tap a chip -> device list modal ->
// device detail modal (reuses the detDlg modal; no per-detection GPS in the live stream).
import { state } from '../state.js';
import { $, esc } from '../util/dom.js';
import { tierNum, flagBadges, wifiRoles } from '../util/format.js';
import { TIER_COL, TIER_NAMES, FLAG_BADGES, CAT_COL } from '../config.js';
import { fillDetailWhitelist } from './whitelist.js';
import { renderDetailMap } from './detail.js';
import { getSightings, haveAnyFix } from './sightings.js';
import { viaColor } from './unitcolors.js';

// DETS v5 category id -> name (must match the CYD's Category enum order).
const CAT_NAMES = ["","Flock","Axon","ALPR","Cam","Ring","Raven","Glass","Tracker","Drone","Deauth","Flipper","Skim","Other"];
// What signatures each category matches (shown atop the category device list).
const CAT_DESC = ["",
  "Flock OUIs, SoftAP SSID, GATT UUID",
  "Axon OUIs + name prefixes (AB#/AXON)",
  "ALPR OUIs (Motorola / Genetec)",
  "Camera OUIs (Wyze / Hikvision / Axis / Arlo)",
  "Ring camera / doorbell OUIs",
  "Raven BLE service UUIDs (0x3100–0x3500)",
  "Smart-glasses BLE company IDs / UUIDs (Meta / Snap)",
  "Find My + tracker BLE UUIDs (Tile / AirTag / SmartTag)",
  "OpenDroneID presence (BLE 0xFFFA / Wi-Fi IE)",
  "Deauth frames / evil-twin APs / pwnagotchi",
  "Flipper Zero OUI / BLE UUID / name",
  "Card-skimmer BLE modules",
  "Suspected device, no specific category match"];

const rowTier = r => typeof r.tier === "number" ? r.tier : tierNum(r.tier);

// Threat categories shown as cards: the full fixed taxonomy Flock..Skim (ids 1..12), always, 3 per
// row — exactly like the CYD HOME readout (Other=13 is not carded). Each card's outline is its
// category colour at ALL times (so the user associates a hue with each threat before ever seeing
// one); the fill is grey at 0 and a tint of that colour when the count is > 0.
const CAT_SHOWN = 12;
// The phone's OWN scan (features/phonescan.js, state.phoneScan): its rows the scanner's list doesn't have are added, so
// the tiles and a tile's device list count what the phone hears too (one row per MAC: the scanner's row wins, it knows
// whitelisting). Only rows heard lately (BLE 60 s, a manual Classic scan 5 min), so a stopped phone scan drops out.
function withPhone(rows){
  const ps = state.phoneScan, base = rows||[];
  if (!ps || !ps.rows) return base;
  const now = Date.now(), have = new Set(base.map(r=>String(r.mac||"").toUpperCase()));
  const extra = ps.rows().filter(r=> r.last && now - r.last < (r.classic ? 300000 : 60000) && !have.has(String(r.mac||"").toUpperCase()));
  return extra.length ? base.concat(extra) : base;
}
export function renderCatChips(rows){
  const el = $("catChips"); if (!el) return;
  const cnt = {};
  withPhone(rows).forEach(r=>{
    const tn = rowTier(r), c = r.cat||0;
    if (r.muted || tn < 1 || !c || c > CAT_SHOWN) return;   // threats only, categorized, not whitelisted
    cnt[c] = (cnt[c]||0) + 1;
  });
  let html = "";
  for (let c = 1; c <= CAT_SHOWN; c++){
    const n = cnt[c]||0, col = CAT_COL[c]||"#8b949e", hot = n > 0;
    html += `<button class="tcard${hot?" hot":""}" data-cat="${c}" `+
      `style="border-color:${col};${hot?`background:${col}22;`:""}">`+
      `<span class="tn">${esc(CAT_NAMES[c]||"?")}</span>`+
      `<span class="tc" style="color:${hot?col:""}">${n}</span></button>`;
  }
  el.style.display = "grid";
  el.innerHTML = html;
  el.querySelectorAll(".tcard").forEach(b=>{ b.onclick = ()=> openCatModal(+b.dataset.cat); });
}
function catRows(catId){
  return withPhone(state.lastDetRows).filter(r=> (r.cat||0)===catId && !r.muted && rowTier(r)>=1)
    .sort((a,b)=> (rowTier(b)-rowTier(a)) || (b.rssi-a.rssi));
}
export function openCatModal(catId){
  const rows = catRows(catId);
  $("catTitle").textContent = (CAT_NAMES[catId]||"Category") + " — " + rows.length + " device(s)";
  $("catDesc").textContent = CAT_DESC[catId] || "";
  const el = $("catList");
  if (!rows.length){
    el.innerHTML = '<div class="sub" style="padding:6px">No devices in this category right now.</div>';
  } else {
    el.innerHTML = rows.map((r,ri)=>{
      const tn = rowTier(r), nm = esc(r.name) || esc(r.mac) || "&lt;hidden&gt;";
      return `<div class="det clk" data-ri="${ri}"><span class="tiercol"><span class="badge b${tn}"></span></span>`+
             `<span class="nm t${tn}">${nm}${flagBadges(r.flags||0)}</span>`+
             `<span class="rssi">${r.rssi} dBm</span></div>`;
    }).join("");
    el.querySelectorAll(".det[data-ri]").forEach(d=>{ d.onclick = ()=> openLiveDetail(rows[+d.dataset.ri]); });
  }
  $("catDlg").showModal();
}
// Live-detection detail (reuses the detDlg modal). The live DETS stream carries no per-detection
// GPS, so the map plots this device's SIGHTING TRAIL — the phone's own positions each time the MAC
// was seen this session (see sightings.js). Shown when a live row OR a category-modal row is tapped;
// carries the whitelist add/manage action.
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

export function openLiveDetail(r){
  const tn = rowTier(r);
  const sig = (r.sources||[]).slice().sort((a,b)=>b.rssi-a.rssi).map(s=>s.tag+" "+s.rssi+" dBm").join(", ") || "?";
  const rowsKv = [["Name", r.name||r.mac||"<hidden>"], ["MAC", r.mac],
    ["Category", CAT_NAMES[r.cat||0] || "Other"],
    ["Signals", sig],
    ...(()=>{ const ro = wifiRoles((r.sources||[]).map(s=>s.tag)); return ro.length ? [["Wi-Fi role", ro.join(" + ")]] : []; })(),
    ["Strongest RSSI", r.rssi + " dBm"], ["Threat tier", TIER_NAMES[tn] || "none"]];
  // fleet (DETS v9): one coloured dot per unit (unitcolors.js), with that unit's own RSSI when known (DETS v10 `units`)
  if (r.via & ~1) rowsKv.push(["Seen by", null, `<span class="seenby">` + viaUnits(r.via).map(u => {
    const rs = r.units && r.units[u.k] != null ? ` ${r.units[u.k]} dBm` : "";
    const short = String(u.name).replace(/^CFLO-(MINI-|CYD-)?/i, "");   // the unit's own word; the full name in the tooltip
    return `<span class="seenu" title="${esc(u.name).replace(/"/g, "&quot;")}"><span class="unitdot" style="background:${viaColor(u.k)}"></span>${esc(short)}${rs}</span>`;
  }).join("") + `</span>`]);
  if (r.muted) rowsKv.push(["Whitelisted","yes (muted)"]);
  if (r.cid) rowsKv.push(["BLE company", r.cid]);
  if (r.flags) rowsKv.push(["Flags", FLAG_BADGES.filter(f=>r.flags&f[0]).map(f=>f[2]).join(", ")]);
  if (r.ie && !/^0+$/.test(r.ie)) rowsKv.push(["IE fingerprint", r.ie]);
  const rid = (state.rids||{})[String(r.mac||"").toLowerCase()];   // DETS v6 Remote-ID, if this MAC is an emitter
  if (rid){
    if (rid.uas) rowsKv.push(["Remote-ID · UAS ID", rid.uas]);
    if (rid.oid) rowsKv.push(["Remote-ID · Operator ID", rid.oid]);
    if (rid.h != null) rowsKv.push(["Remote-ID · Height", rid.h + " m"]);
    if (rid.alt != null) rowsKv.push(["Remote-ID · Geo alt", rid.alt + " m"]);
    if (rid.spd != null) rowsKv.push(["Remote-ID · Speed", rid.spd.toFixed(1) + " m/s"]);
    if (rid.hdg != null) rowsKv.push(["Remote-ID · Heading", rid.hdg + "°"]);
  }
  $("detInfo").innerHTML = rowsKv.map(([k,v,html])=>   // html: a pre-escaped value (the Seen by dots)
    `<div class="kv"><span class="k">${k}</span><span class="vv t${k==="Threat tier"?tn:0}">${html != null ? html : esc(String(v))}</span></div>`).join("");
  fillDetailWhitelist(r.mac, r.muted);
  const pts = getSightings(r.mac);
  const msg = pts.length ? "" : (haveAnyFix()
    ? "No GPS-tagged sightings yet — move while scanning to map where this device is seen."
    : "Enable GPS (Sync time & GPS in Settings) to map where devices are seen.");
  renderDetailMap(pts, msg, rid ? {dlat:rid.dlat, dlon:rid.dlon, olat:rid.olat, olon:rid.olon} : undefined);
  $("detDlg").showModal();
}

function countCats(rows){
  const cnt = {};
  (rows||[]).forEach(r=>{ const tn = rowTier(r), c = r.cat||0;
    if (r.muted || tn < 1 || !c || c > CAT_SHOWN) return; cnt[c] = (cnt[c]||0) + 1; });
  return cnt;
}
// Scanner "Threats" card: one labelled pill per ACTIVE category ("Flock 2", CAT_COL outline + tint),
// most devices first, wrapping onto more lines as needed; "No active threats" when none. The whole
// card is one tap target -> the breakdown modal listing every category.
export function renderScanCounts(rows){
  const el = $("scanCounts"); if (!el) return;
  const cnt = countCats(rows);
  const act = [];
  for (let c = 1; c <= CAT_SHOWN; c++) if (cnt[c]) act.push(c);
  act.sort((a,b)=> cnt[b]-cnt[a] || a-b);
  el.innerHTML = act.length ? act.map(c=>{ const col = CAT_COL[c]||"#8b949e";
      return `<span class="tpill" style="border-color:${col};background:${col}33;color:${col}">`+
        `${esc(CAT_NAMES[c])} <b>${cnt[c]}</b></span>`; }).join("")
    : '<span class="sub">No active threats</span>';
  const card = $("threatCard");
  if (card) card.onclick = openThreatsModal;
}
// Threats breakdown modal: every category as a row (color swatch + name + count), active (count>0)
// first then enum order; tap a row -> that category's device list.
export function openThreatsModal(){
  const cnt = countCats(state.lastDetRows);
  const order = [];
  for (let c = 1; c <= CAT_SHOWN; c++) order.push(c);
  order.sort((a,b)=> (cnt[b]||0)-(cnt[a]||0) || a-b);   // active first, then enum order
  $("threatsList").innerHTML = order.map(c=>{ const n = cnt[c]||0, col = CAT_COL[c]||"#8b949e";
    return `<div class="det clk" data-cat="${c}">`+
      `<span class="tiercol"><span class="swatch" style="background:${col}"></span></span>`+
      `<span class="nm"${n?"":' style="opacity:.55"'}>${esc(CAT_NAMES[c])}</span>`+
      `<span class="rssi"${n?` style="color:${col};font-weight:700"`:""}>${n}</span></div>`;
  }).join("");
  $("threatsList").querySelectorAll(".det[data-cat]").forEach(d=>{
    d.onclick = ()=>{ $("threatsDlg").close(); openCatModal(+d.dataset.cat); };
  });
  $("threatsDlg").showModal();
}
