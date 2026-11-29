// Fleet correlation: pure functions over the engine's read-only snapshot (engine.js fleetRaw()), no DOM, no state.
// Used by features/fleetview.js (device popup "Fleet" section) and features/fleetcover.js (Fleet coverage dialog).
// Design: architect plan 2026-11-29 (HANDOFF). Facts that shape it:
//  - a joined member stamps the FLEET position, so a unit's own position is known only from its "devpos" lines or rows
//    it logged with pos_src gps / phone; joined units are within ESP-NOW range anyway, so "together" is the default;
//  - coverage is split by role on purpose (the "plan" in fleet lines), so a missing source is a gap only when the
//    unit's plan covers it; a phone holding a unit's BLE ("phoneble" on:1) explains a quiet BLE stretch.
// Times are LOCAL epoch seconds (as in the logs). Stateless: a second module instance would be harmless. NEW file.

export const TOGETHER_M = 150, SPREAD_M = 300, PAIR_S = 60, GEO_WINDOW_S = 300;
const BUCKET_S = 300;

const R = 6371000, rad = x=>x * Math.PI / 180;
function distM(a, b){
  const dLat = rad(b.lat - a.lat), dLon = rad(b.lon - a.lon);
  const h = Math.sin(dLat / 2) ** 2 + Math.cos(rad(a.lat)) * Math.cos(rad(b.lat)) * Math.sin(dLon / 2) ** 2;
  return 2 * R * Math.asin(Math.min(1, Math.sqrt(h)));
}
const tierRank = t=>t === "confirmed" ? 3 : t === "likely" ? 2 : t === "suspect" ? 1 : 0;

// Every unit's view of one device, earliest first: [{sid, first, last, n, rmax, rLast, src:[..], periods, rs}].
export function unitsFor(raw, mac){
  const d = raw && raw.devices.get(String(mac || "").toUpperCase());
  if(!d || !d.per) return [];
  return [...d.per.entries()].map(([sid, p])=>({ sid, first:p.first, last:p.last, n:p.n, rmax:p.rmax, rLast:p.rLast,
    src:[...p.src], periods:p.periods.slice(), rs:p.rs.slice() })).sort((a, b)=>(a.first || 0) - (b.first || 0));
}

// Together or spread around time t: {mode:"together"|"near"|"spread"|"assumed", sepM, pairs, noFix:[sid..]}.
// A pair's separation is measured only between the two units' OWN fixes taken within PAIR_S of each other, inside the
// GEO_WINDOW_S before t. "spread" needs > SPREAD_M in two such samples >= PAIR_S apart (one GPS jump is not a split).
// Units without own fixes are listed in noFix: they are joined, so within fleet radio range ("assumed together").
export function geometry(raw, t){
  const out = { mode:"assumed", sepM:null, pairs:0, noFix:[] };
  if(!raw) return out;
  const fx = [];
  for(const [sid, u] of raw.units){
    const f = u.fixes.filter(x=>x.t <= t && x.t >= t - GEO_WINDOW_S);
    if(f.length) fx.push({ sid, f }); else if(u.rows) out.noFix.push(sid);
  }
  let maxSep = null, far = [];
  for(let i = 0; i < fx.length; i++) for(let j = i + 1; j < fx.length; j++){
    for(const a of fx[i].f){
      let best = null;
      for(const b of fx[j].f) if(Math.abs(a.t - b.t) <= PAIR_S && (!best || Math.abs(a.t - b.t) < Math.abs(a.t - best.t))) best = b;
      if(!best) continue;
      const m = distM(a, best);
      out.pairs++;
      if(maxSep === null || m > maxSep) maxSep = m;
      if(m > SPREAD_M) far.push(a.t);
    }
  }
  if(!out.pairs) return out;
  out.sepM = Math.round(maxSep);
  far.sort((a, b)=>a - b);
  const spread = far.length >= 2 && far[far.length - 1] - far[0] >= PAIR_S;
  out.mode = spread ? "spread" : maxSep > TOGETHER_M ? "near" : "together";
  return out;
}

// Which sources a plan string covers, for the gap check. "full" / unknown = everything. Plan names:
// ap24+ap5+prom24+prom5+154+ble.
export function planSources(plan){
  if(!plan || plan === "full") return new Set(["2.4", "5G", "PRB", "BLE", "154"]);
  const p = new Set(String(plan).split("+")), s = new Set();
  if(p.has("ap24")) s.add("2.4");
  if(p.has("ap5")) s.add("5G");
  if(p.has("prom24")) s.add("PRB");   // only 2.4 GHz capture reliably hears probes; a 5 GHz-only window often hears none
  if(p.has("ble")) s.add("BLE");
  if(p.has("154")) s.add("154");
  return s;
}
function planAt(u, t){
  let cur = null;
  for(const [pt, plan] of u.plan) if(pt <= t) cur = plan;
  return cur;   // null = no plan line seen (solo / full)
}
// Intervals [t0, t1] during which a unit's BLE was held by a phone, from its phoneble lines.
function phoneBleSpans(raw, sid){
  const spans = [];
  let on = null;
  for(const e of raw.events || []){
    if(e.evt !== "phoneble" || (e.scanner || raw.sid) !== sid || !e.t) continue;
    if(e.on === 1 && on === null) on = e.t;
    else if(e.on === 0 && on !== null){ spans.push([on, e.t]); on = null; }
  }
  if(on !== null) spans.push([on, Infinity]);
  return spans;
}

// Fleet coverage of this scan. nowT = "now" (local epoch s) for "in range now".
// -> { units:[{sid, rows, devices, here, only, bySrc:{tag:{devices, only}}, gaps:[{t0, t1, src, phone}]}],
//      overlap:{tag:{one, multi}} }
// A gap = a 5-min slot in which the unit logged rows (it was up) but none for a source its plan covered then; a slot
// inside a phoneble on:1 span is marked phone:true (the phone held its BLE, by design). Adjacent slots are joined.
export function coverage(raw, nowT){
  const res = { units:[], overlap:{} };
  if(!raw) return res;
  const per = new Map();
  for(const sid of raw.units.keys()) per.set(sid, { sid, rows:raw.units.get(sid).rows, devices:0, here:0, only:0, bySrc:{}, gaps:[] });
  for(const d of raw.devices.values()){
    const us = d.per ? [...d.per.keys()] : [];
    const tags = d.src ? [...d.src] : [];
    for(const tag of tags){
      const o = res.overlap[tag] || (res.overlap[tag] = { one:0, multi:0 });
      const n = us.filter(u=>d.per.get(u).src.has(tag)).length;
      if(n >= 2) o.multi++; else if(n === 1) o.one++;
    }
    for(const u of us){
      const r = per.get(u); if(!r) continue;
      r.devices++;
      if(d.here && d.here.has(u) && d.per.get(u).last >= nowT - 7 * 60) r.here++;
      if(us.length === 1) r.only++;
      for(const tag of d.per.get(u).src){
        const b = r.bySrc[tag] || (r.bySrc[tag] = { devices:0, only:0 });
        b.devices++;
        if(us.length === 1) b.only++;
      }
    }
  }
  for(const [sid, u] of raw.units){
    const r = per.get(sid), spans = phoneBleSpans(raw, sid);
    const slots = [...u.buckets.keys()].sort((a, b)=>a - b);
    for(const slot of slots){
      const b = u.buckets.get(slot), t0 = slot * BUCKET_S, t1 = t0 + BUCKET_S;
      if(t1 > nowT) continue;   // the current slot isn't over: don't judge it yet
      const cover = planSources(planAt(u, t1));
      for(const tag of cover){
        if(b[tag]) continue;
        if(tag === "154" || tag === "PRB" && !Object.keys(b).some(k=>k !== "BLE")) continue;   // 15.4 is opt-in; a BLE-only slot says nothing about PRB
        const phone = tag === "BLE" && spans.some(([a, z])=>a < t1 && z > t0);
        const last = r.gaps[r.gaps.length - 1];
        if(last && last.src === tag && last.t1 === t0 && last.phone === phone) last.t1 = t1;
        else r.gaps.push({ t0, t1, src:tag, phone });
      }
    }
    res.units.push(r);
  }
  return res;
}

// Threat devices heard by 2+ units: [{mac, name, tier, sig, units:[{sid, first}]}], worst tier first.
export function multiUnitThreats(raw){
  const out = [];
  if(!raw) return out;
  for(const d of raw.devices.values()){
    if(!d.per || d.per.size < 2) continue;
    if(tierRank(d.tier) < 1 && !(d.flags && d.flags.size)) continue;
    out.push({ mac:d.mac, name:d.lastName || "", tier:d.tier || "", sig:d.sig || "",
               units:[...d.per.entries()].map(([sid, p])=>({ sid, first:p.first })).sort((a, b)=>a.first - b.first) });
  }
  return out.sort((a, b)=>tierRank(b.tier) - tierRank(a.tier));
}
