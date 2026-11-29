// Phone rows (see phone_rows.h).
#include "phone_rows.h"
#include <Arduino.h>
#include <string.h>
#include "host_core.h"
#include "phone.h"
#include "link_protocol.h"

#include <Preferences.h>
#include "host_log.h"

using namespace link_protocol;

namespace phonerows {

#ifndef PHONE_ROWS_MAX
#define PHONE_ROWS_MAX (MAX_DET / 3)   // CYD 32 (~2.8 KB heap), S3 64
#endif
static constexpr uint32_t TTL_MS = 20000;   // = the fleet's REMOTE_TTL_MS: a row the phone stopped sending drops out
static constexpr uint8_t  FRAME_VER = 1;
static constexpr size_t   HDR = 4;
static constexpr uint8_t  MAX_CNT = 6;

struct Row { Detection d; uint32_t lastMs; bool used, fleet; };   // fleet = a member's phone row (phase 4), not this unit's phone

static Row* g_rows = nullptr;        // allocated on the first valid frame, kept for the boot (small; no free/use race)
static portMUX_TYPE g_mux = portMUX_INITIALIZER_UNLOCKED;
// Diagnostics (written in the NimBLE task, read by the serial command; torn reads are harmless).
static uint32_t g_frames = 0, g_rowsIn = 0, g_bad = 0, g_full = 0, g_lastMs = 0, g_merged = 0, g_appended = 0;
static uint8_t  g_lastSeq = 0, g_lastFlags = 0;
// Phase 3 health: the last frame that said "foreground, unfiltered" and when an unbroken run of them began.
static constexpr uint32_t PHB_HOLD_MS = 30000, PHB_LOST_MS = 15000;
static volatile bool g_phBle = false;
static volatile uint32_t g_fgLastMs = 0, g_fgSinceMs = 0;

static bool sameRow(const Detection& a, const Detection& b) { return a.source == b.source && !memcmp(a.mac, b.mac, 6); }

static uint32_t g_fleetIn = 0;   // rows a member forwarded from its phone (leader, phase 4)

// Copy cnt raw Detection rows (unaligned, as received) into the table: this unit's phone (PHDET) or a member's (PhoneBatch).
static void store(const uint8_t* src, int cnt, bool fleet) {
  if (!g_rows) {
    g_rows = (Row*)calloc(PHONE_ROWS_MAX, sizeof(Row));
    if (!g_rows) { g_bad++; return; }
  }
  const uint32_t now = millis();
  portENTER_CRITICAL(&g_mux);
  for (int k = 0; k < cnt; k++) {
    Detection d;
    memcpy(&d, src + (size_t)k * sizeof(Detection), sizeof(Detection));
    if (d.source != (uint8_t)Source::BleScan) continue;   // v1: BLE only (no Source for Classic yet)
    d.name[sizeof(d.name) - 1] = 0;
    d.channel = 0; d.ie_hash = 0; d.panId = 0; memset(d.bssid, 0, sizeof(d.bssid));
    d.flags &= (FLAG_BLE_IBEACON | FLAG_BLE_FINDMY | FLAG_BLE_ODID);   // only what a phone can decode from an advert
    int slot = -1, freeSlot = -1, oldest = 0;
    for (int i = 0; i < PHONE_ROWS_MAX; i++) {
      Row& r = g_rows[i];
      if (r.used && sameRow(r.d, d)) { slot = i; break; }
      if (!r.used) { if (freeSlot < 0) freeSlot = i; }
      else if ((int32_t)(g_rows[oldest].lastMs - r.lastMs) > 0 || !g_rows[oldest].used) oldest = i;
    }
    if (slot < 0) { if (freeSlot >= 0) slot = freeSlot; else { slot = oldest; g_full++; } }
    g_rows[slot].d = d; g_rows[slot].lastMs = now; g_rows[slot].used = true; g_rows[slot].fleet = fleet;
    if (fleet) g_fleetIn++; else g_rowsIn++;
  }
  portEXIT_CRITICAL(&g_mux);
}

void onWrite(const uint8_t* data, size_t len) {
  if (len < HDR || data[0] != FRAME_VER) { g_bad++; return; }
  const uint8_t cnt = data[3];
  if (!cnt || cnt > MAX_CNT || len != HDR + (size_t)cnt * sizeof(Detection)) { g_bad++; return; }
  store(data + HDR, cnt, false);
  const uint32_t now = millis();
  g_frames++; g_lastMs = now; g_lastSeq = data[1]; g_lastFlags = data[2];
  if ((data[2] & 3) == 3) {
    if (!g_fgLastMs || now - g_fgLastMs > PHB_LOST_MS) g_fgSinceMs = now;   // a new healthy run
    g_fgLastMs = now;
  } else g_fgLastMs = 0;   // screen off / filtered scan: hand BLE back at once
}

void ingestFleet(const uint8_t* rows, int cnt) { if (rows && cnt > 0) store(rows, cnt, true); }

int takeFresh(Detection* out, int max, uint32_t sinceMs, uint32_t* upToMs) {
  *upToMs = millis() - 1;
  if (!g_rows || !phone::authed()) return 0;
  int n = 0;
  portENTER_CRITICAL(&g_mux);
  *upToMs = millis() - 1;   // window (sinceMs, upToMs]: a row stamped this very ms (stored before or after the lock) goes next call
  for (int i = 0; i < PHONE_ROWS_MAX && n < max; i++) {
    const Row& r = g_rows[i];
    if (r.used && !r.fleet && (int32_t)(r.lastMs - sinceMs) > 0 && (int32_t)(r.lastMs - *upToMs) <= 0) out[n++] = r.d;
  }
  portEXIT_CRITICAL(&g_mux);
  return n;
}

int merge() {
  if (!g_rows) return 0;
  const bool authed = phone::authed();
  const uint32_t now = millis();
  uint8_t peer[6]; const bool havePeer = phone::peerMac(peer);
  int added = 0;
  for (int j = 0; j < PHONE_ROWS_MAX; j++) {
    Detection d; bool live = false;
    portENTER_CRITICAL(&g_mux);
    Row& r = g_rows[j];
    if (r.used) {
      if (now - r.lastMs >= TTL_MS || (!r.fleet && !authed)) r.used = false;   // expired, or this unit's phone is gone
      else { d = r.d; live = true; }
    }
    portEXIT_CRITICAL(&g_mux);
    if (!live) continue;
    if (isSelfDet(d) || (havePeer && !memcmp(d.mac, peer, 6))) continue;   // our own units' adverts, the phone itself
    int k = -1;
    for (int x = 0; x < g_detCount; x++) if (g_dets[x].source == d.source && !memcmp(g_dets[x].mac, d.mac, 6)) { k = x; break; }
    if (k >= 0) {
      // A unit (this one or a member) has it: its row stays as it is; the phone's RSSI + flags go to the display-only
      // side arrays, as for a fleet member (REV-001).
      if (d.rssi > g_detPhoneRssi[k]) g_detPhoneRssi[k] = d.rssi;
      g_detFleetFlags[k] |= d.flags;
      g_detVia[k] |= VIA_PHONE;
      g_merged++;
    } else if (g_detCount < MAX_DET) {
      g_dets[g_detCount] = d;   // a phone-only row: never logged (no bit 0)
      clearFleetRssi(g_detCount); g_detFleetFlags[g_detCount] = 0;
      g_detPhoneRssi[g_detCount] = d.rssi;
      g_detVia[g_detCount++] = VIA_PHONE;
      added++; g_appended++;
    }
  }
  return added;
}

void loadPrefs() {
  Preferences p;
  if (p.begin("cydui", true)) { g_phBle = p.getBool("phble", false); p.end(); }
}
void setPhoneBle(bool on) {
  g_phBle = on;
  Preferences p;
  if (p.begin("cydui", false)) { p.putBool("phble", on); p.end(); }
  Serial.printf("[phonerows] phone scans BLE: %s\n", on ? "on" : "off");
}
bool phoneBleSetting() { return g_phBle; }
int phoneBleState() {
  if (!g_phBle) return 0;
  const uint32_t now = millis(), last = g_fgLastMs;
  const bool healthy = phone::authed() && last && now - last <= PHB_LOST_MS && now - g_fgSinceMs >= PHB_HOLD_MS;
  return healthy ? 2 : 1;
}
// Why the phone isn't covering BLE (any more), for the {"evt":"phoneble","on":0} line.
static const char* offReason() {
  if (!g_phBle) return "setting";
  if (!phone::authed()) return "phone";
  if (!g_fgLastMs) return "screen";   // the last frame said background / filtered scan
  return "silent";
}

void adjustPlan(link_protocol::ScanPlan& plan) {
  static bool was = false;   // the plan last sent had BLE handed to the phone
  const bool now = phoneBleState() == 2;
  if (now != was) {
    was = now;
    logPhoneBle(now, now ? "" : offReason());
    Serial.printf("[phonerows] phone %s this unit's BLE scan%s%s\n", now ? "takes over" : "gives back",
                  now ? "" : ": ", now ? "" : offReason());
  }
  if (!now) return;
  if (!(plan.phases & PLAN_VALID)) {   // solo / FULL: every Wi-Fi phase (the fleet's WIFI role template, fleet_link.cpp)
    plan = ScanPlan{};
    plan.phases = PLAN_AP24 | PLAN_AP5 | PLAN_PROM24 | PLAN_PROM5 | PLAN_154 | PLAN_VALID;   // 15.4 still needs its source bit
    plan.prom24Ms = 6000; plan.prom5Ms = 5000; plan.gapMs = 500;
  }
  else plan.phases &= (uint8_t)~PLAN_BLE;   // a fleet role keeps its share, minus BLE
}

void printStatus() {
  int n = 0;
  if (g_rows) {
    const uint32_t now = millis();
    portENTER_CRITICAL(&g_mux);
    for (int i = 0; i < PHONE_ROWS_MAX; i++) if (g_rows[i].used && now - g_rows[i].lastMs < TTL_MS) n++;
    portEXIT_CRITICAL(&g_mux);
  }
  Serial.printf("[phonerows] %s, %d live row(s) of %d, frames %lu, rows in %lu, bad %lu, table full %lu, "
                "last seq %u flags 0x%02X %lu ms ago, merged %lu, phone-only %lu, from members %lu, phone-BLE %s\n",
                phone::authed() ? "phone authed" : "no phone", n, PHONE_ROWS_MAX, (unsigned long)g_frames,
                (unsigned long)g_rowsIn, (unsigned long)g_bad, (unsigned long)g_full, g_lastSeq, g_lastFlags,
                (unsigned long)(g_lastMs ? millis() - g_lastMs : 0), (unsigned long)g_merged, (unsigned long)g_appended, (unsigned long)g_fleetIn,
                g_phBle ? (phoneBleState() == 2 ? "ACTIVE" : "standby") : "off");
}

}  // namespace phonerows
