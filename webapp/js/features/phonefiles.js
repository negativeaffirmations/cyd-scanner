// Data page: "Phone scans" = the phone's OWN scan log files (features/phonelog.js), one per phone scan, kept in the
// phone's log cache (data/logcache.js) under the phone's scanner id. No scanner connection is needed for any of this:
// the files are already on the phone. Download (.cflo, else .jsonl), Map, Upload (one archive per scan; the server
// dedups rows that loglines already streamed) and Delete (never the file being recorded).
// logcache is imported as a namespace: listFor / remove are newer exports, and a stale cached logcache.js must not stop
// the page from loading (stale-module rule); without them the card just says so. NEW file.
import { state } from '../state.js';
import { $, esc, toast, saveBlob } from '../util/dom.js';
import * as lc from '../data/logcache.js';
import { phoneScannerId } from './phonelog.js';
import { openMap, plotCsvText } from './map.js';
import { joinLogParts } from '../data/parse.js';
import { buildCflo, cfloName, cfloSupported, CFLO_MAX } from '../data/cflo.js';
import { uploadCflo } from './cfloupload.js';
import { uploadSessionText, isPaired } from './remote.js';

const selected = new Set();   // cache keys
let busy = false;

const fmtSize = b=>b>=1048576 ? (b/1048576).toFixed(1)+" MB" : Math.max(1, Math.round(b/1024))+" KB";
const baseOf = m=>m.path.split("/").pop();
// "/phone/YYYYMMDD-HHMMSS.jsonl" -> "Nov 28, 9:45 PM" (the name is the phone's local start time)
function title(m){
  const r = /(\d{4})(\d{2})(\d{2})-(\d{2})(\d{2})(\d{2})/.exec(baseOf(m));
  if(!r) return baseOf(m);
  const d = new Date(+r[1], +r[2]-1, +r[3], +r[4], +r[5], +r[6]);
  return d.toLocaleString(undefined, {month:"short", day:"numeric", hour:"numeric", minute:"2-digit"});
}
const recordingPath = ()=>{ const n = state.phoneLogNow ? state.phoneLogNow() : null; return n ? n.path : ""; };
function files(){
  if(typeof lc.listFor !== "function") return null;
  return lc.listFor(phoneScannerId()).filter(m=>m.path && m.path.startsWith("/phone/"))
    .sort((a, b)=>baseOf(b).localeCompare(baseOf(a)));   // newest first (the name is the start time)
}
const selFiles = ()=>(files() || []).filter(m=>selected.has(m.key));
const uiBuild = ()=>{ const e = $("uiver"); return e ? e.textContent.replace(/\s+/g, " ").trim() : ""; };

function render(){
  const box = $("phFilesList"); if(!box) return;
  const fs = files();
  if(!fs){ box.innerHTML = '<div class="sub">Reload the page to see the phone\'s scan files.</div>'; buttons(); return; }
  for(const k of [...selected]) if(!fs.some(m=>m.key===k)) selected.delete(k);
  if(!fs.length){ box.innerHTML = '<div class="sub">— no phone scans yet (Phone page → start) —</div>'; buttons(); return; }
  const rec = recordingPath();
  box.innerHTML = fs.map(m=>{
    const sub = ["Phone scan", fmtSize(m.size)];
    if(m.path===rec) sub.push("recording");
    return `<label class="sessrow" title="${esc(m.path)}"><input type="checkbox" data-k="${esc(m.key)}"${selected.has(m.key)?" checked":""}>`+
      `<span class="sessmain"><span class="sesstitle">${esc(title(m))}</span>`+
      `<span class="sesssub">${esc(sub.join(" · "))}</span>`+
      `<span class="sessfile">Downloads as ${esc(cfloSupported() ? cfloName(baseOf(m)) : baseOf(m))}</span></span></label>`;
  }).join("");
  box.querySelectorAll("input[type=checkbox]").forEach(cb=>cb.addEventListener("change", ()=>{
    if(cb.checked) selected.add(cb.dataset.k); else selected.delete(cb.dataset.k);
    buttons();
  }));
  buttons();
}
function buttons(){
  const sel = selFiles(), n = sel.length, ok = n>0 && !busy;
  $("phFilesDlBtn").disabled = !ok;
  $("phFilesMapBtn").disabled = !ok;
  $("phFilesUpBtn").disabled = !(ok && isPaired());
  const rec = recordingPath();
  $("phFilesDelBtn").disabled = !ok || sel.every(m=>m.path===rec);
  const all = files() || [];
  $("phFilesAll").checked = n>0 && n===all.length;
  $("phFilesInfo").textContent = n ? n+" scan"+(n>1?"s":"")+" · "+fmtSize(sel.reduce((s, m)=>s+m.size, 0)) : "";
}

async function blobOf(m){
  const b = await lc.getBlob(m);
  if(!b) throw new Error(baseOf(m)+" is no longer on this phone");
  return b;
}
async function run(what, fn){
  if(busy) return;
  busy = true; buttons();
  try{ await fn(); }
  catch(e){ toast(what+" failed: "+e.message, {err:true}); }
  finally{ busy = false; render(); }
}
const pause = ms=>new Promise(r=>setTimeout(r, ms));
async function archive(m){
  const b = await blobOf(m);
  return buildCflo([{blob:b, device_path:m.path}], {ownerSid:phoneScannerId(), scanKey:m.fileId || "", build:uiBuild()});
}

function download(){
  run("Download", async()=>{
    let k = 0;
    for(const m of selFiles()){
      if(k++) await pause(400);
      if(cfloSupported()){
        toast("Packing "+baseOf(m)+"…", {work:true, sticky:true});
        const a = await archive(m);
        if(a) saveBlob(new Blob([a.blob], {type:"application/octet-stream"}), cfloName(baseOf(m)));   // octet-stream: Android keeps the name
      } else saveBlob(new Blob([await blobOf(m)], {type:"application/octet-stream"}), baseOf(m));
    }
  });
}
function map(){
  run("Map", async()=>{
    const sel = selFiles().sort((a, b)=>baseOf(a).localeCompare(baseOf(b)));
    const texts = [];
    for(const m of sel) texts.push(await (await blobOf(m)).text());
    const name = sel.length===1 ? baseOf(sel[0]) : "phone-"+sel.length+"scans.jsonl";
    plotCsvText(joinLogParts(texts), name, true);   // local: a unit switch keeps it on the Map
    openMap();
    toast("Mapped "+name+".");
  });
}
function upload(){
  if(!isPaired()){ toast("Not paired — pair a server in Settings.", {err:true}); return; }
  run("Upload", async()=>{
    let ok = 0, fail = 0, noCflo = !cfloSupported() || !state.remoteApi;
    for(const m of selFiles()){
      let r = "fallback";
      if(!noCflo){
        const a = await archive(m);
        if(!a) continue;
        if(a.blob.size > CFLO_MAX){ toast(baseOf(m)+" is too big to upload.", {err:true}); fail++; continue; }
        r = await uploadCflo(a.blob, a.manifest, cfloName(baseOf(m)));
        if(r==="fallback") noCflo = true;
      }
      if(r==="fallback"){
        const t = await (await blobOf(m)).text(), i = t.lastIndexOf("\n");
        r = await uploadSessionText(i<0 ? "" : t.slice(0, i+1), baseOf(m));
      }
      if(r==="auth") return;
      if(r===true) ok++; else fail++;
    }
    if(ok+fail>1) toast("Uploaded "+ok+" of "+(ok+fail)+" phone scans.", fail ? {err:true} : undefined);
  });
}
function del(){
  const rec = recordingPath();
  const sel = selFiles().filter(m=>m.path!==rec);
  if(!sel.length) return;
  if(!confirm("Delete "+sel.length+" phone scan"+(sel.length>1?"s":"")+" from this phone?\nThis is the only copy on the phone (a server copy is not touched). This cannot be undone."+(sel.length<selFiles().length ? "\n(The scan being recorded is kept.)" : ""))) return;
  run("Delete", async()=>{
    let n = 0;
    for(const m of sel) if(await lc.remove(m)){ n++; selected.delete(m.key); }
    toast("Deleted "+n+" phone scan"+(n===1?"":"s")+".");
  });
}
export function initPhoneFiles(){
  if(!$("phFilesList")) return;
  $("phFilesAll").addEventListener("change", e=>{
    selected.clear();
    if(e.target.checked) (files() || []).forEach(m=>selected.add(m.key));
    render();
  });
  $("phFilesDlBtn").addEventListener("click", download);
  $("phFilesMapBtn").addEventListener("click", map);
  $("phFilesUpBtn").addEventListener("click", upload);
  $("phFilesDelBtn").addEventListener("click", del);
  if(lc.onCacheChange) lc.onCacheChange(()=>{ if(!busy) render(); });   // a flush (every 5 s while recording) or a delete
  if(lc.ready) lc.ready.then(render); else render();
  // A scan's last flush lands BEFORE phonelog.js closes the file, so a start / stop alone may not change the cache:
  // re-render when the file being recorded changes.
  let lastRec = recordingPath();
  setInterval(()=>{ const r = recordingPath(); if(r!==lastRec){ lastRec = r; if(!busy) render(); } }, 1000);
}
