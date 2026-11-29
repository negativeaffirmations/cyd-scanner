// host_core.h — board-agnostic host core: detection table, scoring, categories, device grouping,
// follow-me engine, position/time sources, C5 events, and the scan-poll pipeline. Carved out of the
// CYD main.cpp (docs/mini-build.md §4.1) so the CYD and the headless XIAO-S3 share one copy.
// Everything here is UI-free: boards supply LED/battery/policy via host_board.h and draw via host_ui.h.
#pragma once
#include <Arduino.h>
#include <stdint.h>
#include "link_protocol.h"
#include "sigdb.h"

using namespace link_protocol;

// Detections held per poll. Fleet P5: a LEADER merges members' rows into this table, so the S3 envs build with
// -DHOST_MAX_DET=192 (static, ~+27 KB internal SRAM); the CYD (a client only, tight DRAM) keeps 96.
#ifndef HOST_MAX_DET
#define HOST_MAX_DET 96
#endif
constexpr int MAX_DET = HOST_MAX_DET;

// --- "Following me" detector (Phase 5, device-only). Tunables; these become NVS-settable in a
// later increment. A device is FOLLOWING when it keeps showing up (persistence) while the
// phone's GPS says we moved far from where it was first seen (span) across several distinct
// places (fixes). Without GPS movement a device can only reach PERSISTENT. ---
#define FOLLOW_WINDOW_MS     15000UL   // presence-history bucket (32-bit mask -> ~8 min)
#define FOLLOW_TTL_MS        300000UL  // drop a device unseen this long (> the C5's 30 s TTL)
#define FOLLOW_SPAN_M        400.0f    // min GPS span (m) over which a device must track to FOLLOW
#define FOLLOW_FIXES         3         // ...across at least this many distinct GPS fixes
#define FOLLOW_PERSIST_FOLLOW 4        // ...and >= this many present windows (popcount)
#define FOLLOW_PERSIST_ONLY  6         // PERSISTENT (time only, no GPS needed): present windows
#define FOLLOW_PERSIST_B1    3         // persistence buckets (windows present)
#define FOLLOW_PERSIST_B2    6
#define FOLLOW_PERSIST_B3    12
#define FOLLOW_SPAN_B1       150.0f    // span buckets (metres)
#define FOLLOW_SPAN_B2       400.0f
#define FOLLOW_SPAN_B3       1000.0f
#define FOLLOW_FIXES_B1      2         // distinct-fix buckets
#define FOLLOW_FIXES_B2      4
#define FOLLOW_FIXES_B3      8
#define FOLLOW_RSSI_SPREAD   12        // max-min RSSI (dB) counted as "stable" ...
#define FOLLOW_SPAN_MIN      150.0f    // min span (m) before the RSSI-stability bonus applies
#define FOLLOW_W_PERSIST     10        // score weight per persistence bucket (max 30)
#define FOLLOW_W_SPAN        12        // per span bucket (max 36)
#define FOLLOW_W_FIXES       6         // per fixes bucket (max 18)
#define FOLLOW_W_STABLE      16        // RSSI-stability bonus
#define FOLLOW_W_THREAT      10        // bonus when the sigdb tier is above None
#define FOLLOW_QUANT         1e4f      // fix quantum: 1e-4 deg (~11 m)

// --- detection table (rebuilt from each C5 scan burst by requestScan()) ---
extern Detection          g_dets[MAX_DET];
extern sigdb::ScoreResult g_score[MAX_DET];  // aligned with g_dets
extern int                g_detCount;
// Fleet "seen by" mask per row (docs/fleet-mode.md §9.2): bit 0 = this unit's own C5, bit k = member slot k.
// A non-fleet unit only ever has bit 0. Logging and the follow engine use only rows with bit 0.
extern uint8_t            g_detVia[MAX_DET];
// What fleet members reported for a row: each member's own RSSI (per member slot, index = slot - 1 = via bit - 1)
// and their OR'd detector flags. Kept beside g_dets (never merged into it) so the unit's own log rows -- RSSI + its
// position, the triangulation input -- stay its own measurements; the display (group strength, flags / category)
// and DETS v10's per-unit RSSI list (live-POST provenance, docs/fleet-mode.md P6 item 5) use them. -128 / 0 = none.
constexpr int DET_MEMBER_SLOTS = 6;   // = fleet_proto::FLEET_MAX_MEMBERS (static_assert in fleet_leader.cpp)
extern int8_t             g_detFleetRssi[MAX_DET][DET_MEMBER_SLOTS];
extern uint16_t           g_detFleetFlags[MAX_DET];
void clearFleetRssi(int i);           // all member slots of row i (and its phone RSSI) -> -128
// The connected phone's own BLE scan (phone_rows.h) as one more display-only "seen by" member: via bit 7, its RSSI
// beside the members'. Bits 1..6 are the fleet member slots, so bit 7 is free.
constexpr uint8_t VIA_PHONE = 0x80;
static_assert(DET_MEMBER_SLOTS + 1 < 8, "via bit 7 is the phone");
extern int8_t             g_detPhoneRssi[MAX_DET];
constexpr int MAX_RID = 8;
extern RemoteId           g_rids[MAX_RID];
extern int                g_ridStoreCount;
extern uint8_t            g_ridVia[MAX_RID];   // same as g_detVia, for the Remote-ID store
// "Unknown" sentinels in RemoteId fields (match the C5 decoder's values; tested by VALUE, not `have`).
constexpr int32_t  RID_LL_UNK  = 0;      // lat/lon 0 = unknown
constexpr int16_t  RID_ALT_UNK = -1000;  // height / geodetic altitude -1000 = unknown
constexpr uint16_t RID_HDG_UNK = 361;    // heading 361 = unknown
constexpr size_t   LOG_ID_ESC  = 128;    // escaped uas/operator ID buffer (20 chars x up to 6x escape + NUL)
const RemoteId* ridByMac(const uint8_t* mac);
extern bool               g_linkOk;

const char* srcTag(const Detection& d);
uint8_t     srcTypeOf(const char* tag);   // 0=2.4, 1=5G, 2=BLE, 3=PRB, 4=154

// --- scan-source enable mask + background-scan flag (NVS-persisted) ---
extern uint8_t g_srcMask;
constexpr uint8_t SRC_24_BITS = MASK_WIFI24 | MASK_PROBE;
void loadSrcMask();   // + the time/GPS source preferences below
void saveSrcMask();
// Time / GPS source preference (web Settings, CMD "P:<t><g>", NVS "tpref"/"gpref"; STATUS tpref/gpref).
constexpr uint8_t SRC_PREFER_PHONE  = 0;  // phone first, device as fallback (default)
constexpr uint8_t SRC_PREFER_DEVICE = 1;  // device first, the phone only fills in when the device has nothing
constexpr uint8_t SRC_DEVICE_ONLY   = 2;  // the phone's time / GPS is ignored
extern uint8_t g_timePref, g_gpsPref;
void saveSrcPrefs();
extern bool g_bgScan;
void loadBgScan();
void saveBgScan();

void countBands(int& n24, int& n5, int& nble, int& nprb, int& n154);

// --- C5 behavioral-detector flags: the notable set (rules/labels live in host_core.cpp) ---
constexpr uint16_t FLAGS_NOTABLE = FLAG_BLE_IBEACON | FLAG_BLE_FINDMY | FLAG_WIFI_PWNAGOTCHI |
                                   FLAG_WIFI_EVILTWIN | FLAG_BLE_ODID;
// Data-frame client bits: carried in DevGroup.flags (DETS / live-POST "data"/"dl") but NOT notable
// (no tier floor, no follow-guard exemption).
constexpr uint16_t FLAGS_DATA = FLAG_WIFI_DATA_CLIENT | FLAG_WIFI_DATA_UPLINK;

// --- Threat categories. A SquachWatch-style grouping of each device's sigdb label + behavioral
// flags into a small fixed taxonomy, used for the HOME-menu category readout + drill-down and
// streamed to the phone (DETS v5) so the web app shows the same breakdown. Derived on the CYD so
// the mapping lives in one place. ---
enum Category : uint8_t {
  CAT_NONE = 0, CAT_FLOCK, CAT_AXON, CAT_ALPR, CAT_CAM, CAT_RING, CAT_RAVEN,
  CAT_GLASS, CAT_TRACKER, CAT_DRONE, CAT_DEAUTH, CAT_FLIPPER, CAT_SKIM, CAT_OTHER, CAT_N
};
extern const char* const kCatName[CAT_N];
extern uint8_t g_category[MAX_DET];  // aligned with g_dets; filled by computeScores()
Category categoryOf(int i);
void flagTokens(uint16_t flags, char* out, size_t cap);
const char* detLabel(int i);
void computeScores();

// --- Aggregate C5 events ---
#define DEAUTH_ALERT      20        // deauth/disassoc frames in the C5's last ~1 s that raise the alert
#define EVENT_HOLD_MS     6000UL    // keep an alert up this long after the last trigger
#define EVENT_LOG_GAP_MS  30000UL   // log at most one event line per type per this interval
extern uint16_t g_deauthRecent;
extern link_protocol::DeauthInfo g_deauthInfo;   // this poll's deauth burst detail (v13); total 0 = none
extern uint8_t g_c5Mac[6];                       // this unit's C5 Wi-Fi MAC (Status.wifiMac, v13)
extern bool    g_haveC5Mac;
extern uint32_t g_selfDrops;                     // rows dropped as our own radios (a spoofer would show up here)
void ownApMac(uint8_t out[6]);                   // this unit's download-AP BSSID, whether or not the AP is up
extern uint8_t  g_evilCount, g_ridCount;
extern uint16_t g_deauthShown;   // values captured when the alert was last raised (banner text)
extern uint8_t  g_evilShown;
extern uint32_t g_deauthUntil, g_evilUntil;
// A burst that looks like a router dropping one of its own clients (one sender, unicast, sent from its own BSSID, no
// other sender in the table) is logged but raises no alert unless the same sender is still at it this long later.
#define DEAUTH_SUSTAIN_MS 20000UL
uint16_t deauthAlertRate();   // g_deauthRecent when it should raise the alert, else 0 (STATUS deauth=, fleet MStat)
bool deauthAlertActive();
bool evilAlertActive();
// Evil-twin quiet filter (fw 0.43.0, host_core.cpp classifyEvilTwins): an SSID whose flagged BSSIDs are all weak,
// real vendor addresses, no signature OUI, two or more makers each at one encryption class is logged but not alerted.
#define EVIL_WEAK_RSSI    (-80)     // dBm; a flagged BSSID stronger than this always alerts
uint8_t evilAlertCount();     // g_evilCount minus the quiet SSIDs (STATUS evil=, fleet MStat, banner)
bool evilQuiet(int i);        // detection i belongs to a quiet evil-twin SSID
bool eventAlertActive();
void updateEvents();

// --- Unified position + wall-clock (phone preferred, onboard C5 GPS fallback) ---
extern bool     g_onbValid;
extern float    g_onbLat, g_onbLon;
extern uint32_t g_onbAtMs;       // millis() of the last Status carrying an onboard fix (0 = never)
extern uint8_t  g_onbSats;
extern uint32_t g_gpsEpochUtc;   // last UTC epoch from Status.gpsEpoch (0 = never)
extern uint32_t g_gpsEpochAtMs;  // millis() when it was latched
// One consistent view of the scanner's position. Callers needing more than one field (lat + lon +
// fix_age) take ONE snapshot instead of calling the single-field accessors below in sequence.
struct PosFix {
  uint8_t  src;      // 0 none / 1 phone / 2 onboard / 3 held (last known, not live) / 4 fleet (docs/fleet-mode.md §7)
  uint8_t  from;     // where lat/lon came from, held included: 1 phone / 2 onboard GPS / 4 fleet (log `pos_src`)
  bool     live;     // src 1, 2 or 4
  bool     aged;     // held, or the fix in use is > 10 s old: log lines carry fix_age
  bool     phoneOk;  // phone fix available (STATUS gav bit0)
  bool     onbOk;    // live onboard fix available (gav bit1)
  bool     fleetOk;  // live fleet fix available (gav bit2): client = the leader's fleet position, leader = a member's GPS
  float    lat, lon; // valid when src != 0
  uint32_t ageMs;    // ms since the fix in use was current (0 with no fix)
};
PosFix   posSnapshot();
bool     posLive();              // a live source is in use (phone providing fixes, or live onboard)
bool     posHasFix();            // any position: live, or the held last-known fix
int      posSource();            // 0 none / 1 phone / 2 onboard / 3 held (last known, not live) / 4 fleet
uint32_t posFixAgeS();           // seconds since the fix in use was current (0 with no fix)
uint8_t  posAvailMask();         // available position sources: bit0 phone, bit1 onboard, bit2 fleet (STATUS gav)
uint8_t  timeAvailMask();        // available clock sources: bit0 phone, bit1 device GPS/RTC, bit2 fleet (STATUS tav)
bool     timeHasSync();
int      timeSource();           // 0 none / 1 phone / 2 GPS / 3 RTC / 4 fleet (the leader's clock)
uint32_t epochLocal();
extern uint32_t g_rtcEpochUtc;   // DS3231 UTC latch (0 = none); set by the board at boot
extern uint32_t g_rtcAtMs;
extern void (*g_rtcWrite)(uint32_t utc);  // set by a board that has an RTC (null = none)
void disciplineRtc();           // write phone/GPS UTC back to the RTC (rate-limited; no-op without an RTC)

// --- Device grouping ---
int buildSorted(int* idx);
// One device = one MAC, merged across sources (2.4 / 5G / BLE / PRB). Built from the
// sorted detections; ordered tier-first then strongest RSSI. Shared by the on-screen
// list and the phone DETS stream.
struct DevGroup {
  uint8_t  mac[6];
  int      tier;      // max tier across members
  int      score;     // max member sigdb score (0-100); drives the HOME tile threat-score badge
  int      bestRssi;  // strongest member RSSI
  int      rep;       // g_dets index of the strongest member (colour/source hint)
  int      nameIdx;   // g_dets index of the first member with a name, else -1
  uint32_t ie;        // first non-zero IE fingerprint, else 0
  uint16_t companyId; // first non-zero BLE manufacturer company ID across members, else 0 (display/web)
  bool     whitelisted;  // matches a /whitelist.csv rule (muted; excluded from threat counts)
  char     tag[12];   // combined distinct source tag, e.g. "2.4+PRB"
  char     srcs[48];  // "tag:rssi,tag:rssi" list for the phone stream
  uint16_t flags;     // union of the notable C5 detector flags (FLAGS_NOTABLE) across members
  uint8_t  via;       // fleet "seen by" mask, OR across members (bit 0 = this unit)
  uint8_t  srcMask;   // union of srcType bits (2.4/5G/BLE/PRB/154) across members; computed at
                      // build time so the live-view/snapshot filter never depends on the transient
                      // g_dets table (which requestScan() zeroes, and an aborted scan leaves empty)
};
extern int      g_sortIdx[MAX_DET];
extern DevGroup g_groups[MAX_DET];
extern int      g_groupCount;
const char* groupName(const DevGroup* g);
// Where groupName()'s text came from: 'g' = a GATT read (name, or "<maker> <model>"), 'c' = the C5's advert-name cache
// (the advert itself had no name), 0 = the device's own advert or the vendor / MAC fallback. DETS `nsrc`.
char groupNameSrc(const DevGroup* g);
int  buildGroups();
Category groupCategory(const DevGroup& g);
int  countCategories(int cnt[CAT_N], int worstTier[CAT_N], int scoreMax[CAT_N]);
// fw 0.36.0 fleet-wide readout. On a joined fleet client with a fresh leader summary (Msg::Threats), the per-category
// MAX of its own counts and the fleet's; everywhere else exactly countCategories(). For the on-device tiles + LED only
// (DETS / logs / STATUS stay per-unit).
// ownValid = false: this unit's own table is stale (C5 link down), use the fleet summary alone.
int  displayCategories(int cnt[CAT_N], int worstTier[CAT_N], int scoreMax[CAT_N], bool ownValid = true);
bool fleetReadoutShown();   // a fleet summary < 6 s old is in use (tile caption "Fleet threats")
// Per cycle after updateEvents(): a client raises its banner / LED alerts from the leader's summary, a leader from its
// members' reports. Display only: event LINES stay what this unit observed itself.
void applyFleetAlerts();
namespace fleet { struct ThreatSum; }
// Leader hook (fleet::setThreatSource): this unit's merged readout. False when not scanning or the pipeline hasn't
// run for > 6 s, so a frozen table is never sent as fresh.
bool fleetThreatFill(fleet::ThreatSum& s);
int  countMuted();
void countTiers(int& susp, int& lk, int& conf);

// --- Scan state + poll cadence ---
extern bool     g_scanActive;   // C5 polling on (START/STOP); independent of any screen
extern uint32_t g_lastCycleMs;
// Scan-poll cadence + link stickiness. The C5 is a continuous scanner that cannot service the link
// while its Wi-Fi scan phase runs (a multi-second busy window), so a poll landing in that window
// gets no reply. That is a BUSY MISS, not a link failure: we keep the last table/view, don't flash
// the link dot, and retry soon instead of after the full cadence. The link only counts as DOWN once
// no successful exchange has happened for LINK_STICKY_MS (covers the longest observed busy window).
static constexpr uint32_t SCAN_CYCLE_MS  = 2000;   // normal poll spacing
static constexpr uint32_t SCAN_RETRY_MS  = 400;    // quick re-poll after a busy miss (catch the C5 free)
static constexpr uint32_t SCAN_CYCLE_DOWN_MS = 5000; // headless bg-scan poll spacing when the C5 link is down
                                                     // (each poll costs ~800ms of no-reply wait; back off so menus stay snappy)
static constexpr uint32_t LINK_STICKY_MS = 8000;   // treat the link as up this long after the last reply
extern uint32_t g_lastLinkOkMs;      // millis() of the last successful scan exchange / ping
// A blocking phone transfer (log download/export, session list, log-cap sweep) pauses loop() and so the C5 poll.
// hostXferBegin/End bracket one (host_log.cpp XferScope, nestable); c5LinkAgeMs() = ms since the last C5 reply NOT
// counting that paused time (UINT32_MAX = never) -- use it, not millis() - g_lastLinkOkMs, to judge "C5 down".
void     hostXferBegin();
void     hostXferEnd();
uint32_t c5LinkAgeMs();

// --- Following-me engine ---
struct FollowState {
  uint8_t  mac[6];
  uint16_t sightings;
  uint32_t firstMs, lastMs;
  uint32_t windowMask;      // 1 bit per FOLLOW_WINDOW_MS, bit0 = window baseWin (newest)
  uint8_t  baseWin;         // window index (mod 256) of bit0
  int8_t   rssiMin, rssiMax;
  float    anchorLat, anchorLon;  // first GPS fix seen at (NAN until a fix)
  float    maxSpanM;        // farthest anchor->current distance seen
  int32_t  lastQLat, lastQLon;    // last counted quantized fix
  uint8_t  distinctFixes;
  uint8_t  score;           // 0..100
  uint8_t  ftier;           // 0 none / 1 PERSISTENT / 2 FOLLOWING
  uint8_t  flags;           // FF_ACTIVE | FF_HADGPS
};
static constexpr uint8_t FF_ACTIVE = 1, FF_HADGPS = 2;
extern FollowState g_follow[MAX_DET];
extern int         g_followCount;
extern int         g_followN;   // devices currently FOLLOWING
// Follower-ALERT feature flag (temporarily off). The follow DETECTION keeps running in full —
// updateFollowState()/computeFollowScores() still set each device's ftier/score, so isFollowing()
// and the follow-gated TRACKER category behave exactly as before. This flag only suppresses the
// user-facing follower SURFACES: the count, the magenta banners (scan + HOME), the magenta LED,
// STATUS fol, the evt:follow log line, the DETS follow fields, and the drill-down. Flip to true to
// restore the full follower UX unchanged. Disabled for now because the follow metric (anchor-radial
// GPS span in computeFollowScores) over-fires on fixed infrastructure passed while driving — a
// co-travel rework is planned before re-enabling. [[phase5-followme-direction]]
static constexpr bool FOLLOW_ALERTS_ENABLED = false;
// Follower count as surfaced to UI / STATUS / logging — 0 while the alerts feature is disabled.
static inline int followAlertN() { return FOLLOW_ALERTS_ENABLED ? g_followN : 0; }
// Display only (LED, banner text): max of own and the fleet's (a client's leader). STATUS, logging and the banner's
// tap target (the own follower list) keep followAlertN().
extern int g_fleetFollowN;
static inline int followAlertDisplayN() { int n = followAlertN(); return FOLLOW_ALERTS_ENABLED && g_fleetFollowN > n ? g_fleetFollowN : n; }
void resetFollow();
const FollowState* findFollow(const uint8_t* mac);
bool isFollowing(const uint8_t* mac);
void updateFollowState();
// BLE Resolvable Private Address: the most-significant address byte's top two bits are 0b01. RPAs
// are privacy-rotating addresses used by phones, watches and other personal gear. A device we're
// "tracking" by a fixed RPA is almost always our own/companion phone within a single rotation
// window (the classic follow false-positive, and the one the own-phone peerMac filter misses
// because a phone's GATT address differs from its advertised RPA) — and it can't be tracked past
// the next rotation anyway. A genuinely planted AirTag/tracker surfaces through its Find-My/tracker
// signature (a notable flag or a sigdb tier), which exempts it from this guard below.
static inline bool macIsBleRpa(const uint8_t* mac) { return (mac[0] & 0xC0) == 0x40; }
void computeFollowScores();

// --- This device's own BLE MAC (dropped from scan results) + bag-safe lock flag ---
extern uint8_t g_ownMac[6];
extern bool    g_haveOwnMac;
bool isSelfDet(const Detection& d);
extern bool g_touchLocked;

// --- Scan-cycle LED + the scan-cycle pipeline (docs/mini-build.md §4.4) ---
void applyScanLed();  // pick the LED pattern from link / alerts / threat categories (each scan cycle)
void tickScanLed();   // step an alternating pattern (Axon red/blue, alert blink); call every loop()
void showLinkLed();   // drop any pattern and show the plain link colour (scan stopped / idle)
void ledRefresh();    // re-write the LED's current colour + level (board calls it after an LED-brightness change)

struct ScanCycleResult {
  bool busyMiss;            // the C5 did not answer (its Wi-Fi-scan busy window) -- table kept, no pipeline run
  int  newCount;            // first-seen detections logged this cycle
  int  n24, n5, nble, nprb, n154;
  int  susp, lk, conf;
};
namespace core {
// One scan -> score -> log -> push cycle. Calls the hostboard:: / hostui:: hooks for LED + UI.
ScanCycleResult runScanCycle();
}
