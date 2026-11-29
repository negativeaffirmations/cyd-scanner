// host_core.cpp — see host_core.h. Code moved verbatim from the CYD main.cpp (docs/mini-build.md §4).
#include <Arduino.h>
#include <Preferences.h>
#include <time.h>
#include <math.h>
#include <algorithm>
#include "host_core.h"
#include "host_link.h"
#include "host_log.h"
#include "host_status.h"
#include "host_board.h"
#include "host_ui.h"
#include <esp_mac.h>
#include <esp_timer.h>
#include "phone.h"
#include "fleet.h"
#include "webshare.h"
#include "whitelist.h"
#include "devinfo.h"
#include "phone_rows.h"

const char* srcTag(const Detection& d) {
  if (d.source == (uint8_t)Source::BleScan)   return "BLE";
  if (d.source == (uint8_t)Source::WifiProbe) return "PRB";  // Wi-Fi client probe
  if (d.source == (uint8_t)Source::Ieee802154) return "154";  // Zigbee / Thread
  return d.channel > 14 ? "5G" : "2.4";
}

// 0=2.4, 1=5G, 2=BLE, 3=PRB, 4=154 (stored in LogIdx).
uint8_t srcTypeOf(const char* tag) {
  if (!strcmp(tag, "BLE")) return 2;
  if (!strcmp(tag, "PRB")) return 3;
  if (!strcmp(tag, "154")) return 4;
  if (!strcmp(tag, "5G"))  return 1;
  return 0;
}

Detection          g_dets[MAX_DET];
sigdb::ScoreResult g_score[MAX_DET];  // aligned with g_dets
int                g_detCount = 0;
uint8_t            g_detVia[MAX_DET];
int8_t             g_detFleetRssi[MAX_DET][DET_MEMBER_SLOTS];
uint16_t           g_detFleetFlags[MAX_DET];
int8_t             g_detPhoneRssi[MAX_DET];
void clearFleetRssi(int i) { memset(g_detFleetRssi[i], 0x80, sizeof(g_detFleetRssi[i])); g_detPhoneRssi[i] = -128; }   // 0x80 = -128
// Decoded Remote-ID broadcasts (Reply::RemoteId), keyed by emitter MAC. Same lifecycle as g_dets:
// reset at the top of each requestScan() so it mirrors the current burst.
RemoteId           g_rids[MAX_RID];
int                g_ridStoreCount = 0;
uint8_t            g_ridVia[MAX_RID];
const RemoteId* ridByMac(const uint8_t* mac) {
  for (int i = 0; i < g_ridStoreCount; i++)
    if (memcmp(g_rids[i].mac, mac, 6) == 0) return &g_rids[i];
  return nullptr;
}
bool               g_linkOk   = false;

// --- Scan-source enable mask (ScanConfig.sources), persisted in NVS. The "2.4" toggle
// covers probe-request capture too (both are 2.4 GHz Wi-Fi). 802.15.4 has its own toggle. ---
uint8_t g_srcMask = (MASK_ALL & ~MASK_154);
void loadSrcMask() {  // also loads the time/GPS source preferences (both boards call this once at boot)
  Preferences p; p.begin("cydui", true);
  g_srcMask = p.getUChar("srcmask", (MASK_ALL & ~MASK_154));
  g_timePref = p.getUChar("tpref", SRC_PREFER_PHONE);
  g_gpsPref  = p.getUChar("gpref", SRC_PREFER_PHONE);
  p.end();
  devinfo::load();   // GATT identification on/off (cydui/gattrd)
  if (g_timePref > SRC_DEVICE_ONLY) g_timePref = SRC_PREFER_PHONE;
  if (g_gpsPref  > SRC_DEVICE_ONLY) g_gpsPref  = SRC_PREFER_PHONE;
}
void saveSrcPrefs() {
  Preferences p; p.begin("cydui", false);
  p.putUChar("tpref", g_timePref);
  p.putUChar("gpref", g_gpsPref);
  p.end();
}
void saveSrcMask() {
  Preferences p; p.begin("cydui", false);
  p.putUChar("srcmask", g_srcMask);
  p.end();
}

// --- Background scan: when ON the scan cycle keeps running on any (non-SD-heavy) screen, headless,
// so detection/logging continues while the user is on the menu / Phone Link. Persisted in NVS. ---
// Default ON. BGDEF_GEN (like DB_GEN) force-flips already-provisioned units to ON exactly once: bump it
// only to re-apply a new default (it overwrites a user's saved choice).
static constexpr uint32_t BGDEF_GEN = 1;
bool g_bgScan = true;
void loadBgScan() {
  Preferences p; p.begin("cydui", false);
  if (p.getULong("bgdef_gen", 0) < BGDEF_GEN) {
    p.putBool("bgscan", true);
    p.putULong("bgdef_gen", BGDEF_GEN);
  }
  g_bgScan = p.getBool("bgscan", true);
  p.end();
}
void saveBgScan() {
  Preferences p; p.begin("cydui", false);
  p.putBool("bgscan", g_bgScan);
  p.end();
}

void countBands(int& n24, int& n5, int& nble, int& nprb, int& n154) {
  n24 = n5 = nble = nprb = n154 = 0;
  for (int i = 0; i < g_detCount; i++) {
    switch (g_dets[i].source) {
      case (uint8_t)Source::BleScan:   nble++; break;
      case (uint8_t)Source::WifiProbe: nprb++; break;
      case (uint8_t)Source::Ieee802154: n154++; break;
      default: (g_dets[i].channel > 14 ? n5 : n24)++; break;
    }
  }
}

// --- C5 behavioral-detector flags (Detection.flags, protocol v6). Notable flags carry a minimum
// threat tier (applied after sigdb::score), a short on-screen label that overrides the sigdb
// signature label, and a lowercase token for the NDJSON "flags" key. iBeacon is informational
// only (no tier bump). Order = label priority when several are set. ---
struct FlagRule { uint16_t bit; sigdb::Tier floor; const char* label; const char* token; };
static const FlagRule kFlagRules[] = {
  { FLAG_BLE_FINDMY,      sigdb::Tier::Suspect, "Find My",    "findmy"     },
  { FLAG_WIFI_PWNAGOTCHI, sigdb::Tier::Likely,  "Pwnagotchi", "pwnagotchi" },
  { FLAG_WIFI_EVILTWIN,   sigdb::Tier::Likely,  "Evil Twin",  "eviltwin"   },
  { FLAG_BLE_ODID,        sigdb::Tier::Suspect, "Drone RID",  "droneid"    },
  { FLAG_BLE_IBEACON,     sigdb::Tier::None,    "iBeacon",    "ibeacon"    },
  { FLAG_WIFI_DATA_CLIENT,sigdb::Tier::None,    "",           "data"       },  // log token only (no label)
};
static char g_flagLabel[MAX_DET][16];  // aligned with g_dets; "" when no notable flag

const char* const kCatName[CAT_N] = {
  "", "Flock", "Axon", "ALPR", "Cam", "Ring", "Raven",
  "Glass", "Tracker", "Drone", "Deauth", "Flipper", "Skim", "Other"
};

uint8_t g_category[MAX_DET];  // aligned with g_dets; filled by computeScores()

// '+'-joined token list of the notable flags in `flags` ("" if none).
void flagTokens(uint16_t flags, char* out, size_t cap) {
  size_t o = 0;
  if (cap) out[0] = 0;
  for (const FlagRule& r : kFlagRules) {
    if (!(flags & r.bit)) continue;
    int w = snprintf(out + o, cap - o, o ? "+%s" : "%s", r.token);
    if (w < 0 || (size_t)w >= cap - o) { out[o] = 0; break; }
    o += w;
  }
  // "dl": a data-frame client never heard uplink -> its logged rssi is the AP's, not the client's.
  if ((flags & FLAG_WIFI_DATA_CLIENT) && !(flags & FLAG_WIFI_DATA_UPLINK) && cap - o > 3) {
    snprintf(out + o, cap - o, o ? "+dl" : "dl");
  }
}

// Label to show for detection i: the flag label when one exists, else the sigdb signature label.
const char* detLabel(int i) {
  return g_flagLabel[i][0] ? g_flagLabel[i] : sigdb::labelFor(g_score[i]);
}

// Map one detection to a category. Behavioral flags win over the sigdb label (they are the most
// specific signal); otherwise the roster label is matched by substring (labels are the
// /signatures.csv strings, e.g. "Flock IEEE", "Axon-Body", "ALPR-Motorola", "Wyze", "Ring").
Category categoryOf(int i) {
  uint16_t fl = g_dets[i].flags;
  if (fl & FLAG_BLE_ODID)                                return CAT_DRONE;
  if (fl & FLAG_BLE_FINDMY)                              return CAT_TRACKER;
  if (fl & (FLAG_WIFI_PWNAGOTCHI | FLAG_WIFI_EVILTWIN))  return CAT_DEAUTH;
  const char* l = detLabel(i);
  if (!l || !l[0]) return CAT_NONE;
  // Below "suspect" a Flock label is only a module maker's prefix (sigdb seed): no tile, no category alert.
  if (strstr(l, "Flock"))       return g_score[i].tier == sigdb::Tier::None ? CAT_NONE : CAT_FLOCK;
  if (strstr(l, "Axon"))        return CAT_AXON;
  if (strstr(l, "ALPR"))        return CAT_ALPR;
  if (strstr(l, "Raven"))       return CAT_RAVEN;
  if (strstr(l, "Ring"))        return CAT_RING;
  if (strstr(l, "OpenDroneID")) return CAT_DRONE;
  if (strstr(l, "Tile") || strstr(l, "SmartTag") || strstr(l, "FindMy") || strstr(l, "Find My"))
    return CAT_TRACKER;
  if (strstr(l, "RayBan") || strstr(l, "Meta") || strstr(l, "Luxottica") ||
      strstr(l, "Spectacles") || strstr(l, "Snap"))
    return CAT_GLASS;
  if (strstr(l, "Flipper"))     return CAT_FLIPPER;
  if (strstr(l, "Pineapple") || strstr(l, "Deauth") || strstr(l, "pwned") ||
      strstr(l, "Pwnagotchi") || strstr(l, "Hak5"))
    return CAT_DEAUTH;
  if (strstr(l, "Wyze") || strstr(l, "Hikvision") || strstr(l, "Arlo") || strstr(l, "Blink") ||
      strstr(l, "Tuya") || strstr(l, "Realtek") || strstr(l, "Amazon-Cam") || strstr(l, "Verkada") ||
      strstr(l, "Avigilon") || strstr(l, "Axis") || strstr(l, "Nest") || strstr(l, "Reolink") ||
      strstr(l, "SimpliSafe") || strstr(l, "Cam"))
    return CAT_CAM;
  if (strstr(l, "Skim"))        return CAT_SKIM;
  return CAT_OTHER;
}

// Score every current detection against the signature DB (aligned into g_score[]), then raise
// the tier to at least each set flag's floor and record the flag label.
// --- Evil-twin quiet filter (fw 0.43.0). The first two evil-twin alerts on hardware (2026-10-22 and 2026-11-23, the
// same spot) were one SSID on an old Actiontec Fios router and an eero that reused its name: legacy vs modern
// encryption, both weak, different makers. A real evil twin has to be close to win its victims, and often sits on an
// ESP/Pi-type or random address, or copies the real AP's vendor. So an SSID whose flagged BSSIDs are ALL
//  - at or below EVIL_WEAK_RSSI,
//  - globally administered (not random / locally set),
//  - unmatched by any signature OUI rule (Espressif, Raspberry Pi, Hak5, ... are in the DB),
//  - from at least two makers (OUIs), none of which shows up at two different encryption classes,
// is logged (with "alert":0) but raises no alert, and its rows get a Suspect floor instead of Likely.
// Anything we can't judge (one row, an older C5 with no encryption bits) alerts as before. Receive-side only.
static_assert(MAX_DET <= 255, "classifyEvilTwins keeps row indices in uint8_t");
static bool    g_evilQuiet[MAX_DET];   // aligned with g_dets
static uint8_t g_evilLoud = 0;         // SSIDs among this unit's own flagged rows that should alert
static uint8_t g_evilOwnSsids = 0;     // SSIDs among this unit's own flagged rows

static void classifyEvilTwins() {
  bool done[MAX_DET] = {};
  g_evilLoud = 0; g_evilOwnSsids = 0;
  for (int i = 0; i < g_detCount; i++) {
    g_evilQuiet[i] = false;
    if (!(g_dets[i].flags & FLAG_WIFI_EVILTWIN)) done[i] = true;
  }
  for (int i = 0; i < g_detCount; i++) {
    if (done[i]) continue;
    uint8_t members[MAX_DET]; int m = 0;   // MAX_DET <= 255
    for (int j = i; j < g_detCount; j++)
      if (!done[j] && strncmp(g_dets[j].name, g_dets[i].name, sizeof(g_dets[i].name)) == 0) { members[m++] = j; done[j] = true; }
    bool quiet = m >= 2, own = false, twoOuis = false;
    for (int a = 0; a < m; a++) {
      const Detection& d = g_dets[members[a]];
      if (g_detVia[members[a]] & 1) own = true;
      const uint16_t enc = d.flags & (FLAG_WIFI_ENC_OPEN | FLAG_WIFI_ENC_WEP | FLAG_WIFI_ENC_SEC);
      if (d.rssi > EVIL_WEAK_RSSI || (d.mac[0] & 0x02) || g_score[members[a]].bestOui >= 0 || !enc) quiet = false;
      for (int b = 0; b < a; b++) {
        const Detection& e = g_dets[members[b]];
        if (memcmp(d.mac, e.mac, 3) != 0) { twoOuis = true; continue; }
        if (enc != (e.flags & (FLAG_WIFI_ENC_OPEN | FLAG_WIFI_ENC_WEP | FLAG_WIFI_ENC_SEC))) quiet = false;  // one maker, two classes
      }
    }
    if (!twoOuis) quiet = false;
    for (int a = 0; a < m; a++) g_evilQuiet[members[a]] = quiet;
    if (own) { g_evilOwnSsids++; if (!quiet) g_evilLoud++; }
  }
}

bool evilQuiet(int i) { return i >= 0 && i < g_detCount && g_evilQuiet[i]; }

// The C5's count minus only the SSIDs this host can show are quiet: an evil SSID whose rows never reached us (C5 table
// eviction, a disabled source, MAX_DET) still alerts.
uint8_t evilAlertCount() {
  const uint8_t quiet = g_evilOwnSsids - g_evilLoud;
  return g_evilCount > quiet ? g_evilCount - quiet : 0;
}

void computeScores() {
  for (int i = 0; i < g_detCount; i++) sigdb::score(g_dets[i], g_score[i]);
  classifyEvilTwins();                        // needs every row's sigdb OUI match
  for (int i = 0; i < g_detCount; i++) {
    g_flagLabel[i][0] = 0;
    for (const FlagRule& r : kFlagRules) {
      if (!(g_dets[i].flags & r.bit)) continue;
      sigdb::Tier floor = r.floor;
      if (r.bit == FLAG_WIFI_EVILTWIN && g_evilQuiet[i]) floor = sigdb::Tier::Suspect;
      if (floor > g_score[i].tier) g_score[i].tier = floor;
      if (!g_flagLabel[i][0]) snprintf(g_flagLabel[i], sizeof(g_flagLabel[i]), "%s", r.label);
    }
    g_category[i] = (uint8_t)categoryOf(i);  // after score+flags so detLabel() is final
  }
}

// --- Aggregate C5 events (Status.deauth_recent / evil_count / rid_count, protocol v6). The values
// are refreshed by every requestScan(); an alert is held for EVENT_HOLD_MS so a one-cycle burst
// stays visible across the ~2 s poll cadence. Receive-side only: these are counts of frames the C5
// OBSERVED, nothing is transmitted. ---
uint16_t g_deauthRecent = 0;
link_protocol::DeauthInfo g_deauthInfo{};
uint8_t g_c5Mac[6] = {0};
bool    g_haveC5Mac = false;
uint32_t g_selfDrops = 0;
uint8_t  g_evilCount = 0, g_ridCount = 0;

// Unified position: a LIVE phone fix is PREFERRED, a live onboard NEO-6M fix (Status, v9) is the
// FALLBACK, and with neither live the most recent fix from either source is HELD (rows keep a
// position, marked "fix_age" in the log so readers know it is inferred). With no onboard GPS the
// Status carries gpsFix=0, so this is phone-only as before.
bool     g_onbValid = false;   // the C5's last Status reported a fix
float    g_onbLat = 0, g_onbLon = 0;   // last onboard fix (kept after it is lost: the held fallback)
uint32_t g_onbAtMs = 0;        // millis() of the last Status carrying an onboard fix (0 = never)
uint8_t  g_onbSats = 0;   // satellites the onboard NEO-6M reports (0 = none; nonzero even pre-fix during acquisition)
// Status arrives every ~2 s poll; a dropped link must not leave the last onboard fix looking live.
static constexpr uint32_t ONB_STALE_MS = 10000;
// A phone fix is preferred only while it is FRESH (< PHONE_FIX_FRESH_MS); past that a live onboard fix
// wins, so a pocketed phone hands over within ~10 s instead of freezing the position for the whole
// phone::hasGps() window (90 s). The phone stays the source (aging, marked fix_age) when onboard has no fix.
static constexpr uint32_t PHONE_FIX_FRESH_MS = 10000;
static constexpr uint32_t FIX_AGE_MARK_MS    = 10000;   // log fix_age once the fix in use is older than this
// User source preference (web Settings, CMD "P:<t><g>", NVS): SRC_PREFER_PHONE (default) /
// SRC_PREFER_DEVICE (the phone only fills in when the device has nothing) / SRC_DEVICE_ONLY (phone ignored).
uint8_t g_timePref = SRC_PREFER_PHONE, g_gpsPref = SRC_PREFER_PHONE;
// The source is decided ONCE per snapshot from one consistent phone read (lat / lon / stamp taken
// together under the phone's lock, stamps read before millis()), so a caller needing several fields
// can't mix a phone latitude with an onboard longitude, or take fix_age from a different source.
// Fleet (docs/fleet-mode.md §7, §16.6, §18): ONE fleet position. A joined CLIENT stamps the leader's fleet position
// ahead of its own sources under prefer-phone AND prefer-device (the fleet track is shared by design; only device-only
// opts out), and "live" is the LEADER's own judgement carried in Sync -- so every unit agrees on live vs held. The
// LEADER uses a member's live GPS only when it has no live fix of its own. (Time differs on purpose: under
// prefer-device a client's own live clocks rank above the fleet clock, see timeSource().)
PosFix posSnapshot() {
  PosFix f = {};
  float pla = 0, plo = 0; uint32_t pat = 0;
  bool phHad = g_gpsPref != SRC_DEVICE_ONLY && phone::gpsFix(&pla, &plo, &pat);  // device-only: phone ignored
  float fla = 0, flo = 0; uint32_t flAge = UINT32_MAX; bool flLive = false;
  bool flHad = g_gpsPref != SRC_DEVICE_ONLY && fleet::posFix(&fla, &flo, &flAge, &flLive);
  uint32_t now = millis();
  int32_t  d = (int32_t)(now - pat);
  uint32_t phAge  = phHad ? (d > 0 ? (uint32_t)d : 0) : UINT32_MAX;
  uint32_t onbAge = g_onbAtMs ? now - g_onbAtMs : UINT32_MAX;  // set by the link poll on this task
  f.phoneOk = phHad && phone::authed() && phAge < phone::PHONE_GPS_STALE_MS;
  f.onbOk   = g_onbValid && onbAge < ONB_STALE_MS;
  f.fleetOk = flHad && flLive;
  // A client whose own fix IS the fleet position (fw 0.47.5: its phone or GPS, relayed by the leader) stamps it directly,
  // not the copy that came back a Sync later.
  if (fleet::isClient() && f.fleetOk && !(fleet::gpsIsFleetPosition() && (f.phoneOk || f.onbOk))) f.src = 4;
  else if (g_gpsPref == SRC_PREFER_PHONE && f.phoneOk && (!f.onbOk || phAge < PHONE_FIX_FRESH_MS)) f.src = 1;
  else if (f.onbOk)   f.src = 2;
  else if (f.phoneOk) f.src = 1;  // prefer-device: the phone fills in only while the device has no fix
  else if (f.fleetOk) f.src = 4;  // leader with no live fix: a member's GPS
  else if (phHad || g_onbAtMs || flHad) f.src = 3;
  if (!f.src) return f;
  // Held fallback = whichever allowed source fixed most recently (ties -> phone, then onboard).
  uint8_t use = f.src == 4 ? 4 : f.src == 1 ? 1 : f.src == 2 ? 2 : 0;
  if (!use) use = (phHad && phAge <= onbAge && phAge <= flAge) ? 1 : (g_onbAtMs && onbAge <= flAge) ? 2 : 4;
  f.from  = use;
  f.lat   = use == 1 ? pla : use == 2 ? g_onbLat : fla;
  f.lon   = use == 1 ? plo : use == 2 ? g_onbLon : flo;
  f.ageMs = use == 1 ? phAge : use == 2 ? onbAge : flAge;
  f.live  = f.src == 1 || f.src == 2 || f.src == 4;
  f.aged  = f.src == 3 || f.ageMs > FIX_AGE_MARK_MS;
  return f;
}
int      posSource()    { return posSnapshot().src; }
bool     posLive()      { return posSnapshot().live; }
bool     posHasFix()    { return posSnapshot().src != 0; }
uint32_t posFixAgeS()   { return posSnapshot().ageMs / 1000; }
uint8_t  posAvailMask() { PosFix f = posSnapshot(); return (f.phoneOk ? 1 : 0) | (f.onbOk ? 2 : 0) | (f.fleetOk ? 4 : 0); }  // a disabled phone reads unavailable

// Unified wall-clock: the phone's synced time is PREFERRED; the onboard GPS's UTC (NEO-6M RMC, v10)
// is a FALLBACK so the device timestamps logs with no phone, as long as it has a fix. The GPS epoch
// is latched on first receipt and free-runs on the CYD's millis() (refreshed whenever a newer GPS
// epoch arrives, correcting drift). GPS gives UTC only, so we add the last phone tz offset (persisted
// in NVS) to show LOCAL time — matching phone::epochNow()'s local convention; 0 offset (never synced
// to a phone) means the fallback reads UTC until the first-ever phone sync teaches it the zone.
uint32_t g_gpsEpochUtc = 0;   // last UTC epoch from Status.gpsEpoch (0 = never)
uint32_t g_gpsEpochAtMs = 0;  // millis() when it was latched
// DS3231 RTC (docs/mini-build.md §6): lowest-priority persistent fallback, latched at boot by the board
// (hostboard::begin) only when rtcPresent(); 0 = none, so the CYD (no RTC) is unaffected.
uint32_t g_rtcEpochUtc = 0;   // UTC epoch read from the RTC (0 = none/invalid)
uint32_t g_rtcAtMs = 0;       // millis() when it was latched
// RTC write hook, installed by the board (S3) only. A hook, not a direct rtc:: call, so boards without an
// RTC (the CYD) never link the I2C driver (~32 KB) through this core.
void (*g_rtcWrite)(uint32_t utc) = nullptr;
// The device clock is READY (a fallback that can be trusted right now) while the onboard GPS is
// supplying time (a Status carried gpsEpoch within ONB_STALE_MS) or the RTC holds a valid time. A GPS
// epoch latched earlier keeps free-running and is still used as a last resort, but isn't "ready".
static bool phoneTimeOk()  { return g_timePref != SRC_DEVICE_ONLY && phone::hasTime(); }
static bool gpsTimeFresh() { return g_gpsEpochUtc && millis() - g_gpsEpochAtMs < ONB_STALE_MS; }
static bool rtcTimeOk()    { return g_rtcEpochUtc != 0; }
// Fleet clock (client only; the leader IS the source): fresh while Syncs arrive, then free-runs as a last resort.
static bool fleetTimeFresh() { return g_timePref != SRC_DEVICE_ONLY && fleet::timeFresh(); }
static bool fleetTimeEver()  { uint32_t u, a; return g_timePref != SRC_DEVICE_ONLY && fleet::timeFix(&u, &a); }
// Device clocks rank the same under every preference: fresh GPS > RTC > the free-running latched GPS
// clock. Prefer-phone puts the phone above all three; prefer-device puts it below, so once the device
// has ever had GPS time it keeps it (a 10 s Status gap can't flip the clock GPS -> phone -> GPS).
// A joined fleet client keeps the fleet's clock (the leader's best: its phone, else its own device clock) ahead of
// everything under prefer-phone; under prefer-device it ranks below the device's live clocks (docs §7).
int timeSource() {  // 0 none / 1 phone / 2 GPS / 3 RTC / 4 fleet
  if (g_timePref == SRC_PREFER_PHONE && fleetTimeFresh()) return 4;
  if (g_timePref == SRC_PREFER_PHONE && phoneTimeOk()) return 1;
  if (gpsTimeFresh()) return 2;
  if (rtcTimeOk())    return 3;
  if (fleetTimeFresh()) return 4;
  if (g_gpsEpochUtc)  return 2;
  if (phoneTimeOk())  return 1;  // prefer-device: the phone fills in only while the device has no clock at all
  return fleetTimeEver() ? 4 : 0;   // the leader went away: its clock keeps running here
}
bool     timeHasSync() { return timeSource() != 0; }
uint8_t  timeAvailMask() { return (phoneTimeOk() ? 1 : 0) | ((gpsTimeFresh() || rtcTimeOk()) ? 2 : 0) | (fleetTimeFresh() ? 4 : 0); }
uint32_t epochLocal() {
  int s = timeSource();
  if (s == 1) return phone::epochNow();
  if (s == 2) {
    uint32_t utc = g_gpsEpochUtc + (millis() - g_gpsEpochAtMs) / 1000;
    return utc - (uint32_t)(phone::tzOffsetMin() * 60);  // UTC-local offset -> local
  }
  if (s == 3) {
    uint32_t utc = g_rtcEpochUtc + (millis() - g_rtcAtMs) / 1000;
    return utc - (uint32_t)(phone::tzOffsetMin() * 60);  // RTC holds UTC: same offset convention as GPS
  }
  if (s == 4) {
    uint32_t u = 0, a = 0;
    if (!fleet::timeFix(&u, &a)) return 0;
    return u + (millis() - a) / 1000 - (uint32_t)(phone::tzOffsetMin() * 60);   // tz comes from the leader's Sync
  }
  return 0;
}

// Write-back sink: when the phone OR the onboard GPS has the time, discipline the RTC with that UTC —
// first chance after boot, then at most hourly. Prefer-phone takes the phone first, then GPS; prefer-device
// takes a fresh GPS time first, then the phone, then the latched GPS clock (the RTC is never a source for
// itself; see timeSource() for the live-read order). No-op unless the board has an RTC. Called every loop
// from core::servicePhoneCommands().
void disciplineRtc() {
  if (!g_rtcWrite || !hostboard::rtcPresent()) return;
  static bool     done = false;
  static uint32_t lastMs = 0;
  if (done && millis() - lastMs < 3600000UL) return;
  uint32_t utc = 0;
  // The clock in use right now (timeSource()), so the RTC follows the same ranking the logs use. Device-only: the
  // phone and fleet clocks are never sources, so they never reach the RTC either. The RTC never disciplines itself.
  uint32_t fu = 0, fa = 0;
  const int src = timeSource();
  const bool fromPhone = src == 1;
  const bool fromFleet = src == 4 && fleet::timeFix(&fu, &fa);
  if (fromPhone) utc = phone::epochNow() + (uint32_t)(phone::tzOffsetMin() * 60);  // local -> UTC
  else if (fromFleet) utc = fu + (millis() - fa) / 1000;            // a mini fleet client
  else if (src == 2 && g_gpsEpochUtc) utc = g_gpsEpochUtc + (millis() - g_gpsEpochAtMs) / 1000;
  if (utc < 1700000000UL) return;  // nothing trustworthy yet (before ~2023)
  g_rtcWrite(utc);
  g_rtcEpochUtc = utc; g_rtcAtMs = millis();
  done = true; lastMs = millis();
  Serial.printf("[CYD] RTC disciplined from %s (utc %lu)\n", fromPhone ? "phone" : fromFleet ? "fleet" : "GPS", (unsigned long)utc);
}
uint16_t g_deauthShown = 0;   // values captured when the alert was last raised (banner text)
uint8_t  g_evilShown = 0;
uint32_t g_deauthUntil = 0, g_evilUntil = 0;  // millis() deadlines (0 = never raised)
bool deauthAlertActive() { return g_deauthUntil && (int32_t)(g_deauthUntil - millis()) > 0; }
bool evilAlertActive()   { return g_evilUntil   && (int32_t)(g_evilUntil   - millis()) > 0; }
bool eventAlertActive()  { return deauthAlertActive() || evilAlertActive(); }

// --- Deauth alert filter (fw 0.42.0). The first real burst on hardware (2026-11-22 drive) was 21 unicast reason-7
// frames from a NETGEAR AP's own BSSID to one client: a router telling a client it is no longer associated with to
// stop sending. That shape is ordinary, so it is logged but raises no alert on its own. It still alerts when:
//  - any frame went to broadcast, or another sender is in the burst (a tool deauthing both ways shows the client as
//    a second sender), or the sender's address isn't the BSSID it names;
//  - the C5 sent no detail for the burst (alert as before);
//  - the same sender is still deauthing DEAUTH_SUSTAIN_MS after it was first seen. The C5 hears a channel ~160 ms
//    per sweep and starts a new burst after ~10 s quiet, so a continuous attack shows up as the same sender in the
//    next cycle (~30 s later); a one-off router burst doesn't.
// Limit: the C5 keeps only each sender's LATEST target, so several unicast targets from one sender look like one.
// Receive-side only, like everything here.
static bool s_deauthQuiet = false;   // this poll's burst is the benign shape and not sustained

// fw 0.47.9: the mirror shape is ordinary too: one client telling its own AP it is leaving (from = the client, to = the
// BSSID it names). Seen 4x on 2026-11-25/26: an Espressif client sending ~20 reason-8 disassocs to its Google mesh AP
// while roaming between two of its nodes. A tool forging both directions still shows two senders; a one-way flood still
// trips the DEAUTH_SUSTAIN_MS check.
static bool deauthBenignShape(const link_protocol::DeauthInfo& di) {
  if (!di.total || di.bcast || di.n != 1) return false;
  const link_protocol::DeauthSender& s = di.senders[0];
  if (s.count != di.total) return false;                 // frames from senders that no longer fit the table
  static const uint8_t kBcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
  if (!memcmp(s.dst, kBcast, 6) || !memcmp(s.src, s.dst, 6)) return false;
  const bool apToClient = !memcmp(s.src, s.bssid, 6);    // the AP dropping one of its clients
  const bool clientToAp = !memcmp(s.dst, s.bssid, 6);    // a client leaving its own AP
  return apToClient || clientToAp;
}

// Track benign-shaped senders across polls; returns true while `src` has been at it for DEAUTH_SUSTAIN_MS.
static bool deauthSustained(const uint8_t src[6], uint32_t now) {
  struct Seen { uint8_t mac[6]; uint32_t first, last; };
  static Seen seen[4] = {};
  static constexpr uint32_t FORGET_MS = 120000;          // quiet this long: the next burst counts as new
  Seen* hit = nullptr; Seen* oldest = &seen[0];
  for (Seen& e : seen) {
    if (e.last && now - e.last > FORGET_MS) e.last = 0;
    if (e.last && !memcmp(e.mac, src, 6)) hit = &e;
    if (!e.last || (oldest->last && e.last < oldest->last)) oldest = &e;
  }
  if (!hit) { hit = oldest; memcpy(hit->mac, src, 6); hit->first = now; }
  hit->last = now ? now : 1;
  return now - hit->first >= DEAUTH_SUSTAIN_MS;
}

uint16_t deauthAlertRate() {
  return (g_deauthRecent >= DEAUTH_ALERT && !s_deauthQuiet) ? g_deauthRecent : 0;
}

// Raise/hold the deauth + evil-twin alerts from the latest C5 Status and log an event line for each
// type at most once per EVENT_LOG_GAP_MS (never per cycle). Every burst over DEAUTH_ALERT is logged,
// alerting or not (deauthAlertRate()).
void updateEvents() {
  uint32_t now = millis();
  static uint32_t lastLog[2] = {0, 0};
  static bool     logged[2]  = {false, false};
  s_deauthQuiet = g_deauthRecent >= DEAUTH_ALERT && deauthBenignShape(g_deauthInfo) &&
                  !deauthSustained(g_deauthInfo.senders[0].src, now);
  if (g_deauthRecent >= DEAUTH_ALERT) {
    if (!s_deauthQuiet) {
      g_deauthUntil = now + EVENT_HOLD_MS; if (!g_deauthUntil) g_deauthUntil = 1;
      g_deauthShown = g_deauthRecent;
    }
    if (!logged[0] || now - lastLog[0] >= EVENT_LOG_GAP_MS) {
      logged[0] = true; lastLog[0] = now; logEvent("deauth", g_deauthRecent);
    }
  }
  if (g_evilCount > 0) {
    const uint8_t loud = evilAlertCount();
    if (loud) {
      g_evilUntil = now + EVENT_HOLD_MS; if (!g_evilUntil) g_evilUntil = 1;
      g_evilShown = loud;
    }
    if (!logged[1] || now - lastLog[1] >= EVENT_LOG_GAP_MS) {
      logged[1] = true; lastLog[1] = now; logEvent("eviltwin", g_evilCount);
    }
  }
}

// Fill idx[0..g_detCount) with detection indices sorted threat-tier-first then
// RSSI — the order shown on screen and streamed to the phone. Returns the count.
int buildSorted(int* idx) {
  for (int i = 0; i < g_detCount; i++) idx[i] = i;
  std::sort(idx, idx + g_detCount, [](int a, int b) {
    if (g_score[a].tier != g_score[b].tier) return g_score[a].tier > g_score[b].tier;
    return g_dets[a].rssi > g_dets[b].rssi;
  });
  return g_detCount;
}

int      g_sortIdx[MAX_DET];   // detections sorted tier-first then RSSI (see buildGroups)
DevGroup g_groups[MAX_DET];
int      g_groupCount = 0;

// Name to show for a device: its advertised name, or — when it has none — its MAC as text, so
// nameless devices stay individually identifiable instead of all collapsing to one "<hidden>".
// Returns either a pointer into g_dets[] (persistent) or a single static buffer; every caller
// consumes the result (copies/draws it) before the next call, so one buffer is safe.
// A GATT read of this device (BLE members only): its name, or "<maker> <model>"; "" when none / not read. Uses `buf`.
static const char* gattNameOf(const DevGroup* g, char* buf, size_t cap) {
  if (!g || !(g->srcMask & (1u << 2))) return "";      // srcTypeOf(): 2 = BLE
  const DevInfo* gi = devinfo::find(g->mac);
  return gi ? devinfo::nameOf(*gi, buf, cap) : "";
}

// An advertised name wins; a GATT name only replaces it when the advertised one is just its start (a truncated local
// name) or, fw 0.47.9, when it is only a hex ID (8+ hex digits, e.g. GE "C by GE" bulbs advertise "82D7FD3FAEC57791").
static bool gattBeatsAdvert(const char* gn, const char* adv) {
  if (!gn[0]) return false;
  const size_t al = strlen(adv);
  if (strlen(gn) > al && !strncmp(gn, adv, al)) return true;
  if (al < 8) return false;
  for (size_t i = 0; i < al; i++) if (!isxdigit((unsigned char)adv[i])) return false;
  return true;
}
const char* groupName(const DevGroup* g) {
  static char buf[32];  // "<vendor> AA:BB" or "AA:BB:CC:DD:EE:FF" + NUL; also the GATT "<maker> <model>"
  const char* gn = gattNameOf(g, buf, sizeof(buf));
  if (g && g->nameIdx >= 0 && g_dets[g->nameIdx].name[0]) {
    const char* adv = g_dets[g->nameIdx].name;
    return gattBeatsAdvert(gn, adv) ? gn : adv;
  }
  if (gn[0]) return gn;
  if (!g) { snprintf(buf, sizeof(buf), "?"); return buf; }
  // Nameless: if the OUI resolves to a known vendor (sigdb 'vendor,' rule), show "<vendor> <tail>" —
  // human-readable yet still distinguishable between same-vendor devices. Only for a real
  // (globally-administered) MAC that isn't a BLE rotating RPA, so randomized addresses can't be
  // mislabelled. Vendor lookup is display-only; it never affects scoring. Falls back to the raw MAC.
  bool realOui = (g->mac[0] & 0x02) == 0 &&                                     // IEEE globally-administered
                 !((g->srcMask & MASK_BLE) && (g->mac[0] & 0xC0) == 0x40);      // not a BLE RPA (top bits 01)
  const char* v = realOui ? sigdb::vendorFor(g->mac) : "";
  if (v && v[0])
    snprintf(buf, sizeof(buf), "%.14s %02X:%02X", v, g->mac[4], g->mac[5]);
  else
    snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
             g->mac[0], g->mac[1], g->mac[2], g->mac[3], g->mac[4], g->mac[5]);
  return buf;
}

char groupNameSrc(const DevGroup* g) {
  if (!g) return 0;
  char b[32];
  const char* gn = gattNameOf(g, b, sizeof(b));
  if (g->nameIdx >= 0 && g_dets[g->nameIdx].name[0]) {
    const char* adv = g_dets[g->nameIdx].name;
    if (gattBeatsAdvert(gn, adv)) return 'g';
    return (g_dets[g->nameIdx].flags & FLAG_BLE_NAME_CACHED) ? 'c' : 0;
  }
  return gn[0] ? 'g' : 0;
}

bool     g_scanActive = false;   // C5 polling on (START/STOP); independent of the screen
uint32_t g_lastCycleMs = 0;
uint32_t g_lastLinkOkMs = 0;                // millis() of the last successful scan exchange / ping

static uint8_t  s_xferDepth = 0;
static uint32_t s_xferStartMs = 0, s_xferPausedMs = 0;   // total ms spent inside transfers (wraps harmlessly)
static uint32_t pausedNowMs() { return s_xferPausedMs + (s_xferDepth ? millis() - s_xferStartMs : 0); }
uint32_t c5LinkAgeMs() {
  static uint32_t seenOk = 0, pausedAtOk = 0;   // the paused total when g_lastLinkOkMs last changed
  if (!g_lastLinkOkMs) return UINT32_MAX;
  if (g_lastLinkOkMs != seenOk) { seenOk = g_lastLinkOkMs; pausedAtOk = pausedNowMs(); }
  const uint32_t age = millis() - g_lastLinkOkMs, paused = pausedNowMs() - pausedAtOk;
  return age > paused ? age - paused : 0;
}
void hostXferBegin() {
  if (s_xferDepth++) return;
  c5LinkAgeMs();             // snapshot a fresh link-OK before the pause starts counting
  s_xferStartMs = millis();
}
void hostXferEnd() {
  if (s_xferDepth && !--s_xferDepth) s_xferPausedMs += millis() - s_xferStartMs;
}

int buildGroups() {
  buildSorted(g_sortIdx);
  int n = 0;
  for (int r = 0; r < g_detCount; r++) {
    int i = g_sortIdx[r];
    const Detection& d = g_dets[i];
    int gi = -1;
    for (int k = 0; k < n; k++)
      if (memcmp(g_groups[k].mac, d.mac, 6) == 0) { gi = k; break; }
    if (gi < 0) {
      gi = n++;
      DevGroup& g = g_groups[gi];
      memcpy(g.mac, d.mac, 6);
      g.tier = (int)g_score[i].tier; g.score = g_score[i].score; g.bestRssi = d.rssi; g.rep = i;
      g.nameIdx = -1; g.ie = 0; g.companyId = 0; g.whitelisted = false; g.srcMask = 0; g.flags = 0; g.via = 0;
    }
    DevGroup& g = g_groups[gi];
    if ((int)g_score[i].tier > g.tier) g.tier = (int)g_score[i].tier;
    if ((int)g_score[i].score > g.score) g.score = (int)g_score[i].score;
    if (d.rssi > g.bestRssi) { g.bestRssi = d.rssi; g.rep = i; }
    for (int s = 0; s < DET_MEMBER_SLOTS; s++)                            // a member hears it stronger (display only)
      if (g_detFleetRssi[i][s] > g.bestRssi) g.bestRssi = g_detFleetRssi[i][s];
    if (g_detPhoneRssi[i] > g.bestRssi) g.bestRssi = g_detPhoneRssi[i];  // the phone hears it stronger (display only)
    if (g.nameIdx < 0 && d.name[0]) g.nameIdx = i;
    if (!g.ie && d.ie_hash) g.ie = d.ie_hash;
    g.flags |= (uint16_t)((d.flags | g_detFleetFlags[i]) & (FLAGS_NOTABLE | FLAGS_DATA));
    g.srcMask |= (uint8_t)(1u << srcTypeOf(srcTag(d)));
    g.via |= g_detVia[i];
  }
  // Whitelist check per device (before the sort, which uses it): union of member sources,
  // first company ID / service UUID.
  static const uint8_t zeroSvc[16] = {0};
  for (int k = 0; k < n; k++) {
    DevGroup& g = g_groups[k];
    uint8_t bits = 0; uint16_t cid = 0; const uint8_t* svc = zeroSvc;
    for (int r = 0; r < g_detCount; r++) {
      const Detection& d = g_dets[g_sortIdx[r]];
      if (memcmp(d.mac, g.mac, 6) != 0) continue;
      bits |= (uint8_t)(1u << d.source);
      if (!cid) cid = d.companyId;
      if (svc == zeroSvc) for (int j = 0; j < 16; j++) if (d.svc[j]) { svc = d.svc; break; }
    }
    g.whitelisted = whitelist::match(g.mac, g.nameIdx >= 0 ? g_dets[g.nameIdx].name : nullptr,
                                     cid, svc, bits);
    g.companyId = cid;  // first company ID across members (for the detail screen + web maker label)
  }
  std::sort(g_groups, g_groups + n, [](const DevGroup& a, const DevGroup& b) {
    if (a.whitelisted != b.whitelisted) return !a.whitelisted;  // muted devices sink
    if (a.tier != b.tier) return a.tier > b.tier;
    return a.bestRssi > b.bestRssi;
  });
  // Per-group source strings, built once per cycle: distinct tags only (exact compare),
  // strongest first. tag = "2.4+PRB" for the screen, srcs = "2.4:-41,PRB:-55" for the phone.
  for (int k = 0; k < n; k++) {
    DevGroup& g = g_groups[k];
    g.tag[0] = 0; g.srcs[0] = 0;
    const char* seen[4]; int ns = 0;
    size_t tl = 0, sl = 0;
    for (int r = 0; r < g_detCount && ns < 4; r++) {
      const Detection& d = g_dets[g_sortIdx[r]];
      if (memcmp(d.mac, g.mac, 6) != 0) continue;
      const char* t = srcTag(d);
      bool dup = false;
      for (int s = 0; s < ns; s++) if (strcmp(seen[s], t) == 0) { dup = true; break; }
      if (dup) continue;
      seen[ns++] = t;
      int w = snprintf(g.tag + tl, sizeof(g.tag) - tl, tl ? "+%s" : "%s", t);
      if (w > 0 && (size_t)w < sizeof(g.tag) - tl) tl += w; else g.tag[tl] = 0;
      w = snprintf(g.srcs + sl, sizeof(g.srcs) - sl, sl ? ",%s:%d" : "%s:%d", t, d.rssi);
      if (w > 0 && (size_t)w < sizeof(g.srcs) - sl) sl += w; else g.srcs[sl] = 0;
    }
  }
  g_groupCount = n;
  return n;
}

// Category of a whole device (one MAC = one DevGroup). Behavioral flags (unioned across the
// device's members in g.flags) win; otherwise the category of its strongest-scoring member.
Category groupCategory(const DevGroup& g) {
  Category c;
  if      (g.flags & FLAG_BLE_ODID)                              c = CAT_DRONE;
  else if (g.flags & FLAG_BLE_FINDMY)                            c = CAT_TRACKER;
  else if (g.flags & (FLAG_WIFI_PWNAGOTCHI | FLAG_WIFI_EVILTWIN)) c = CAT_DEAUTH;
  else {
    int best = -1;
    for (int i = 0; i < g_detCount; i++)
      if (memcmp(g_dets[i].mac, g.mac, 6) == 0 && (best < 0 || g_score[i].score > g_score[best].score)) best = i;
    c = best >= 0 ? (Category)g_category[best] : CAT_OTHER;
  }
  // AirTag/Tile/SmartTag trackers are everywhere in daily life; counting every one as a threat
  // buries the real signal. Treat a tracker as the TRACKER threat category only when it is actually
  // FOLLOWING (ftier 2 = tracked across >=FOLLOW_SPAN_M of the GPS route); otherwise it drops out of
  // the HOME readout, the drill-down list, and the phone breakdown (all derive from this function).
  if (c == CAT_TRACKER && !isFollowing(g.mac)) return CAT_NONE;
  return c;
}

// Per-category live threat tally over the device groups. Counts only non-whitelisted devices at
// tier >= Suspect (same alarm basis as countTiers); records the worst tier seen per category so
// the readout can colour each chip. Returns the total threat devices.
int countCategories(int cnt[CAT_N], int worstTier[CAT_N], int scoreMax[CAT_N]) {
  for (int c = 0; c < CAT_N; c++) { cnt[c] = 0; worstTier[c] = 0; scoreMax[c] = 0; }
  int total = 0;
  for (int k = 0; k < g_groupCount; k++) {
    const DevGroup& g = g_groups[k];
    if (g.whitelisted || g.tier < (int)sigdb::Tier::Suspect) continue;
    Category c = groupCategory(g);
    cnt[c]++;
    if (g.tier > worstTier[c]) worstTier[c] = g.tier;
    if (g.score > scoreMax[c]) scoreMax[c] = g.score;
    total++;
  }
  return total;
}

// ---- fw 0.36.0: fleet-wide readout (Msg::Threats; docs/fleet-mode.md §25) ----
static_assert(CAT_N <= 16, "Category ids must fit ThreatSum / Msg::Threats");
static fleet::ThreatSum s_fleetThr;
static bool     s_fleetThrOk = false;
static uint32_t s_fleetThrAtMs = 0;    // when applyFleetAlerts last took a summary (self-expiring: a frozen loop cannot keep it)
static uint32_t g_pipelineMs = 0;      // end of the last full scan pipeline (leader: are the counts it sends current?)
static constexpr uint32_t FLEET_THR_FRESH_MS = 6000, FLEET_ALERT_HOLD_MS = 3000;
int g_fleetFollowN = 0;

bool fleetReadoutShown() { return s_fleetThrOk && millis() - s_fleetThrAtMs < FLEET_THR_FRESH_MS; }

int displayCategories(int cnt[CAT_N], int worstTier[CAT_N], int scoreMax[CAT_N], bool ownValid) {
  int total = countCategories(cnt, worstTier, scoreMax);
  if (!fleetReadoutShown()) return total;
  if (!ownValid) for (int c = 0; c < CAT_N; c++) { cnt[c] = 0; worstTier[c] = 0; scoreMax[c] = 0; }
  total = 0;
  for (int c = 0; c < CAT_N; c++) {           // max, not sum: the leader's counts already include this unit's rows
    if (s_fleetThr.cnt[c]   > cnt[c])       cnt[c]       = s_fleetThr.cnt[c];
    if (s_fleetThr.worst[c] > worstTier[c]) worstTier[c] = s_fleetThr.worst[c];
    if (s_fleetThr.score[c] > scoreMax[c])  scoreMax[c]  = s_fleetThr.score[c];
    total += cnt[c];
  }
  return total;
}
// Fleet-sourced alerts are held only FLEET_ALERT_HOLD_MS (re-raised every cycle while reported): the leader's flag
// already carries its own EVENT_HOLD_MS, so a second full hold would outlive the cause. Never shortens an own hold.
static void raiseUntil(uint32_t& until, uint32_t now) {
  uint32_t want = now + FLEET_ALERT_HOLD_MS; if (!want) want = 1;
  if (!until || (int32_t)(want - until) > 0) until = want;
}

void applyFleetAlerts() {
  s_fleetThrOk = fleet::fleetThreats(s_fleetThr);
  if (s_fleetThrOk) s_fleetThrAtMs = millis();
  g_fleetFollowN = s_fleetThrOk ? s_fleetThr.follow : 0;
  uint16_t dN = 0; uint8_t eN = 0, rN = 0;
  bool dUp, eUp;
  if (s_fleetThrOk) { dUp = s_fleetThr.deauth; eUp = s_fleetThr.evil; dN = s_fleetThr.deauthN; eN = s_fleetThr.evilN; }
  else { fleet::alertMax(&dN, &eN, &rN); dUp = dN >= DEAUTH_ALERT; eUp = eN > 0; }   // leader: members (zeros elsewhere)
  const uint32_t now = millis();
  if (dUp) {
    raiseUntil(g_deauthUntil, now);
    const uint16_t own = deauthAlertRate();
    g_deauthShown = own > dN ? own : dN;
  }
  if (eUp) {
    raiseUntil(g_evilUntil, now);
    const uint8_t own = evilAlertCount();
    g_evilShown = own > eN ? own : eN;
  }
}

bool fleetThreatFill(fleet::ThreatSum& s) {
  if (!g_scanActive || !g_pipelineMs || millis() - g_pipelineMs > FLEET_THR_FRESH_MS) return false;   // frozen table
  int cnt[CAT_N], worst[CAT_N], smax[CAT_N];
  countCategories(cnt, worst, smax);          // the leader's g_groups already hold every member's merged rows
  for (int c = 0; c < CAT_N; c++) {
    s.cnt[c]   = (uint8_t)(cnt[c] > 255 ? 255 : cnt[c]);
    s.worst[c] = (uint8_t)worst[c];
    s.score[c] = (uint8_t)(smax[c] > 255 ? 255 : (smax[c] < 0 ? 0 : smax[c]));
  }
  s.follow  = (uint8_t)(g_followN > 255 ? 255 : g_followN);   // raw count; the client gates it with FOLLOW_ALERTS_ENABLED
  s.deauth  = deauthAlertActive();            // after applyFleetAlerts: members' floods included
  s.evil    = evilAlertActive();
  s.deauthN = s.deauth ? g_deauthShown : 0;
  s.evilN   = s.evil ? g_evilShown : 0;
  uint16_t d; uint8_t e, r;
  fleet::alertMax(&d, &e, &r);
  s.ridN = g_ridCount > r ? g_ridCount : r;   // reserved: sent, not shown yet
  return true;
}

int countMuted() {
  int m = 0;
  for (int k = 0; k < g_groupCount; k++) if (g_groups[k].whitelisted) m++;
  return m;
}

FollowState g_follow[MAX_DET];
int         g_followCount = 0;
int         g_followN     = 0;   // devices currently FOLLOWING

void resetFollow() {
  memset(g_follow, 0, sizeof(g_follow));
  g_followCount = 0; g_followN = 0;
}

const FollowState* findFollow(const uint8_t* mac) {
  for (int i = 0; i < g_followCount; i++)
    if (memcmp(g_follow[i].mac, mac, 6) == 0) return &g_follow[i];
  return nullptr;
}

// True only when this MAC is currently FOLLOWING (ftier 2). Used to gate the TRACKER category so
// stationary/passing AirTags don't alarm — only a tracker tailing the user's route does.
bool isFollowing(const uint8_t* mac) {
  const FollowState* f = findFollow(mac);
  return f && f->ftier == 2;
}

void updateFollowState() {
  uint32_t now = millis();  // millis() wrap (~49 d) ignored, as elsewhere for a handheld session
  // Expire stale entries (compact in place).
  int w = 0;
  for (int i = 0; i < g_followCount; i++)
    if (now - g_follow[i].lastMs <= FOLLOW_TTL_MS) { if (w != i) g_follow[w] = g_follow[i]; w++; }
  g_followCount = w;

  uint32_t nowWin = now / FOLLOW_WINDOW_MS;
  // A long-held fix would read as "not moving": spatial scoring ignores fixes older than 90 s (a phone
  // between its ~5 s updates, or briefly aging, still counts).
  PosFix pf = posSnapshot();
  bool  gps = pf.src && pf.ageMs <= 90000;
  float lat = 0, lon = 0, cosLat = 1.0f;
  int32_t qLat = 0, qLon = 0;
  if (gps) {
    lat = pf.lat; lon = pf.lon;
    cosLat = cosf(lat * (float)M_PI / 180.0f);  // once per cycle; lat barely changes
    qLat = (int32_t)lroundf(lat * FOLLOW_QUANT);
    qLon = (int32_t)lroundf(lon * FOLLOW_QUANT);
  }

  for (int k = 0; k < g_groupCount; k++) {
    const DevGroup& g = g_groups[k];
    if (!(g.via & 1)) continue;   // fleet: only devices THIS unit hears (a member's position isn't ours)
    FollowState* f = nullptr;
    for (int i = 0; i < g_followCount; i++)
      if (memcmp(g_follow[i].mac, g.mac, 6) == 0) { f = &g_follow[i]; break; }
    if (!f) {
      if (g_followCount >= MAX_DET) {  // full: evict oldest. Routine in busy RF (5 min TTL vs a ~2 s rebuild), so tracking caps at MAX_DET devices
        int o = 0;
        for (int i = 1; i < g_followCount; i++)
          if (now - g_follow[i].lastMs > now - g_follow[o].lastMs) o = i;
        f = &g_follow[o];
      } else f = &g_follow[g_followCount++];
      memset(f, 0, sizeof(*f));
      memcpy(f->mac, g.mac, 6);
      f->firstMs = now; f->baseWin = (uint8_t)nowWin;
      f->rssiMin = 127; f->rssiMax = -128;
      f->anchorLat = f->anchorLon = NAN;
      f->flags = FF_ACTIVE;
    }
    if (f->sightings < 0xFFFF) f->sightings++;
    f->lastMs = now;
    // Roll the presence mask forward so bit0 = the current window.
    uint8_t delta = (uint8_t)((uint8_t)nowWin - f->baseWin);
    if (delta) { f->windowMask = delta >= 32 ? 0 : (f->windowMask << delta); f->baseWin = (uint8_t)nowWin; }
    f->windowMask |= 1u;
    int r = constrain(g.bestRssi, -127, 127);
    if (r < f->rssiMin) f->rssiMin = (int8_t)r;
    if (r > f->rssiMax) f->rssiMax = (int8_t)r;
    if (gps) {
      if (isnan(f->anchorLat)) {
        f->anchorLat = lat; f->anchorLon = lon;
        f->lastQLat = qLat; f->lastQLon = qLon; f->distinctFixes = 1;
      } else {
        // Equirectangular: dx = dLon*cos(lat), dy = dLat, 1 deg ~ 111320 m.
        float dx = (lon - f->anchorLon) * cosLat * 111320.0f;
        float dy = (lat - f->anchorLat) * 111320.0f;
        float d  = sqrtf(dx * dx + dy * dy);
        if (d > f->maxSpanM) f->maxSpanM = d;
        if ((qLat != f->lastQLat || qLon != f->lastQLon) && f->distinctFixes < 255) {
          f->distinctFixes++; f->lastQLat = qLat; f->lastQLon = qLon;
        }
      }
      f->flags |= FF_HADGPS;
    }
  }
}


void computeFollowScores() {
  g_followN = 0;
  for (int i = 0; i < g_followCount; i++) {
    FollowState& f = g_follow[i];
    int pers = __builtin_popcount(f.windowMask);
    bool gpsOk = (f.flags & FF_HADGPS) && !isnan(f.anchorLat);
    float span = gpsOk ? f.maxSpanM : 0;
    int fixes  = gpsOk ? f.distinctFixes : 0;
    int sc = FOLLOW_W_PERSIST * ((pers >= FOLLOW_PERSIST_B1) + (pers >= FOLLOW_PERSIST_B2) + (pers >= FOLLOW_PERSIST_B3))
           + FOLLOW_W_SPAN    * ((span >= FOLLOW_SPAN_B1) + (span >= FOLLOW_SPAN_B2) + (span >= FOLLOW_SPAN_B3))
           + FOLLOW_W_FIXES   * ((fixes >= FOLLOW_FIXES_B1) + (fixes >= FOLLOW_FIXES_B2) + (fixes >= FOLLOW_FIXES_B3));
    if (span >= FOLLOW_SPAN_MIN && (f.rssiMax - f.rssiMin) <= FOLLOW_RSSI_SPREAD) sc += FOLLOW_W_STABLE;
    // Look up this MAC's group: threat boost (sigdb tier above None), whitelist state, and the
    // data the RPA false-positive guard needs (source + flags + tier).
    bool whitelisted = false;
    uint8_t  grpSrcMask = 0, grpTier = (uint8_t)sigdb::Tier::None;
    uint16_t grpFlags = 0;
    for (int k = 0; k < g_groupCount; k++)
      if (memcmp(g_groups[k].mac, f.mac, 6) == 0) {
        if (g_groups[k].tier != (int)sigdb::Tier::None) sc += FOLLOW_W_THREAT;
        whitelisted = g_groups[k].whitelisted;
        grpSrcMask = g_groups[k].srcMask; grpFlags = g_groups[k].flags; grpTier = (uint8_t)g_groups[k].tier;
        break;
      }
    // Whitelisted (known) devices never raise the follow alert or the magenta LED.
    if (whitelisted) { f.score = 0; f.ftier = 0; continue; }
    f.score = (uint8_t)min(sc, 100);
    // Follow false-positive guard: a benign BLE RPA (privacy-rotating phone/wearable with no threat
    // signature and no notable flag) never escalates to FOLLOWING — it can only reach PERSISTENT.
    bool benignRpa = (grpSrcMask & MASK_BLE) && macIsBleRpa(f.mac) &&
                     grpTier == (uint8_t)sigdb::Tier::None && (grpFlags & FLAGS_NOTABLE) == 0;
    // PERSISTENT is time-only and capped: only GPS movement can reach FOLLOWING.
    if (gpsOk && span >= FOLLOW_SPAN_M && fixes >= FOLLOW_FIXES && pers >= FOLLOW_PERSIST_FOLLOW && !benignRpa) f.ftier = 2;
    else if (pers >= FOLLOW_PERSIST_ONLY) f.ftier = 1;
    else f.ftier = 0;
    if (f.ftier == 2) g_followN++;
  }
}

void countTiers(int& susp, int& lk, int& conf) {
  susp = lk = conf = 0;
  for (int i = 0; i < g_detCount; i++) {
    bool muted = false;  // known (whitelisted) devices don't count toward the alarm totals
    for (int k = 0; k < g_groupCount; k++)
      if (memcmp(g_groups[k].mac, g_dets[i].mac, 6) == 0) { muted = g_groups[k].whitelisted; break; }
    if (muted) continue;
    switch (g_score[i].tier) {
      case sigdb::Tier::Suspect:   susp++; break;
      case sigdb::Tier::Likely:    lk++;   break;
      case sigdb::Tier::Confirmed: conf++; break;
      default: break;
    }
  }
}

// This device's own BLE MAC, cached at boot so we can drop our own advertisement
// from the scan results (the CYD's phone-link peripheral is visible to the C5's BLE
// scan). Captured at runtime -> device-agnostic, works on any CYD unit.
uint8_t g_ownMac[6]   = {0};
bool    g_haveOwnMac  = false;

// Read once from eFuse, so it's known with the AP down: the C5 keeps listing an AP for its 30 s TTL after it stops.
void ownApMac(uint8_t out[6]) {
  static uint8_t ap[6]; static bool have = false;
  if (!have) have = esp_read_mac(ap, ESP_MAC_WIFI_SOFTAP) == ESP_OK;
  memcpy(out, ap, 6);
}

bool isSelfDet(const Detection& d) {
  bool self = g_haveOwnMac && d.source == (uint8_t)Source::BleScan && memcmp(d.mac, g_ownMac, 6) == 0;
  if (!self && d.source == (uint8_t)Source::BleScan) {             // our previous address, still in the C5's 30 s table
    uint8_t k[16];
    self = phone::ownIrk(k) && phone::rpaMatch(d.mac, k);
  }
  if (!self && g_haveC5Mac && d.source == (uint8_t)Source::WifiProbe) self = memcmp(d.mac, g_c5Mac, 6) == 0;   // a member reporting our C5
  if (!self && d.source == (uint8_t)Source::WifiScan) { uint8_t ap[6]; ownApMac(ap); self = memcmp(d.mac, ap, 6) == 0; }
  if (!self) self = fleet::isFleetSelf(d.mac, d.source);   // the rest of the fleet, and the phones
  if (self) g_selfDrops++;
  return self;
}

// Bag-safe touch lock (also settable from the web app via CMD "K1"/"K0"); declared here so pushStatus
// can report it. The padlock glyph + 2-tap gesture live further down (drawLockGlyph/serviceTouchLock).
bool g_touchLocked = false;

// Scan-cycle LED (works headless). The core keeps a two-colour pattern (A == B = solid) that
// applyScanLed() picks once per cycle and tickScanLed() alternates every LED_ALT_MS, or a breathing colour that a
// 25 ms esp_timer drives (so it stays smooth while loop() is busy reading a scan burst or redrawing). Priority:
// Axon = red/blue; else a base colour of Flock/ALPR = amber > Ring/Cam/Glass = cyan > follow = magenta
// > fleet idle (fw 0.38.0: leader solid blue, joined client slow blue breathing, searching client fast yellow
// breathing) > link green/red; an event alert (deauth / evil twin) alternates red with that base. Threat colours
// use the same per-category counts as the HOME tiles: this unit's own only while the link is up (stale otherwise),
// plus a fresh fleet summary on a fleet client (displayCategories).
// Every LED write goes through ledWrite() under s_ledMux: loop() and the breathing timer never write at once.
static constexpr uint32_t LED_ALT_MS = 700;
static constexpr uint16_t BREATH_SLOW_MS = 4000, BREATH_FAST_MS = 1200;   // joined client / searching client
static constexpr uint8_t  BREATH_MIN = 8;                                  // floor of the 0..255 level (never fully dark)
static constexpr uint32_t BREATH_TICK_US = 25000;
static LedColor s_ledA = LedColor::Off, s_ledB = LedColor::Off;
static bool     s_ledPhase = false;
static uint32_t s_ledAtMs  = 0;
static SemaphoreHandle_t  s_ledMux = nullptr;
static esp_timer_handle_t s_breathTimer = nullptr;
static uint16_t s_breathMs = 0;                    // 0 = not breathing (guarded by s_ledMux)
static LedColor s_breathColor = LedColor::Off;
static uint32_t s_breathT0 = 0;
static LedColor s_curColor = LedColor::Off;        // what the LED shows now, for ledRefresh()
static uint8_t  s_curLevel = 0;

static bool ledLock(TickType_t wait) {
  if (!s_ledMux) s_ledMux = xSemaphoreCreateMutex();   // first use is always from loop(), before the timer exists
  return s_ledMux && xSemaphoreTake(s_ledMux, wait) == pdTRUE;
}
static void ledUnlock() { xSemaphoreGive(s_ledMux); }
static void ledWrite(LedColor c, uint8_t level) {   // caller holds s_ledMux
  s_curColor = c; s_curLevel = level;
  hostboard::setScanLedLevel(c, level);
}

static void breathTick(void*) {                     // esp_timer task: short, never blocks
  if (!ledLock(0)) return;                          // loop() is writing: skip this frame
  if (s_breathMs) {
    const uint32_t p = (millis() - s_breathT0) % s_breathMs;
    const float x = (1.0f - cosf(6.2831853f * (float)p / (float)s_breathMs)) * 0.5f;   // 0..1..0
    ledWrite(s_breathColor, (uint8_t)(BREATH_MIN + (255 - BREATH_MIN) * x * x));          // squared: eases at the bottom
  }
  ledUnlock();
}

static LedColor linkColor() { return g_linkOk ? LedColor::Green : LedColor::Red; }

static void setLedPattern(LedColor a, LedColor b) {
  if (!s_breathMs && a == s_ledA && b == s_ledB) return;  // unchanged: keep an alternation's rhythm across cycles
  if (!ledLock(portMAX_DELAY)) return;
  const bool wasBreathing = s_breathMs != 0;
  s_breathMs = 0;                                   // the timer writes nothing from here on
  s_ledA = a; s_ledB = b; s_ledPhase = false; s_ledAtMs = millis();
  ledWrite(a, 255);
  ledUnlock();
  if (wasBreathing && s_breathTimer) esp_timer_stop(s_breathTimer);
}

static void setLedBreath(LedColor c, uint16_t periodMs) {
  if (s_breathMs == periodMs && s_breathColor == c) return;   // unchanged: keep its rhythm across cycles
  if (!s_breathTimer) {
    esp_timer_create_args_t args = {};
    args.callback = &breathTick;
    args.name = "ledbreath";
    if (esp_timer_create(&args, &s_breathTimer) != ESP_OK) { s_breathTimer = nullptr; setLedPattern(c, c); return; }
  }
  if (!ledLock(portMAX_DELAY)) return;
  const bool wasBreathing = s_breathMs != 0;
  s_breathColor = c; s_breathMs = periodMs; s_breathT0 = millis();
  s_ledA = s_ledB = c;                              // a single colour: tickScanLed() leaves it alone
  ledWrite(c, BREATH_MIN);                          // the cycle starts at its dim end
  ledUnlock();
  if (!wasBreathing) esp_timer_start_periodic(s_breathTimer, BREATH_TICK_US);
}

void ledRefresh() {
  if (!ledLock(portMAX_DELAY)) return;
  hostboard::setScanLedLevel(s_curColor, s_curLevel);
  ledUnlock();
}

// Fleet idle colours (fw 0.38.0): a leader is solid blue; a client breathes, slow blue once joined and fast yellow
// while it searches for its leader. A C5 link loss still shows red, and any threat / alert colour overrides these.
// Threat colours use the fleet-wide readout (displayCategories) while the leader's summary is fresh.
static bool showFleetIdle() {                       // true when it set the LED
  if (!g_linkOk) return false;
  if (fleet::isClient()) {
    if (fleet::clientJoined()) setLedBreath(LedColor::Blue, BREATH_SLOW_MS);
    else                       setLedBreath(LedColor::Yellow, BREATH_FAST_MS);
    return true;
  }
  if (fleet::role() == fleet::ROLE_LEADER) { setLedPattern(LedColor::Blue, LedColor::Blue); return true; }
  return false;
}

void applyScanLed() {
  int cnt[CAT_N] = {0}, worst[CAT_N], smax[CAT_N];
  if (g_linkOk || fleetReadoutShown()) displayCategories(cnt, worst, smax, g_linkOk);   // own table only while the link is up
  if (cnt[CAT_AXON]) { setLedPattern(LedColor::Red, LedColor::Blue); return; }
  const bool inFleet = fleet::isClient() || fleet::role() == fleet::ROLE_LEADER;
  LedColor base = (inFleet && g_linkOk) ? LedColor::Blue : linkColor();
  bool idle = true;
  if (cnt[CAT_FLOCK] || cnt[CAT_ALPR])                      { base = LedColor::Amber;   idle = false; }
  else if (cnt[CAT_RING] || cnt[CAT_CAM] || cnt[CAT_GLASS]) { base = LedColor::Cyan;    idle = false; }
  else if (followAlertDisplayN() > 0)                       { base = LedColor::Magenta; idle = false; }
  if (eventAlertActive())          setLedPattern(LedColor::Red, base);
  else if (idle && showFleetIdle()) {}
  else                             setLedPattern(base, base);
}

void tickScanLed() {
  if (s_breathMs || s_ledA == s_ledB || millis() - s_ledAtMs < LED_ALT_MS) return;
  if (!ledLock(portMAX_DELAY)) return;
  s_ledAtMs = millis();
  s_ledPhase = !s_ledPhase;
  ledWrite(s_ledPhase ? s_ledB : s_ledA, 255);
  ledUnlock();
}

void showLinkLed() {   // the plain idle colour: the fleet colours above, else link green / red
  if (!showFleetIdle()) setLedPattern(linkColor(), linkColor());
}

// One scan → score → log → render cycle, also mirrored to the phone app. The board's UI work is done
// through the hostboard:: / hostui:: hooks (CYD repaints; the headless host does nothing).
ScanCycleResult core::runScanCycle() {
  ScanCycleResult res{};
  hostboard::sample();  // refresh the battery reading every cadence (independent of the C5 link)
  bool fleetOnly = false;
  uint32_t lp = millis();
  auto lap = [&lp](LoopPhase p) { const uint32_t t = millis(); g_loopMs[p] += t - lp; lp = t; };
  const bool polled = requestScan();
  lap(LP_SCAN);
  // Fleet leader whose OWN C5 is really down (past the sticky window, not a busy miss) while members still report:
  // run the pipeline on the members' rows alone so the merged view keeps working (docs/fleet-mode.md §9.2).
  if (!polled && c5LinkAgeMs() >= LINK_STICKY_MS && fleet::hasRemote()) {
    g_detCount = 0; g_ridStoreCount = 0;
    g_deauthRecent = 0; g_evilCount = 0; g_ridCount = 0;   // no stale local C5 events
    fleet::mergeRemote();
    phonerows::merge();
    fleetOnly = true;
  }
  if (!polled && !fleetOnly) {
    // BUSY MISS: the C5 didn't answer (it's in its Wi-Fi-scan busy window). This is not a link
    // failure. Keep the last table/view (requestScan zeroed g_detCount but we skip the pipeline, so
    // g_groups/g_scanView and the on-screen list stay as they were), don't push the empty table to
    // the phone, and keep the link dot/LED green until LINK_STICKY_MS of total silence. Re-poll soon
    // so we catch the C5 the moment it frees up, instead of waiting the full cadence.
    g_linkOk = c5LinkAgeMs() < LINK_STICKY_MS;
    if (!g_linkOk) { g_deauthRecent = 0; g_evilCount = 0; g_ridCount = 0; }  // no stale C5 events
    applyFleetAlerts();   // the fleet summary keeps flowing while this unit's own C5 is busy or down
    applyScanLed();
    hostui::onBusyMiss();  // link dot + clock only (never touches the list region); headless in background
    g_lastCycleMs = millis() - (SCAN_CYCLE_MS - SCAN_RETRY_MS);  // fire the next poll in ~SCAN_RETRY_MS
    res.busyMiss = true;
    return res;
  }
  if (polled) {
    g_linkOk = true; g_lastLinkOkMs = millis();
    fleet::mergeRemote();   // leader: members' rows join this cycle's table (no-op on every other unit)
    phonerows::merge();     // the connected phone's own BLE scan, after the units' rows (they get first claim on MAX_DET)
  } else {
    g_linkOk = false;       // fleet-only cycle: the view is the members' rows
  }
  computeScores();
  buildGroups();  // once per cycle; shared by the board's view and pushDetections()
  updateFollowState();
  computeFollowScores();
  updateEvents();   // deauth / evil-twin alert hold + rate-limited event log lines
  g_pipelineMs = millis(); if (!g_pipelineMs) g_pipelineMs = 1;
  applyFleetAlerts(); // fleet: the banner / LED alerts also follow what the other units see (no log lines)
  applyScanLed();   // alert / follow / link LED (works headless)
  lap(LP_PROC);
  int newCount = logNewDetections();
  logRidEvents();   // rate-limited per-MAC Remote-ID event lines
  logDevInfoEvents(); // GATT identification results, once per device per log file
  logFollowEvents(); // rate-limited per-MAC FOLLOWING event lines
  logDevPos();      // fleet: this unit's own GPS fix vs the fleet position (devpos lines)
  lap(LP_LOG);
  int n24, n5, nble, nprb, n154; countBands(n24, n5, nble, nprb, n154);
  int susp, lk, conf; countTiers(susp, lk, conf);
  Serial.printf("[CYD] table=%d (2.4:%d 5G:%d BLE:%d PRB:%d 154:%d) new=%d uniq=%d threats S%d/L%d/C%d db=%d\n",
                g_detCount, n24, n5, nble, nprb, n154, newCount, (int)activeStream().uniqCount,
                susp, lk, conf, sigdb::loaded());
  res.newCount = newCount;
  res.n24 = n24; res.n5 = n5; res.nble = nble; res.nprb = nprb; res.n154 = n154;
  res.susp = susp; res.lk = lk; res.conf = conf;
  pushStatus();
  pushDetections();
  lap(LP_PHONE);
  hostui::onScanCycle(res);  // CYD: rebuild the scan view + repaint if on the scanner screen
  if (polled) fleet::forwardCycle();   // client: send what changed to the leader (no-op on every other unit)
  return res;
}
