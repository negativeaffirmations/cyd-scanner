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

namespace phonerows {

// NimBLE host task (phone.cpp write callback). Copies the rows into the staging table under a lock.
void onWrite(const uint8_t* data, size_t len);

// Main loop, once per scan cycle after fleet::mergeRemote(): fold fresh staged rows into g_dets. Drops the whole
// table while no phone is authenticated. Returns the rows appended (devices only the phone hears).
int merge();

// Serial "phonerows" diagnostic.
void printStatus();

}  // namespace phonerows
