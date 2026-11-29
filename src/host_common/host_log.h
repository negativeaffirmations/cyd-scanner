// host_log.h — SD session logging (NDJSON), the fg/bg log streams, session lifecycle, phone log
// transfers and the /logs/ cap. Carved from the CYD main.cpp (docs/mini-build.md §4.1).
#pragma once
#include <Arduino.h>
#include "host_core.h"

constexpr int MAX_SEEN = 400;
static constexpr size_t LOG_LINE = 512;  // max log line (NDJSON lines are ~100-330 B; worst case < 512)

extern bool g_sdOk;

// One entry of a stream's recent-device table. lastSeen drives LRU eviction (the table never fills up
// and stops logging); lastLogged drives the RELOG_MS re-sighting rows. firstSeen / rssiMax / present
// track the CURRENT presence period for the {"evt":"lastseen"} departure line (see DEPART_MS).
// Packed: 24 B (x MAX_SEEN x 2 streams on the no-PSRAM CYD).
struct __attribute__((packed)) SeenKey {
  uint32_t lastSeen, lastLogged, firstSeen;  // millis()
  uint16_t pan;
  uint8_t  source, mac[6];
  int8_t   rssiMax;   // strongest RSSI this presence period
  uint8_t  srcType;   // srcTypeOf(srcTag()) at first sighting: 0=2.4 1=5G 2=BLE 3=PRB 4=154
  uint8_t  present;   // 1 = in a presence period (no lastseen line written for it yet)
};

// Departure line: once a present device has not been heard for DEPART_MS (or is evicted from the LRU,
// or the session ends via New Session) one line is written for that presence period:
//   {"epoch":..,"ms":..,["lat":..,"lon":..,]"evt":"lastseen","src":"..","mac":"..",["pan":".."],
//    "first_ms":..,"last_ms":..,"rssi_max":N}
// first_ms/last_ms are on the same boot clock as ms (reader: epoch - (ms - x)/1000). last_ms can be up
// to the C5's 30 s table TTL later than the device's last packet. A device that comes back starts a
// new period. File log only (never in the live DETS / live-POST path). Schema owner-approved
// 2026-10-22 with scan-analyzer (rotating-address linking + dwell time).
static constexpr uint32_t DEPART_MS = 60UL * 1000;

// A device already logged this session is logged AGAIN once RELOG_MS has passed since its last row
// while it is still (or again) in range, so a drive / long session gets periodic location points
// for it instead of one row at first sight. Downstream (web app, scan-analyzer) handles many rows
// per MAC.
static constexpr uint32_t RELOG_MS = 5UL * 60 * 1000;

// One log stream = one live NDJSON session file + its own first-seen dedup set. From fw 0.46.0 every scan, background
// or not, logs to g_fg: /logs/sess-NNNNN.jsonl -> /logs/YYYYMMDD-HHMMSS.jsonl, and the meta line says how it began
// ("start": boot / user / auto). g_bg (/logs/bg-...) is never opened any more; old bg- files stay readable.
// The file is created lazily on the first row; the counter name is renamed to a date-time name once
// the phone syncs the clock (renameSessionOnSync). Each stream dedups independently (MAX_SEEN each).
// One scan = one file: the seen table is an LRU of the MAX_SEEN most recently seen devices, so a
// dense drive never fills it -- the least-recently-seen device is evicted (and simply re-logged if
// it comes back). The file only changes on a new boot, a "New Session", or a scan started after a stop (fw 0.46.0).
struct LogStream {
  char     path[48];   // current session file (NDJSON)
  char     fileId[9];  // P6 item 6: 8 random lowercase hex, made when the file is created; written on its meta line
  bool     named;      // true once renamed to the date-time form
  bool     started;    // true once the file is actually created (first row)
  SeenKey* seen;       // MAX_SEEN entries, heap-allocated on the first beginSessionNamed() (~9.6 KB per
                       // stream: too big for the CYD's static DRAM); nullptr only if that malloc failed
  int      seenCount;  // occupied table slots (<= MAX_SEEN)
  uint32_t uniqCount;  // distinct devices logged this session (STATUS uniq / U:); a device evicted
                       // from the LRU and seen again later counts again, so it's a close upper bound
  uint32_t rowCount;   // detection rows written this session (first sightings + re-sightings)
  char     start[6];   // fw 0.46.0 meta "start": "boot" (power-on), "user" (New Session / a scan started), "auto"
};

extern LogStream g_fg;  // foreground/manual (on-screen) scan session
extern LogStream g_bg;  // headless background scan session
extern LogStream g_fleetLog;  // fleet LEADER only: member lines forwarded by clients (/logs/fleet-NNNNN.jsonl); no dedup table
extern char g_streamingPath[100];  // file currently being streamed to a phone (BLE); never auto-deleted

// Headless background cycle = scan polling while NOT in the foreground scan (only runs when bg is on).
// "Foreground" is the board's call: hostboard::foregroundScan().
bool bgCtx();
// The stream the current context logs to / "current session" refers to.
LogStream& activeStream();
// Keep the Wi-Fi download server's "current session" pointed at the active stream.
void syncSharePath();

void sanitizeField(char* dst, size_t cap, const char* src);
void jsonEscape(char* dst, size_t cap, const char* src);

// Bump DB_GEN to force a one-time delete of /signatures.csv so sigdb re-seeds it from
// the firmware (e.g. after adding seed rules). This DISCARDS any on-card DB edits, so
// only bump it when that's intended.
inline constexpr uint32_t DB_GEN = 6;  // 1: Phase-3 Flock GATT bleuuid rule; 2: SquachWatch roster expansion;
                                       // 3: Nest/Reolink/SimpliSafe OUIs + Arlo/Blink reweight (2026-10-10);
                                       // 4: 'vendor,' OUI->vendor display rules (2026-10-15);
                                       // 5: expanded 'cidname,' BLE company makers + Garmin ID fix (2026-10-15);
                                       // 6: Flock community prefixes updated + lowered, wildcard-probe bonus (2026-11-24)
// Human-facing firmware version, distinct from the CYD<->C5 PROTOCOL_VERSION and the sig-DB DB_GEN.
// Emitted in the per-session {"evt":"meta"} provenance anchor and the STATUS characteristic.
// Main-loop time (ms) per phase since the last live-log statistics frame (LL=~ ";T,...").
enum LoopPhase : uint8_t { LP_SCAN, LP_PROC, LP_LOG, LP_PHONE, LP_FLEET, LP_LIVE, LP_N };
extern uint32_t g_loopMs[LP_N];
inline constexpr char FW_VERSION[] = "0.51.1";  // 0.10.0: LRU never-stop logging + 5-min relog, unit names; 0.11.0: lastseen departure lines; 0.12.0: link v11 bssid + data/dl flags; 0.13.0: phone-GPS staleness + held fix "fix_age"; 0.14.0: phone fix preferred only while < 10 s old, fix_age on any fix > 10 s, STATUS gav/tav; 0.15.0: time/GPS source prefs (P: cmd), device dot = GPS-time-fresh or RTC; 0.16.0: STATUS pos/pfa (live-POST rows use the scanner position); 0.16.1: review fixes (one position snapshot per use, race-safe fix ages, fix_age > 10 s in ms, one device-clock order); 0.16.2: CYD GPS modal refreshes live while open; 0.17.0: status-LED brightness (I: cmd, STATUS led=); 0.18.0: web SD file explorer (Z:/U cmds, F: any path); 0.19.0: DETS v8 (cid/uuid/sig for live-POST); 0.20.0: fleet mode P1 (ESP-NOW transport, CYD fleet-client boot mode, evt:fleet); 0.22.0: fleet P2-P5 (auth, fleet time/position, link v12 coverage split, detection merge + DETS v9 via); 0.23.0: DETS v10 per-unit RSSI (P6 item 5 live-POST provenance); 0.24.0: P6 items 1/2/4 (meta + fleet evt fleet_id/peer/plan, pos_src; fleet proto v2 Sync.fleetId; STATUS fid/fld); 0.24.1: BLE transfers keep the fleet split (leader C5 verdict held, fleet lines deferred, keepalive in counting passes); 0.24.2: review fixes (c5LinkAgeMs excludes transfer time, exports bound to the requesting phone, sweeps serviced); 0.25.0: P6 item 6 store-and-forward (meta file_id on every stream, fleet client forwards its log to the leader's /logs/fleet-*.jsonl, fleet proto v3); 0.26.0: SESS= 6th field file_id + F:<path>@<offset>:<file_id>:<prefix crc32> tail download (TAIL=/TAILERR= headers) for the web log cache; 0.27.0: fleet client carries the previous boot's unforwarded log tail over a reboot (NVS fltcarry) + re-sends the last fleet evt line as an anchor; 0.28.0: BLE link encryption built (PHONE_BLE_SEC 1/2, LESC bonding after HMAC), serial `bonds`; 0.29.0: PHONE_BLE_SEC defaults to 2 (authed AND encrypted); 0.30.0: link v13 (Status.wifiMac, Reply::Deauth) + fleet proto v4: units filter each other's C5 Wi-Fi + BLE, kept in NVS; deauth lines name the sender; 0.30.1: deauth `others` is a JSON array of {mac,frames}; 0.31.0: fleet role overrides saved (NVS fltlay) and listed (M:l last column), "everyone full" beats them; 0.32.0: host BLE advert uses a resolvable private address, new each boot; 0.33.0: advert name "CFLO" on every unit, AUTH read v2 (key tag instead of sid/name/kg before auth), pairing keys only when bonding; 0.34.0: advert address changes every 15 min, fleet proto v5 shares each unit's IRK so the self filter resolves any address; 0.35.0: CYD Wi-Fi download restarts with Bluetooth off (it ran out of heap beside the phone link), SoftAP PSK no longer regenerated every start; 0.35.1: console `download` (CYD); 0.35.2: leader New Session starts a new fleet file too (members' anchors copied over); 0.36.0: fleet-wide threat readout on clients (Msg::Threats: tiles, alert banner, LED) + blue fleet-client LED; 0.37.0: fleet file meta "pair_file_id" (the leader's own file live at creation, for .cflo pairing); 0.37.1: fleet rotation keeps every member anchor (copy offsets tracked by hand, File::size() after a write is stale); 0.37.2: New Session rotates both the fg and the bg stream; 0.38.0: fleet status LED: leader solid blue, joined client slow blue breathing, searching client fast yellow breathing (CYD RGB now PWM); 0.38.1: mini LED PWM back to 12 bit (13 failed to attach at 5 kHz, LED dark); 0.39.0: fleet whitelist (the leader's whole whitelist reaches every joined client in Wlist frames; a client mutes own OR fleet matches); 0.39.1: CYD fleet-client screen uses HOME's title icons (cog = Settings, QR = Show key); 0.40.0: CYD display timeout (dim, then backlight off; Settings -> Display..., V: cmd, STATUS dto=); 0.41.0: BLE downloads / exports run cooperatively from loop() (scanning + logging continue during a phone transfer); 0.41.1: the all-logs export picks its files in steps (no ~6 s stall), fleet leader slow probe 15 s -> 7 s (under the client dwell); 0.41.2: a plain file download (F: / L) no longer stops after 1024 bytes (a full stage read 0 bytes and was taken as the end of the file, since 0.41.0); 0.42.0: a deauth burst shaped like a router dropping one of its own clients (one unicast sender from its own BSSID) is logged but raises no alert unless that sender keeps going 20 s; 0.43.0: eviltwin lines carry each BSSID's enc class + rssi (C5 tags AP rows in reserved flag bits 10-12, no link bump), a weak different-maker pair is logged with "alert":0 but raises no alert and floors at Suspect; 0.44.0: live-log push to the phone (CMD J:, LOGDATA "LL=<file_id>:<offset>:" frames while no transfer runs); 0.45.0: Flock community prefixes updated (DB_GEN 6) and lowered below suspect unless the device sends wildcard probes and is on no network; 0.45.1: live-log push sends several frames per pass, fullest file first (it fell minutes behind on a busy drive); 0.45.2: a waiting file gets a turn at least every second (the smaller one starved), "LL=~" push statistics every 10 s; 0.45.3: S3 hosts push the live log while waiting for the C5's table (the wait held it up to 1.6 s of every 2 s), loop phase times in "LL=~"; 0.46.0: one own log (no bg- files), meta "start":"boot|user|auto", STATUS part 3 sfid/sst; 0.46.1: New Session rotates the fleet file only with the own file, STATUS ffid; 0.47.0: GATT identification reads (C5 connects briefly and reads name / maker / model / FW / HW; Reply::DevInfo + GattHint, no link bump; evt devinfo lines, "nc" on cache-filled names, DETS v11 nsrc, CMD C:, STATUS gatt=); 0.47.1: a devinfo line copied into a new file carries re:1 + age; 0.47.2: a devinfo the C5 flags as a cached copy (DI_TRIED_RESENT) is logged re:1 (after a host reboot); 0.47.3: live-log push reads ahead 4 KB (CYD 2 KB) per file open and checks sizes every 2 s, not 250 ms (each open ~30-40 ms in a long /logs: the push managed ~2.8 KB/s on the 2026-11-26 drive), serial `live`; 0.47.4: the 10-min /logs cap check (a full folder scan, ~3.5 s loop stall) is skipped while the last total + 16 KB/s growth + 48 MB stays under the 512 MB cap; 0.47.5: a fleet member with no live GPS sends its phone's fix (MStat gpsFix=2), so the leader can use it as the fleet position; the member stamps its own fix when the fleet position is its own; 0.47.6: live-log push checks a file right after a log append (not on the 2 s poll) and reuses that open, and sends longer (120 ms, 10 ms apart) while > 4 KB wait; 0.47.7: fleet log forwarding paces from the send, not the ack, and S3 hosts handle LogRows / LogAck (+ the next frame) while waiting for the C5 (fleet::serviceLight); 0.47.8: all-logs exports skip a fleet file whose next dated fleet file began before the cutoff (every fleet file on the card was filtered row by row); 0.47.9: a client disassociating from its own AP (one unicast sender, to = the BSSID) is the benign deauth shape too; a GATT name replaces an advertised name that is only a hex ID (8+ hex digits); 0.48.0: the all-logs export lists /logs by name first and skips, unopened, every dated file whose stream has a newer file named > 27 h before the cutoff (each open ~11-40 ms); an earlier file of this boot that ended before its sync rename is renamed by its end time; a refused STATUS notify is retried; 0.49.0: phone rows (PHDET 9a1e0008: the connected phone's own BLE scan merged as a display-only seen-by member, via bit 7, DETS "7:<rssi>"; serial `phonerows`); 0.50.0: opt-in "the phone scans BLE" (CMD O:, NVS cydui/phble, STATUS part 3 phb=): while the phone sends foreground frames for 30 s this unit's plan drops BLE (solo: all-Wi-Fi plan), back on 15 s without one; 0.50.1: {"evt":"phoneble","on":1|0[,"why":"screen|silent|phone|setting"]} when the plan hands BLE to the phone or takes it back; 0.51.0: phone fleet member phase 4: a client forwards its phone's rows to the leader (Msg::PhoneBatch 0x25, additive), the leader shows them as phone rows; with the leader's phone covering BLE the plan gives the leader a Wi-Fi share (1 member: leader WIFI5 + member WIFI24); 0.51.1: a forwarded phone row is sent exactly once (takeFresh window ends under the table lock)

const char* scannerIdHex();
// Human-friendly unit name, e.g. "CFLO-MINI-KOBALI": board tag + a pronounceable 6-letter word
// derived from the factory eFuse MAC, so it is unique per unit and stable across reflashes / NVS
// wipes. Used as the BLE advertised name (phone picker), STATUS name=, the CYD screens, and the
// session meta line's scanner_name.
const char* scannerName();
int sessionMetaLine(char* out, size_t cap);
// Every session file written THIS boot: the live fg/bg files plus earlier ones this boot (New Session,
// bg toggles). Their ms-since-boot is still valid, so a time-window export can date them. Returns n.
// THIS_BOOT_MAX = the most it returns: 3 live (fg, bg, fleet) + 16 ended own + 3 fleet files closed by a New Session.
constexpr int THIS_BOOT_MAX = 22;   // fw 0.46.0: 16 ended files
int thisBootFiles(const char** out, int cap);  // one {"evt":"meta",...}\n line; returns its length (0 = no room)

void beginSessionNamed(LogStream& st, bool bg);
void openSession();
void openBgSession();
void startNewSession(bool forceFg = false);
// A scan is being started by the user (phone G, the CYD START button, background scan switched on). If scanning was
// stopped, the next rows go to a new file ("start":"user"); a scan that is already running keeps its file.
void logScanStarting(bool wasActive);
// The own file's file_id, made now if the file has none yet (STATUS sfid; call only once the radios are up).
const char* ownFileId();
bool ensureLogFile(LogStream& st);
void renameSessionOnSync();
void initSD();
int  logNewDetections();
void logEvent(const char* evt, int count);
// {"evt":"phonecfg"} audit line: the phone changed card files / whitelist / DB, or the key was rotated.
void logPhoneCfg(const char* op, const char* path = nullptr, const char* to = nullptr);
void logPhoneBle(bool on, const char* why);   // {"evt":"phoneble"}: the phone took over / gave back this unit's BLE scan
// {"evt":"fleet","op":"start|leave|fallback|...","role":"client|leader"} (docs/fleet-mode.md §9.5); readers skip unknown evt.
// P6 items 1/2: + fleet_id (while in a fleet session), peer / peer_name / slot / n from `x`, and plan (join / plan /
// start: what this unit's C5 scans from now on).
namespace fleet { struct EventInfo; }
void logFleetEvent(const char* op, const char* role = nullptr,   // role: default = the current fleet role
                   const fleet::EventInfo* x = nullptr);
void logRidEvents();
void logDevInfoEvents();   // {"evt":"devinfo"}: a GATT identification result, once per device per log file (docs/gatt-identify.md)
void logFollowEvents();
void logDevPos();          // P6 item 3: fleet units with their own GPS fix -> {"evt":"devpos"} (30 s / 25 m)
void transferLog();
void transferFiltered(int mode, int minutes, const char* pathIn);
void transferFile(const char* path);
// The three above START a cooperative transfer (fw 0.41.0): xferService() advances it a little on every loop pass, so
// scanning and logging keep running meanwhile. xferBusy() = one is running: the other LOGDATA replies wait.
void xferService();
bool xferBusy();
// Bench (serial `xpick [mode] [min] [old]`): run the all-logs export's file picking alone and print counts + time. Blocks.
void exportPickBench(int mode, int minutes, bool old);
// Live-log push (fw 0.44.0, phone CMD "J:", docs/phone-analysis.md phase 2): subscribe / stop, and the loop-side pusher
// (sends appended bytes as "LL=<file_id>:<offset>:" LOGDATA notifies while no transfer runs).
void liveSubscribe(const char* arg);
void liveService();
void liveDebug(const char* arg);   // serial `live [hold <s>]` (bench)
void deleteSession(const char* path);
// --- P6 item 6 (docs/fleet-mode.md §22): store-and-forward of a fleet client's log file to the leader ---
bool logXferActive();   // a blocking phone transfer / log sweep is running: the fleet neither reads nor appends logs
// CLIENT: the log files of THIS boot that may still hold unforwarded lines, most urgent first: the active stream's file,
// the other stream's, then files rotated away earlier this boot (New Session / bg toggle), newest first. Only files that
// were actually created. `live` = a stream still writes it. Returns the count (<= cap).
struct FwdFile { char id[9]; char path[48]; bool live; };
int  logFwdList(FwdFile* out, int cap);
// CLIENT: read up to `cap` bytes of `path` from byte `off` (raw, any line boundary). Returns bytes read; *size = file size.
int  logFwdRead(const char* path, uint32_t off, uint8_t* buf, size_t cap, uint32_t* size);
// CLIENT (carry-over of a PREVIOUS boot's file): find the log file whose meta line (line 1) carries file_id `id`. Tries
// `path` (in/out, cap bytes) first, then scans /logs for a renamed copy of the same stream kind (bg- vs fg) that is at
// least minSize bytes. 1 = found (path updated, *size set), 0 = gone / evicted, -1 = SD not ready (retry later).
int  logFwdFind(char* path, size_t cap, const char* id, uint32_t minSize, uint32_t* size);
// LEADER: append a client's validated lines to the fleet file, each with "scanner","ofile","orow" inserted after the
// opening brace. Anchors (meta / timesync re-sends) are always stored; other lines only when row >= *nextRow (then
// *nextRow = row + 1), so a resent frame never duplicates. False = nothing acked (transfer active, SD/file error).
// `an` (one per member origin file, owned by the leader; may be null) records where that file's anchor lines -- its meta,
// first timesync and latest fleet evt with a fleet_id -- sit in the fleet file. After a rotation (fleetLogRotate) the
// first store for that origin file copies them into the new fleet file before its rows, so each fleet file is
// self-describing without the client re-sending anything.
struct FleetAnchors { uint32_t gen; uint32_t off[3]; uint16_t len[3]; };
bool fleetLogStore(const char* sidHex, const char* ofile, uint32_t firstRow, bool anchor, const char* lines, size_t len,
                   uint32_t* nextRow, uint32_t* stored, FleetAnchors* an);
// LEADER New Session: the next forwarded line starts a new fleet file. No-op while the current one is still empty.
void fleetLogRotate();
const char* fleetLogPath();   // the fleet file ("" until the first forwarded line)
bool logPathProtected(const char* full);  // live fg/bg file, Explore-held, or being streamed: never delete/overwrite
void enforceLogCap(bool always = true);   // false: skip while the last total + growth allowance is far under the cap
void sendSessionList();
void sendWhitelist();
void sessBase(const LogStream& st, char* out, size_t cap);
