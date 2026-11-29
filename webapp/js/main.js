// Entry point: wires every DOM event listener to its handler. Loaded as <script type="module">,
// which is deferred, so the DOM is ready by the time this runs.
import { $, log, toast } from './util/dom.js';
import { isCflo, readCflo } from './data/cflo.js';
import { joinLogParts } from './data/parse.js';
import { connect, reconnect, switchTo } from './ble/connection.js?v=20261116a';   // versioned with main.js (bump together): its exports change (a stale copy would break the import)
import { handleDevKeyHash, addPasted, forgetKey, renderKeysUI, askConfirm, answerConfirm, mayShareLocation } from './ble/auth.js';
import { toggleScan, newSession, reloadDb, setBrightness, setLock, sendSrcMask, sendSourcePref, syncTime } from './ble/commands.js';
import { downloadLog, downloadFilteredAll, downloadFilteredWifi } from './ble/download.js';
import { gpsOnce } from './gps.js';
import { refreshSessions, downloadSession, downloadSessionRange, deleteSession, wipeAllLogs, mapSelectedSession, exploreSelected, uploadSelectedSessions, selectAllSessions } from './features/sessions.js';
import { openExplore, applyExplore } from './features/explore.js';
import { openWhitelist, wlCmd, refreshWhitelist, addWhitelistRule, wlKindChanged } from './features/whitelist.js';
import { openMap, mapCurrent, renderMap, plotCsvText } from './features/map.js';
import { openFollowList } from './features/followers.js';
import { openStatusInfo, renderStatusInfo } from './features/statusinfo.js';
import { openCounts } from './features/counts.js';
import { reacquireWake } from './wakelock.js';
import { showPage } from './nav.js';
import { renderCatChips, renderScanCounts } from './features/categories.js';
import { applyLiveFilter, togglePause } from './features/detections.js';
import { handlePairHash, renderRemoteUI, pairFromForm, toggleLive, unpair, uploadCurrentSession } from './features/remote.js';
import { state } from './state.js';
import { openWifiFlow, stopWifiFlow, copyPassword, openWifiSettings, markJoined, pageOpened, reopenPage } from './features/wififlow.js?v=20261108c';
import { initFleet, fleetAdd, fleetChannel, fleetLeader, fleetLeave, fleetMakeClient, fleetPlanMode, onMemberChange, onMemberClick } from './features/fleet.js?v=20261127d';   // new module: versioned so it loads fresh with main.js
import { initUnitColors } from './features/unitcolors.js';   // per-scanner colours (NEW file)
import { enc } from './config.js';
import { initCacheUI } from './features/cacheui.js?v=20261129a';
import { initPhoneFiles } from './features/phonefiles.js?v=20261129a';
import { initPhoneFeed } from './features/phonefeed.js?v=20261129j';
import { initPhoneBle } from './features/phoneble.js?v=20261129d';   // Settings: the phone scans BLE for the scanner (fw 0.50.0)   // phone rows to the connected scanner (phone fleet member)   // Data page: the phone's own scan files
import { initLiveSync } from './features/livesync.js?v=20261126c';   // live copy of the current scan (docs/phone-analysis.md)
import { initSwitcher } from './features/switcher.js';
import { initNotify } from './features/notify.js?v=20261127g';   // new module: versioned so it loads fresh with main.js
import { initSettingsPages } from './features/settingspages.js?v=20261119b';   // new module: versioned so it loads fresh with main.js
import { initDisplayTimeout } from './features/displaytimeout.js?v=20261120b';   // new module: versioned so it loads fresh with main.js
import { initEngine } from './analysis/engine.js?v=20261129k';   // phone analysis engine (docs/phone-analysis.md phase 3)
import { initHistory } from './analysis/history.js?v=20261123f';
import { initAlerts } from './analysis/alerts.js?v=20261124c';
import { initVendors } from './analysis/vendors.js?v=20261124a';   // phone analysis: full maker lists (phase 3d)   // phone analysis: its own alerts (phase 3c)   // phone analysis: saved-scan history (phase 3b)
import { initLogLines } from './features/loglines.js?v=20261126c';   // live upload of the full log
import { initLiveStats } from './features/livestats.js?v=20261125c';   // live-upload timing for the background log
import { initGattId } from './features/gattid.js?v=20261125g';   // Settings: identify nearby devices (fw >= 0.47.0)
import { initScreen } from './features/screen.js?v=20261124c';   // checks weak alerts with the paired server
import { initPhoneView } from './features/phoneview.js?v=20261124a';   // device popup: Phone analysis section
import { initFleetView } from './features/fleetview.js?v=20261129k';   // device popup: Fleet section (fleet correlation)
import { initFleetCover } from './features/fleetcover.js?v=20261129k';   // Fleet coverage dialog (fleet correlation)
import { initServerHistory } from './features/serverhist.js?v=20261121a';   // new module: versioned so it loads fresh with main.js
import { initServerFind } from './features/serverfind.js?v=20261121b';   // new module: versioned so it loads fresh with main.js
import { initServerMap } from './features/servermap.js?v=20261121b';   // new module: versioned so it loads fresh with main.js
import { initDisconnect, disconnectScanner } from './features/disconnect.js?v=20261126a';   // new module: versioned so it loads fresh with main.js
import { initUnitRole } from './features/unitrole.js?v=20261126b';
import { initMoreList } from './features/morelist.js?v=20261127a';   // live list past the top 12, from the live log copy
import { initPhoneScan } from './features/phonescan.js?v=20261129f';   // Phone page: the phone's own BLE scan (app only)
import { initGattView } from './features/gattview.js?v=20261127a';   // device popup: what a GATT read identified   // new module: remembers each unit's fleet role for the app's chooser
import { openFiles, closeFiles, onFilesClosed, fsUp, fsRefresh, fsMkdir, fsListClick, fsDownload, fsRename, fsDelete, fsUpload } from './features/files.js';

// The OS drops the screen wake lock whenever the page is hidden; re-take it when it returns.
document.addEventListener("visibilitychange", reacquireWake);

// Bottom navbar: Home/Scanner/Settings switch pages; Map via openMap (shows the page + sizes Leaflet).
$("navHome").onclick     = () => showPage('home');
$("navScanner").onclick  = () => showPage('scanner');
$("navMap").onclick      = openMap;
$("navData").onclick     = () => showPage('data');
$("navSettings").onclick = () => showPage('settings');
showPage('home');   // initial page

// Jump-to-top: appears bottom-right on the Scanner page once scrolled down a bit.
function updateToTop(){
  $("toTop").hidden = !(window.scrollY > 200 && $("page-scanner").classList.contains("visible"));
}
window.addEventListener("scroll", updateToTop, { passive:true });
$("toTop").onclick = ()=> window.scrollTo({ top:0, behavior:"smooth" });
renderCatChips([]); // show the full threat taxonomy (all 0) from the start, so the colours are learnable
renderScanCounts([]); // the Scanner threat strip starts populated (all dim) and tappable

// App-bar status icons: tap any one -> the status-info modal (names, explains + shows each icon's state).
$("appbarStatus").addEventListener("click", e=>{
  const ic = e.target.closest(".si, .conn"); if(ic) openStatusInfo(ic.id);
});
$("statusClose").onclick = ()=> $("statusDlg").close();
$("statusDlg").addEventListener("click", e=>{
  if(e.target === $("statusDlg")) $("statusDlg").close();
  else if(e.target.id === "siConnect"){ $("statusDlg").close(); connect(); }   // connect() needs this user gesture
  else if(e.target.id === "siDisconnect"){ $("statusDlg").close(); disconnectScanner(); }
});
new MutationObserver(renderStatusInfo).observe($("conn"), { attributes:true, childList:true });   // BT state -> modal

// Home summary card: tap (or Enter/Space) -> the scan-summary modal with every count spelled out.
$("homeTop").onclick = openCounts;
$("homeTop").addEventListener("keydown", e=>{ if(e.key === "Enter" || e.key === " "){ e.preventDefault(); openCounts(); } });
$("countsClose").onclick = ()=> $("countsDlg").close();
$("countsDlg").addEventListener("click", e=>{ if(e.target === $("countsDlg")) $("countsDlg").close(); });

// Whitelist "kind" select -> pattern length rules (+ initial pass).
$("wlKind").addEventListener("change", wlKindChanged);
wlKindChanged();

$("connectBtn").onclick = connect;
$("scanBtn").onclick = toggleScan;
$("pauseBtn").onclick = togglePause;
$("newSessBtn").onclick = newSession;
$("scanNavBtn").onclick = ()=>{ const p=$("scanPanel"); p.style.display = p.style.display==="none" ? "" : "none"; };
$("exploreBtn").onclick = openExplore;
$("expSel").addEventListener("change", exploreSelected);
["expSort","ef24","ef5","efble","efprb","ef154","efThreats","efDist","efText"].forEach(id=>
  $(id).addEventListener(id==="efText"?"input":"change", applyExplore));
$("efDist").addEventListener("input", applyExplore);
// Dual-handle time window: two ranges, clamped so start <= end.
$("efT0").addEventListener("input", ()=>{ if(+$("efT0").value>+$("efT1").value) $("efT1").value=$("efT0").value; applyExplore(); });
$("efT1").addEventListener("input", ()=>{ if(+$("efT1").value<+$("efT0").value) $("efT0").value=$("efT1").value; applyExplore(); });
$("detClose").onclick = ()=> $("detDlg").close();
$("detDlg").addEventListener("click", e=>{ if(e.target === $("detDlg")) $("detDlg").close(); });
$("catClose").onclick = ()=> $("catDlg").close();
$("catDlg").addEventListener("click", e=>{ if(e.target === $("catDlg")) $("catDlg").close(); });
$("folBanner").onclick = openFollowList;
$("folClose").onclick = ()=> $("folDlg").close();
$("folDlg").addEventListener("click", e=>{ if(e.target === $("folDlg")) $("folDlg").close(); });
$("folDetClose").onclick = ()=> $("folDetDlg").close();
$("folDetDlg").addEventListener("click", e=>{ if(e.target === $("folDetDlg")) $("folDetDlg").close(); });
$("scanSetBtn").onclick = ()=> $("scanSetDlg").showModal();
$("filterBtn").onclick = ()=> $("filtersDlg").showModal();
$("filtersClose").onclick = ()=> $("filtersDlg").close();
$("filtersDlg").addEventListener("click", e=>{ if(e.target === $("filtersDlg")) $("filtersDlg").close(); });
["lf24","lf5","lfble","lfprb","lf154","lfThreats"].forEach(id=> $(id).addEventListener("change", applyLiveFilter));
$("threatsClose").onclick = ()=> $("threatsDlg").close();
$("threatsDlg").addEventListener("click", e=>{ if(e.target === $("threatsDlg")) $("threatsDlg").close(); });
$("scanSetClose").onclick = ()=> $("scanSetDlg").close();
$("scanSetDlg").addEventListener("click", e=>{ if(e.target === $("scanSetDlg")) $("scanSetDlg").close(); });
["sBle","s24","s5","s154"].forEach(id=>$(id).addEventListener("change", sendSrcMask));
// Legacy (unauthenticated) firmware: only after the user agrees (re-asks after a remembered "no").
$("syncBtn").onclick = async () => { if(!(await mayShareLocation(state.device && state.device.name, true))) return; await syncTime(); gpsOnce(); };
$("reloadBtn").onclick = reloadDb;
$("dlBtn").onclick = downloadLog;
$("expRange").addEventListener("change", ()=>{ $("expCustom").style.display = $("expRange").value==="2" ? "" : "none"; });
$("dlfBleBtn").onclick = downloadFilteredAll;
$("dlfWifiBtn").onclick = downloadFilteredWifi;
$("sessDlfBtn").onclick = downloadSessionRange;
$("sessAll").addEventListener("change", e=>selectAllSessions(e.target.checked));
// Wi-Fi download stepper (features/wififlow.js): the dialog opens on tap, then walks join -> open -> stop.
$("wifiBtn").onclick      = openWifiFlow;
$("wfClose").onclick      = ()=>$("wifiDlg").close();   // the AP keeps running; the Data button reopens the flow
$("wfCopyBtn").onclick    = copyPassword;
$("wfWifiSetBtn").onclick = openWifiSettings;
$("wfJoinedBtn").onclick  = markJoined;
$("wfOpen").addEventListener("click", pageOpened);
$("wfBackBtn").onclick    = reopenPage;
$("wfStopBtn").onclick    = stopWifiFlow;
// Fleet card (Settings, features/fleet.js): members are added from the stored scanner keys.
$("fltAddBtn").onclick       = fleetAdd;
$("fltChSel").addEventListener("change", fleetChannel);
$("fltLeaderOnBtn").onclick  = () => fleetLeader(true);
$("fltLeaderOffBtn").onclick = () => fleetLeader(false);
$("fltLeaveBtn").onclick     = fleetLeave;
$("fltClientBtn").onclick    = fleetMakeClient;
$("fltMembers").addEventListener("click", onMemberClick);
$("fltMembers").addEventListener("change", onMemberChange);
$("fltPlanSel")?.addEventListener("change", fleetPlanMode);
initFleet();
initUnitColors();
initCacheUI();   // Data page: saved-log cache readout + Clear button
initPhoneFiles();  // Data page: Phone scans list (features/phonefiles.js)
initPhoneBle();    // Settings → Device(s) → Phone scans Bluetooth (features/phoneble.js)
initPhoneFeed();   // phone rows -> the scanner's PHDET (features/phonefeed.js)
initLiveSync();  // Data page: keep the current scan (+ a leader's fleet file) mirrored into that cache
initSwitcher({ switchTo, addScanner: connect });   // app-bar Switch scanner + Settings card (features/switcher.js)
initSettingsPages();   // Settings = a menu of subpages (Device(s) / Notifications / Fleet / Remote Server)
initNotify();    // Settings -> Notifications + the device popup's "Notify me when seen" (features/notify.js)
initDisplayTimeout();   // Settings -> Device(s) -> Display timeout (CYD dto= / V:; features/displaytimeout.js)
initEngine();          // phone analysis: per-device records of the whole scan from the live copy (analysis/engine.js)
initHistory();         // phone analysis: per-device history from every saved log (analysis/history.js)
initVendors();         // phone analysis: IEEE / Bluetooth SIG maker lists, fetched on first use (analysis/vendors.js)
initLiveStats();
initGattId();
initLogLines();        // live upload of the full log when the server supports it (features/loglines.js)
initScreen();          // weak alerts are checked with the paired server first (features/screen.js)
initAlerts();          // phone analysis alerts: whole-drive follower, alerts that fired here before (analysis/alerts.js)
initPhoneView();       // device popup: the phone's analysis of this device (features/phoneview.js)
initFleetView();       // device popup: what each fleet unit logged (features/fleetview.js)
initFleetCover();      // Fleet coverage dialog + its buttons (features/fleetcover.js)
initServerHistory();    // device popup: the paired server's history of this MAC + Settings 'Reading server data' (features/serverhist.js)
initServerFind();       // Map page 'Server data' dialog: devices near me + search on the paired server (features/serverfind.js)
initServerMap();        // Map page 'Server devices' layer from the paired server (features/servermap.js)
initDisconnect();       // Disconnect buttons: status popup Bluetooth row + Settings > Device(s) > Scanners (features/disconnect.js)
initUnitRole();         // remember each unit's fleet role (the Android app's chooser lists the leader first)
initMoreList();         // Scanner: 'Also in range' rows past the scanner's top 12 (features/morelist.js)
initPhoneScan();        // Phone page (features/phonescan.js)
initGattView();         // device popup: 'Identified' (GATT name / maker / model / firmware; features/gattview.js)
$("wfCancelBtn").onclick  = stopWifiFlow;
$("listBtn").onclick = refreshSessions;
$("sessDlBtn").onclick = downloadSession;
$("sessDelBtn").onclick = deleteSession;
$("sessWipeBtn").onclick = wipeAllLogs;
// SD card file explorer (Data page; fw >= 0.18 — openFiles checks the version).
$("filesBtn").onclick = openFiles;
$("fsClose").onclick = closeFiles;
$("filesDlg").addEventListener("close", onFilesClosed);
$("fsUp").onclick = fsUp;
$("fsRefresh").onclick = fsRefresh;
$("fsMkdir").onclick = fsMkdir;
$("fsList").addEventListener("click", fsListClick);
$("fsDl").onclick = fsDownload;
$("fsRen").onclick = fsRename;
$("fsDel").onclick = fsDelete;
$("fsFile").addEventListener("change", fsUpload);
$("briSlider").addEventListener("input", e=>{ $("briVal").textContent = e.target.value; });
$("briSlider").addEventListener("change", e=>{ setBrightness(e.target.value); });
// Status-LED brightness "I:<0-100>" (fw >= 0.17, mini RGB). The card only shows once STATUS reports led>=0.
// Sent from here, not commands.js: the entry module is the one that updates the moment the page does.
$("ledSlider").addEventListener("input", e=>{ $("ledVal").textContent = e.target.value; });
$("ledSlider").addEventListener("change", async e=>{
  try{ await state.chars.cmd.writeValue(enc.encode("I:"+e.target.value)); }
  catch(err){ log("LED brightness failed: "+err.message); } });
$("lockBtn").onclick =()=> setLock($("lockBtn").dataset.locked !== "1");   // toggle vs current (from STATUS lock=)
$("tPrefSel").addEventListener("change", sendSourcePref);   // both selects go in one "P:<t><g>" command
$("gPrefSel").addEventListener("change", sendSourcePref);
$("settingsBtn").onclick = ()=> showPage('settings');   // retired hidden button -> Settings page
$("wlBtn").onclick = openWhitelist;
$("scanSetWlBtn").onclick = openWhitelist;
$("wlClose").onclick = ()=> $("wlDlg").close();
$("wlDlg").addEventListener("click", e=>{ if(e.target === $("wlDlg")) $("wlDlg").close(); });
$("wlReloadBtn").onclick = async()=>{ await wlCmd("W","Reloading whitelist…"); setTimeout(refreshWhitelist,300); };
$("wlAddBtn").onclick = addWhitelistRule;
// Remote server (scan-analyzer) pairing + upload.
$("rsPairBtn").onclick = pairFromForm;
$("rsUnpairBtn").onclick = unpair;
$("rsUploadCurBtn").onclick = uploadCurrentSession;
$("rsLive").addEventListener("change", toggleLive);
$("sessUploadBtn").onclick = uploadSelectedSessions;
$("mapBtn").onclick = openMap;   // retired hidden button -> Map page (openMap sizes Leaflet)
$("mapCurBtn").onclick = mapCurrent;
$("sessMapBtn").onclick = mapSelectedSession;
$("mapFiltBtn").onclick = ()=> $("mapFiltDlg").showModal();
$("mapFiltClose").onclick = ()=> $("mapFiltDlg").close();
$("mapFiltDlg").addEventListener("click", e=>{ if(e.target === $("mapFiltDlg")) $("mapFiltDlg").close(); });
["fThreats","f24","f5","fble","fprb","f154","fEvents"].forEach(id=>$(id).addEventListener("change", ()=> renderMap()));
$("mapFile").addEventListener("change", async e=>{
  const f=e.target.files[0]; if(!f) return;
  e.target.value="";   // allow re-loading the same file
  try{
    const u8=new Uint8Array(await f.arrayBuffer());
    if(isCflo(u8)){   // a .cflo scan archive: every log file in it, joined (docs/cflo-format.md)
      const a=await readCflo(u8);
      plotCsvText(joinLogParts(a.files.map(x=>x.text)), f.name, true);
    } else plotCsvText(new TextDecoder().decode(u8), f.name, true);   // true: a local file, kept when the scanner changes
  }catch(err){ log("Could not open "+f.name+": "+err.message); toast("Could not open "+f.name+": "+err.message, {err:true}); }
});
// Scanner keys (BLE phone-link auth, js/ble/auth.js). Add from the Settings paste field; Forget per row;
// the #authDlg "Save & reconnect" stores the pasted key and reconnects to the same scanner (no chooser).
$("keyAddBtn").onclick = async ()=>{ if(await addPasted($("keyPaste").value)) $("keyPaste").value = ""; };
$("keyList").addEventListener("click", async e=>{
  const b = e.target.closest(".keyforget"); if(!b) return;
  if(!(await askConfirm({ title:"Forget scanner key?", msg:"Forget the key for scanner "+b.dataset.sid+
      "? You'll need its QR / sticker to connect again.", ok:"Forget", cancel:"Keep", danger:true, kind:"forget" }))) return;
  try{ await forgetKey(b.dataset.sid); log("Scanner key forgotten ("+b.dataset.sid+")."); }
  catch(err){ log("Forget failed: "+err.message); }
  renderKeysUI();
});
// #secDlg: the in-app confirm / notice (key replace, unsecured-firmware prompt, refusals). Any close
// other than OK (X, backdrop, Esc) counts as "no".
$("secOk").onclick = ()=> answerConfirm(true);
$("secCancel").onclick = ()=> answerConfirm(false);
$("secClose").onclick = ()=> answerConfirm(false);
$("secDlg").addEventListener("click", e=>{ if(e.target === $("secDlg")) answerConfirm(false); });
$("secDlg").addEventListener("close", ()=>{ if(!$("secDlg").open) answerConfirm(false); });   // Esc; no-op once answered or re-opened
$("authClose").onclick = ()=> $("authDlg").close();
$("authDlg").addEventListener("click", e=>{ if(e.target === $("authDlg")) $("authDlg").close(); });
$("authSaveBtn").onclick = async ()=>{
  const v = $("authPaste").value;
  if(v.trim() && !(await addPasted(v))) return;   // empty = just retry (e.g. key added via a QR in another tab)
  $("authPaste").value = ""; $("authDlg").close();
  reconnect();
};
renderKeysUI();

// Deep links: the scanner key (#devkey=&sid=&kg=) FIRST — it strips only its own params, so a combined
// link's #server=&token= still reaches the remote-server pairing — then paint the Settings card.
function handleHashLinks(){ return handleDevKeyHash().catch(()=>{}).then(()=> handlePairHash()).finally(renderRemoteUI); }
handleHashLinks();
window.addEventListener("hashchange", handleHashLinks);   // a key QR opened while this tab was already up
if(!navigator.bluetooth) log("This browser has no Web Bluetooth. Use Chrome on Android.");
