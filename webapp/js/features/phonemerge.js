// "Heard only by this phone": on the Scanner page, below "Also in range", the devices the phone's OWN scan
// (features/phonescan.js, Phone page) hears that the connected scanner doesn't have: neither in its live top 12
// (state.lastDetRows) nor among the devices present in its log (state.engine.presentDevices()).
// Phone-side fleet merge, step 1: display only. The phone's rows are not logged or sent to the scanner (yet).
// Hooks: none in old modules (stale-module rule); the box is built here, like morelist.js. NEW file.
import { $ } from '../util/dom.js';
import { state } from '../state.js';
import { renderDetList } from './detections.js';

const PRESENT_S = 7 * 60;   // same window as morelist.js
let openRow = null;

function render(){
  const box = $("detsPhone"), list = $("detsPhoneList"), hdr = $("detsPhoneHdr");
  if(!box || !list) return;
  const ps = state.phoneScan;
  const live = state.connected && state.status && state.status.scan === "1";
  if(state.paused) return;   // the live list is frozen: keep this part frozen with it
  if(!ps || !ps.running() || !live || state.phoneFeedOn){ box.hidden = true; return; }   // feed on: the phone's rows are in the list itself (phonefeed.js)
  const seen = new Set((state.lastDetRows || []).map(r => String(r.mac || "").toUpperCase()));
  const eng = state.engine;
  if(eng && eng.presentDevices) for(const r of eng.presentDevices(PRESENT_S)) seen.add(String(r.mac || "").toUpperCase());
  const rows = ps.rows().filter(r => !seen.has(r.mac));
  const all = ps.rows().length;
  box.hidden = !rows.length;
  if(!rows.length){ list.innerHTML = ""; return; }
  if(hdr) hdr.innerHTML = `Heard only by this phone <span class="sub">· ${rows.length} of the phone's ${all} · not in the scanner's list or log</span>`;
  renderDetList(list, rows, { mode:"live", onRowClick:r => openRow && openRow(r), empty:"" });
}

// onRow: the Phone page's row opener (phonescan.js openRow: adds the maker / Classic details to the popup).
export function initPhoneMerge(onRow){
  openRow = onRow;
  const anchor = $("detsMore") || $("dets");
  if(anchor && !$("detsPhone")){
    const box = document.createElement("div");
    box.id = "detsPhone"; box.hidden = true;
    box.innerHTML = `<h4 id="detsPhoneHdr" class="detsmorehdr">Heard only by this phone</h4><div id="detsPhoneList" class="dets tall"></div>`;
    anchor.after(box);
  }
  setInterval(render, 2000);
}
