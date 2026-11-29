// phoneble.js — Settings → Device(s) → "Phone scans Bluetooth" card (fw >= 0.50.0; firmware src/host_common/phone_rows.h).
// The scanner reports STATUS part 3 phb=<0 off | 1 on, standing by | 2 active> and takes CMD "O:<0|1>" (saved on the
// scanner). Active = the phone has sent its own scan (features/phonefeed.js) with the screen on for 30 s: the scanner's
// C5 then skips Bluetooth. Older firmware sends no phb=, so the card stays hidden. Same pattern as gattid.js. NEW file.
import { $, log } from '../util/dom.js';
import { enc } from '../config.js';
import { state } from '../state.js';

let holdUntil = 0;   // after a change, keep the user's choice until the scanner's STATUS echoes it

function render(){
  const card = $("phbCard"), box = $("phbOn"), info = $("phbInfo");
  if(!card || !box) return;
  const v = state.connected && state.status ? state.status.phb : undefined;
  const known = v === "0" || v === "1" || v === "2";
  card.style.display = known ? "" : "none";
  if(!known) return;
  box.disabled = false;
  if(Date.now() >= holdUntil) box.checked = v !== "0";
  if(info){
    const ps = state.phoneScan, scanning = !!(ps && ps.running && ps.running());
    info.textContent = v === "2" ? "Active: the scanner's Bluetooth scan is off; this phone covers Bluetooth."
      : v === "1" ? (scanning ? "Waiting: the phone needs to send its scan with the screen on for 30 s." : "Standing by: start the phone scan (Phone page) to hand Bluetooth over.")
      : "";
  }
}

export function initPhoneBle(){
  const box = $("phbOn");
  if(box) box.addEventListener("change", async ()=>{
    if(!state.connected || !state.chars.cmd) return;
    holdUntil = Date.now() + 5000;
    try{ await state.chars.cmd.writeValue(enc.encode("O:" + (box.checked ? "1" : "0"))); log("Phone scans Bluetooth: " + (box.checked ? "on." : "off.")); }
    catch(e){ holdUntil = 0; log("Could not change the phone Bluetooth setting: " + e.message); render(); }
  });
  setInterval(render, 1000);
  render();
}
