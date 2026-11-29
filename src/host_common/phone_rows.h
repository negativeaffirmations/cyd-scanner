#pragma once
// Phone rows: the connected phone's OWN BLE scan (web app features/phonescan.js, Android app only) sent to this unit
// over the PHDET characteristic (phone.cpp, 9a1e0008, authed writes only) and merged into this cycle's table as a
// display-only "seen by" member (VIA_PHONE = g_detVia bit 7), like a fleet member's rows. Phase 1 of the phone fleet
// member (HANDOFF 2026-11-29). Never written to this unit's SD log, never in the follow engine / uniq / event lines,
// never forwarded to a fleet leader (all of those already require g_detVia bit 0): the phone logs its own file.
//
// PHDET frame: [ver=1][seq u8][hflags u8][cnt u8] + cnt x link_protocol::Detection (81 B, the C5's wire struct,
// little-endian). hflags bit0 = the phone's scan is unfiltered (foreground), bit1 = screen on. cnt 1..6
// (3 fit a 252 B write). Anything else is dropped and counted.
#include <stdint.h>
#include <stddef.h>
#include "link_protocol.h"

namespace phonerows {

// NimBLE host task (phone.cpp write callback). Copies the rows into the staging table under a lock.
void onWrite(const uint8_t* data, size_t len);

// Main loop, once per scan cycle after fleet::mergeRemote(): fold fresh staged rows into g_dets. Drops the whole
// table while no phone is authenticated. Returns the rows appended (devices only the phone hears).
int merge();

// Phase 4 (fleet): a client forwards its phone's fresh rows to the leader (Msg::PhoneBatch, fleet_client.cpp), the
// leader stores them here too (they stay when the leader has no phone of its own) and merges them as phone rows.
void ingestFleet(const uint8_t* rows, int cnt);                        // leader: cnt raw Detections from a member
// client: this unit's phone rows updated after sinceMs; *upToMs = when it looked (under the table lock): pass it as the next
// sinceMs, so a row stored meanwhile is sent exactly once.
int  takeFresh(link_protocol::Detection* out, int max, uint32_t sinceMs, uint32_t* upToMs);

// Serial "phonerows" diagnostic.
void printStatus();

// Phase 3: "the phone scans BLE for this unit" (opt-in, NVS cydui/phble, CMD "O:<0|1>"). While it is on AND the phone
// has sent foreground frames (hflags bit0 + bit1) for PHB_HOLD_MS with none missing for PHB_LOST_MS, adjustPlan() drops
// the BLE phase from this unit's own ScanPlan, so its C5 spends that radio time on Wi-Fi. Anything else (screen off,
// a filtered background scan, no frames, the phone gone) gives BLE back on the next StartScan.
void loadPrefs();                       // once at boot
void setPhoneBle(bool on);              // NimBLE task (CMD) or loop; saved to NVS
bool phoneBleSetting();
int  phoneBleState();                   // STATUS phb: 0 off, 1 on but standing by (BLE stays on the C5), 2 active
void adjustPlan(link_protocol::ScanPlan& plan);   // requestScan(), after fleet::currentPlan()

}  // namespace phonerows
