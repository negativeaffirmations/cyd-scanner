// Node test of fleet correlation (webapp/js/analysis/engine.js per-unit records + analysis/fleetcorr.js) over a
// GENERATED synthetic fleet log: made-up locally administered MACs and coordinates, nothing captured.
// Run: node tools/test-fleetcorr.mjs
globalThis.window = new EventTarget();
globalThis.document = { addEventListener(){}, visibilityState:"visible", querySelector(){ return null; }, getElementById(){ return null; } };
globalThis.localStorage = { m:{}, getItem(k){ return this.m[k] ?? null; }, setItem(k, v){ this.m[k] = String(v); }, removeItem(k){ delete this.m[k]; } };

const eng = await import("../webapp/js/analysis/engine.js");
const fc = await import("../webapp/js/analysis/fleetcorr.js");
eng.initEngine();

const ok = (c, m)=>{ console.log((c ? "PASS " : "FAIL ") + m); if(!c) process.exitCode = 1; };
const LEADER = "0a0000000001", MEMBER = "0a0000000002";
const T0 = 1795950000;   // local epoch seconds (any fixed value)
const L = [], F = [];   // leader's own file, leader's fleet file (member lines tagged "scanner")
const row = (arr, t, o)=>arr.push(JSON.stringify({ epoch:t, ms:(t - T0) * 1000, ...o }));
const DEV_BOTH = "06:00:00:00:00:01", DEV_LEADER = "06:00:00:00:00:02", DEV_MEMBER = "06:00:00:00:00:03";

// Plans: leader BLE share, member Wi-Fi (each unit writes its own "plan" line; the member's comes through the fleet file).
row(L, T0, { evt:"fleet", op:"plan", plan:"ble+ap24+ap5" });
row(F, T0, { scanner:MEMBER, evt:"fleet", op:"plan", role:"client", peer:LEADER, plan:"ap24+ap5+prom24+prom5+154" });   // a client's own plan line names its LEADER as peer
// 0-10 min: a threat heard by both (leader BLE, member 2.4), leader BLE-only device, member-only device.
for(let k = 0; k < 10; k++){
  const t = T0 + k * 60;
  row(L, t, { lat:40.0, lon:-74.0, pos_src:"gps", src:"BLE", mac:DEV_BOTH, rssi:-60 - k, tier:"likely", sig:"Test sig" });
  row(L, t, { lat:40.0, lon:-74.0, pos_src:"gps", src:"BLE", mac:DEV_LEADER, rssi:-70 });
  row(F, t, { scanner:MEMBER, lat:40.0, lon:-74.0, pos_src:"fleet", src:"2.4", mac:DEV_BOTH, rssi:-50, tier:"likely" });
  row(F, t, { scanner:MEMBER, lat:40.0, lon:-74.0, pos_src:"fleet", src:"PRB", mac:DEV_MEMBER, rssi:-80 });
}
// The member's own GPS next to the leader (devpos), then 500 m away at 20-25 min.
for(let k = 0; k < 10; k++) row(F, T0 + k * 60 + 5, { scanner:MEMBER, evt:"devpos", dlat:40.0001, dlon:-74.0, sats:7, used:0 });
for(let k = 0; k < 6; k++){
  const t = T0 + 1200 + k * 60;
  row(L, t, { lat:40.0, lon:-74.0, pos_src:"gps", src:"BLE", mac:DEV_LEADER, rssi:-70 });
  row(F, t + 5, { scanner:MEMBER, evt:"devpos", dlat:40.0045, dlon:-74.0, sats:7, used:0 });   // ~500 m north
  row(F, t, { scanner:MEMBER, pos_src:"fleet", lat:40.0, lon:-74.0, src:"2.4", mac:DEV_MEMBER, rssi:-80 });
}
// Leader: BLE gap 30-40 min, the first half of it explained by the phone holding BLE.
for(let k = 0; k < 2; k++) row(L, T0 + 1800 + k * 300, { lat:40.0, lon:-74.0, pos_src:"gps", src:"2.4", mac:"06:00:00:00:00:04", rssi:-65 });
row(L, T0 + 1790, { evt:"phoneble", on:1 });
row(L, T0 + 2090, { evt:"phoneble", on:0, why:"screen" });
// A presence period end for DEV_BOTH on the member.
row(F, T0 + 700, { scanner:MEMBER, evt:"lastseen", src:"2.4", mac:DEV_BOTH, first_ms:0, last_ms:540000, rssi_max:-50 });

eng.feedLinesForTest("aaaa0001", L.join("\n") + "\n", LEADER);
eng.feedLinesForTest("aaaa0002", F.join("\n") + "\n");
const raw = eng.fleetRaw();

// per unit / per device
const us = fc.unitsFor(raw, DEV_BOTH);
ok(us.length === 2 && us.map(u=>u.sid).sort().join() === [LEADER, MEMBER].sort().join(), "DEV_BOTH heard by both units");
const ul = us.find(u=>u.sid === LEADER), um = us.find(u=>u.sid === MEMBER);
ok(ul.n === 10 && ul.rmax === -60 && ul.rLast === -69 && ul.src.join() === "BLE", "leader view: 10 rows, max -60, last -69, BLE");
ok(um.periods.length === 1 && Math.round(um.periods[0][1] - um.periods[0][0]) === 540, "member presence period 0-540 s from its lastseen");
ok(fc.unitsFor(raw, DEV_LEADER).length === 1, "leader-only device has one unit");

// geometry
const g1 = fc.geometry(raw, T0 + 540);
ok(g1.mode === "together" && g1.sepM !== null && g1.sepM < 50, "first 10 min: together (" + g1.sepM + " m)");
const g2 = fc.geometry(raw, T0 + 1500);
ok(g2.mode === "spread" && g2.sepM > 400, "20-25 min: spread (" + g2.sepM + " m)");
ok(g1.noFix.length === 0 || !g1.noFix.includes(MEMBER), "member has own fixes (devpos)");

// coverage
const cov = fc.coverage(raw, T0 + 2400);
const cl = cov.units.find(u=>u.sid === LEADER), cm = cov.units.find(u=>u.sid === MEMBER);
ok(cl && cm && cl.only >= 2 && cm.only >= 1, "units: leader-only " + (cl && cl.only) + ", member-only " + (cm && cm.only));
ok(cov.overlap.BLE && cov.overlap.BLE.one >= 1, "overlap counted per source");
const bleGaps = cl.gaps.filter(g=>g.src === "BLE");
ok(bleGaps.length >= 1, "leader BLE gap found (" + bleGaps.map(g=>((g.t0 - T0) / 60) + "-" + ((g.t1 - T0) / 60) + (g.phone ? " phone" : "")).join(", ") + ")");
ok(bleGaps.some(g=>g.phone) && bleGaps.some(g=>!g.phone), "the phone-held part is marked, the rest is a real gap");
ok(!cm.gaps.some(g=>g.src === "BLE"), "member's plan has no BLE: no BLE gap for it");

// multi-unit threats
const mt = fc.multiUnitThreats(raw);
ok(mt.length === 1 && mt[0].mac === DEV_BOTH && mt[0].units.length === 2, "one threat heard by 2 units");
console.log(process.exitCode ? "SOME FAILED" : "all passed");
