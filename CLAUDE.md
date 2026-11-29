# CLAUDE.md — cyd-scanner

Guidance for Claude Code when working in this repository.

## What this project is

**cyd-scanner** is counter-surveillance firmware for detecting Flock Safety
cameras and similar surveillance hardware (ALPR cameras, covert wireless cameras,
tracking beacons) by their RF signatures. It runs on a two-board system:

- **ESP32-2432S028R "CYD"** — the host: touchscreen UI, 2.4 GHz Wi-Fi/BLE scanning,
  storage, and display of detections.
- **ESP32-C5 DevKit** — a radio co-processor adding **5 GHz Wi-Fi 6** and
  **802.15.4 (Zigbee/Thread)** coverage the CYD's ESP32 cannot provide.

The goal is a portable, self-contained scanner that observes nearby RF
(Wi-Fi APs/clients, BLE advertisements, 802.15.4 devices — via active scanning plus passive
promiscuous capture), matches them against
signatures of known surveillance gear (e.g. MAC OUI ranges, SSID patterns, probe
behavior), and surfaces detections on the CYD's touchscreen.

### Scope / ethics / privacy

This is a **defensive, privacy-research** tool. It observes and fingerprints nearby surveillance
RF, and to do that it **actively scans** — standard BLE/Wi-Fi scanning that solicits a response
(e.g. a BLE `SCAN_REQ` to pull a device's scan-response **name + service UUIDs**, active Wi-Fi
scanning) is expected and **required**: the device/name/UUID fingerprinting this project depends on
does not work without it. The line that stays off-limits is **interfering with or attacking** other
devices, not transmitting as such:
- **Don't attack or disrupt anything it observes** — no jamming, deauth, injection, spoofing,
  beacon/probe floods, or any other active interference with another device's operation. Ordinary
  scanning that a device answers *by design* is fine; anything that degrades, hijacks, spoofs, or
  denies service to a third-party device is not.
- **The tool's own radios transmit freely for its own function** — the CYD's BLE GATT phone link,
  the on-demand Wi-Fi SoftAP (log download), active scan requests, and (contemplated) a link so
  **multiple of the user's own scanner devices talk to each other** (share detections / correlate
  sightings across a small fleet).
- **Brief read-only GATT queries are in scope (owner decision, 2026-11-25).** To identify devices,
  the scanner may connect briefly to a connectable BLE device that does not require pairing and
  read the standard identification characteristics a device exposes to any central by design:
  GAP Device Name (0x2A00) / Appearance (0x2A01), and Device Information (0x180A) manufacturer,
  model, firmware / hardware revision. Limits that keep it from becoming interference: **read only**
  (no writes, no notify / indicate subscriptions, no pairing or bonding, no attribute discovery past
  those services); **one connection at a time, a hard timeout of a few seconds**, then disconnect;
  **rarely per device** (once, retried only after a long back-off; an address that refuses or times
  out is not hammered); skip devices that are not connectable or that the user whitelists; never read
  serial numbers or other unique identifiers beyond what the device already broadcasts. Anything
  beyond this (writes, pairing, holding connections, probing services for vulnerabilities) is still
  out of scope.
- When in doubt whether a feature crosses from "scan / fingerprint / coordinate our own devices"
  into "interfere with / attack / DoS someone else's device," stop and ask.

This tool exists to expose *surveillance devices* — machines that
collect data on everyone without consent. Those devices have no privacy interest this
project is obligated to respect; revealing their uniqueness is the point, and no lawful
device-fingerprinting capability here is limited for a machine's sake. The project's
privacy concern is **human**, and one-directional: captured data can incidentally include
identifiers of bystanders' devices (phone, wearable, etc.) alongside GPS and timestamps.
**Such data must never be committed to this public repository.** Keep real captures on your
own storage; the repo ships only code, device signatures, and synthetic examples.

## Hardware

Two boards. Full pin tables and quick reference:
**[hardware/PINOUT.md](hardware/PINOUT.md)** — read this before writing any pin-level code.

| Board                 | Role            | Radios                                              |
|-----------------------|-----------------|-----------------------------------------------------|
| ESP32-2432S028R (CYD) | Host + UI       | Wi-Fi 2.4 GHz b/g/n, BT Classic + BLE 4.2           |
| ESP32-C5 DevKit       | Radio co-proc   | Wi-Fi 6 2.4 **+ 5 GHz**, BLE 5.0, 802.15.4          |

Datasheets, pinout diagrams, and board images live under
[hardware/boards/](hardware/boards/). When new reference material is added there,
update [hardware/PINOUT.md](hardware/PINOUT.md) accordingly.

### Key pin facts to remember
- **CYD display** (ILI9341/ST7789 SPI): MOSI 13, MISO 12, SCLK 14, CS 15, DC 2, backlight 21.
- **CYD touch** (XPT2046, separate bus): CLK 25, CS 33, MOSI 32, MISO 39, IRQ 36.
- **CYD SD**: CS 5, MOSI 23, SCK 18, MISO 19.
- **CYD GPIO beyond display/touch/SD:** 22/27 = C5 UART link; **35** (input-only, ADC1_CH7) =
  **battery-sense divider** (100k/100k off switched Vbat, `power.*`); **26** still free (no speaker,
  and the TP4056 CHRG pad is not wired); serial header 1/3 free. See [hardware/PINOUT.md](hardware/PINOUT.md) §4–§5.
- **ESP32-C5** console UART0 on 11/12; USB-Serial/JTAG on 13/14; strapping pins 8/9.
- ⚠️ **ESP32-C5 pins 25 & 26 are UNVERIFIED / possibly swapped** vs. online docs.
  Follow the numbers printed on the physical board (which the repo's edited pinout
  JPEG and PINOUT.md match), but **test before using** either pin. Prefer other GPIO
  for critical signals until confirmed. See the caveat in [hardware/PINOUT.md](hardware/PINOUT.md).

## Architecture: two boards, one project

Each board is a separate MCU with its own firmware binary, so each gets its **own
PlatformIO environment** — but both live in **one project/repo** because they share
a UART link protocol and are developed together.

- **CYD is the master.** It drives the UI, polls the C5, scores detections against
  the signature DB, logs to SD, and hosts the phone link.
- **C5 is the scanning co-processor.** It runs Wi-Fi (2.4 + 5 GHz) AP scan, promiscuous
  probe/IE capture, active BLE scanning, and opt-in 802.15.4 continuously, streaming
  detections back to the CYD on request.
- **Phone link (implemented):** the CYD is a BLE GATT peripheral for a phone web app
  (time/GPS sync, log download, DB reload) and can raise an on-demand Wi-Fi SoftAP for
  bulk log download. See "Phone link + web app" below.

Planned layout:

```
src/
  cyd/            # CYD host firmware      → [env:cyd]
  c5/             # ESP32-C5 firmware      → [env:c5]
lib/
  link_protocol/  # shared UART message structs — compiled into BOTH envs
```

`build_src_filter` per env keeps each board from compiling the other's sources.
Anything under `lib/` is auto-included, so the shared protocol stays in sync by
construction.

## Build & tooling

This is a **PlatformIO** project (see [platformio.ini](platformio.ini)).

- `[env:cyd]` — board `jczn_2432s028r`, `build_src_filter = +<cyd/>`.
- `[env:c5]` — board `esp32-c5-devkitc-1` (verified against the installed pioarduino
  platform), `build_src_filter = +<c5/>`, `board_build.partitions = huge_app.csv`
  (Wi-Fi + BLE overflow the default 1.3MB app partition).
- Both use the pioarduino espressif32 platform + Arduino framework.

### Flashing the ESP32-C5 (important gotcha)

The C5 DevKit has **two** USB-C ports:
- **Native "USB" port** (enumerates as VID `303A:1001`, USB-Serial/JTAG) — **use this
  to flash.** Auto-download works with no button presses. Serial console also comes
  out here because the env sets `-D ARDUINO_USB_MODE=1 -D ARDUINO_USB_CDC_ON_BOOT=1`.
- **"UART" port** (external bridge, VID `2E3C:5740`) — **does NOT flash reliably**:
  its auto-reset is only half-wired, so esptool fails with "No serial data received"
  even after manual BOOT+RST. Only use it as a plain serial console (and then only
  with `CDC_ON_BOOT=0`).

The CYD flashes normally over its single CH340 micro-USB/USB-C port (auto-reset works;
the first upload attempt occasionally glitches — just retry). COM port numbers are
not stable across replugs; identify boards by USB VID:PID (CYD = CH340 `1A86:7523`,
C5 native = `303A:1001`).

Build/flash each board independently:

```bash
pio run -e cyd -t upload -t monitor   # build + flash + monitor the CYD
pio run -e c5  -t upload -t monitor   # build + flash + monitor the C5
pio run                               # build all envs
pio device monitor -e cyd             # serial monitor only
```

### Inter-board link (working — hard-won notes)

The CYD⇄C5 UART link (CYD GPIO22/27 ⇄ C5 GPIO4/5, GND) is validated end to end:
the CYD commands the C5, which scans dual-band Wi-Fi and streams `Detection` frames
back (5 GHz included). Things that matter, learned the hard way:

- **Wiring must be mechanically solid.** Loose dupont/JST contacts pass small frames
  (Ping) but drop the larger detection burst. The `LINK_MONITOR` build mode in both
  `main.cpp` (heartbeat + live loss counter on the CYD screen/LED) is the tool for
  hunting bad contacts — flip it on, reseat wires, watch loss go to 0%.
- **The protocol is strictly synchronous request/response.** The CYD sends ONE
  command, then waits for the C5's closing `Status(scanning=0)` before sending
  anything else. Do NOT interleave pings or a second command mid-scan — the C5
  blocks during `WiFi.scanNetworks()` and can't read, so extra commands pile up in
  its RX buffer and the two boards desync. (The C5 also flushes stale RX after a
  scan as a safety net.)
- **Scan timeout must exceed a full dual-band scan.** A 2.4+5 GHz scan can take
  ~10 s; the CYD's scan timeout is 20 s. (A future improvement is async/per-band
  scanning so the UI isn't blocked ~10 s per refresh.)
- **Bigger RX buffers**: both sides call `setRxBufferSize()` before `begin()` so a
  ~1.5 KB detection burst fits without overflow.
- **C5 link UART uses the XTAL clock** (`setClockSource(UART_CLK_SRC_XTAL)` before
  `begin()`) so Wi-Fi PLL activity can't shift its baud. Good practice on any ESP32
  UART that runs alongside Wi-Fi. (For the original-ESP32 CYD, the equivalent is
  `UART_CLK_SRC_REF_TICK` — relevant only once the CYD does its own Wi-Fi scanning.)
- Link runs at 115200 (see `LINK_BAUD` in `link_protocol.h`).

### Scanner architecture (current)

- **C5 = continuous async scanner.** It **time-slices the Wi-Fi radio** between two
  phases (see `src/c5/promisc.*`): an async dual-band AP scan (`WiFi.scanNetworks(true)`,
  2.4 + 5 GHz beacons) and **two back-to-back passive promiscuous-capture windows** (Phase 2):
  **`PH_PROMISC`** sweeps all 2.4 GHz channels 1–11 (~160 ms dwell, ~4.5 s), then **`PH_PROMISC5`**
  sweeps the common US non-DFS 5 GHz channels (36/40/44/48/149/153/157/161/165, ~160 ms, ~4 s) so a
  camera on a 5 GHz AP is caught too (`esp_wifi_set_channel()` switches band by channel number; DFS
  52–144 skipped — an unassociated STA often can't park there). Both capture Wi-Fi **client probe
  requests** + **beacon/probe-resp 802.11 IE fingerprints** + **associated-client DATA frames** (the
  client MAC in the clear — `addr2` on an uplink/ToDS frame, `addr1` on a downlink/FromDS frame — of a
  device already joined to a home AP: a Ring/Nest/Wyze camera that neither beacons nor, once joined,
  probes; emitted as a Wi-Fi client / `Source::WifiProbe`, throttled by a recent-MAC ring) — all the
  client behavior `scanNetworks()` can't see.
  **BLE is PAUSED for both promiscuous windows** (and the 802.15.4 window) — a
  continuous NimBLE scan runs at ~99% radio duty and *starves* the passive promiscuous RX to near-zero
  (measured ~2 mgmt frames/window with BLE live vs ~100+ paused). **From 2026-11-21 BLE is also paused
  during the active AP scan** in the full (legacy) time-slice (`g_apBleHold`, `pauseBleForAp()`): sharing
  the radio stretched the dual-band AP scan 12.3 s → 28.5 s. BLE gets its own 8 s slot instead (the gap
  before each AP scan, `g_bleWinMs`): cycle 40 s → 29 s (just under the 30 s table TTL), BLE devices per
  cycle unchanged at the bench (22 vs 22.6), but BLE is now blind ~21 s per cycle (was 8.5 s). A fleet BLE
  role keeps BLE alongside its AP scan; Wi-Fi roles have BLE off. C5 USB console: `blepause on|off`,
  `blewin <ms>` (not saved) and a per-cycle `[C5] cycle …` line (AP-scan ms, BLE-on ms, devices heard).
  The `blePaused()` helper gates every BLE (re)start path.
  All sources merge into a shared **detection table** (dedup by source+MAC, 30 s TTL,
  mutex-guarded because the BLE + promiscuous callbacks run in separate tasks; a captured
  IE fingerprint is preserved across scan refreshes). Scanning never blocks the link.
  Promiscuous capture itself is **receive-only** — it just monitors 802.11 frames (BLE scanning is
  active; see the Scope section). The C5 prints a per-window `mgmt/data/dataClient` capture-health
  line to its USB console.
- **Onboard GPS (C5, protocol v9 position; v10 adds time).** A GY-NEO6MV2 NEO-6M is wired to the C5 on
  **UART0** (console is USB-CDC, so UART0 is free; RX = GPIO15, TX = -1 → **receive-only**, 9600 8N1, XTAL
  clock). `src/c5/gps.*` runs a clean-room checksum-verified `$GxRMC`/`$GxGGA` NMEA parser, holds the latest
  fix (mutex-guarded), and `sendStatus()` folds `gpsLat`/`gpsLon` (deg·1e7) + alt/sats/fix **+ `gpsEpoch`
  (UTC secs from the RMC date+time, v10)** into every `Status` frame. The CYD routes position through a
  unified `posHasFix()/posLat()/posLon()` accessor and **time through `timeHasSync()/epochLocal()/
  timeSource()`** (log NDJSON, status bar clock, STATUS `gps=`/`time=`/`tsrc=`, follow scoring, session
  rename). **Phone is PREFERRED for both** (it fuses A-GPS/cell); the onboard fix/clock is the **fallback**.
  **Position freshness (fw 0.13.0, tightened 0.14.0):** the phone is an AVAILABLE source while connected and it
  wrote a fix within `PHONE_GPS_STALE_MS` (90 s) — a pocketed screen-off Android Chrome page stops
  `watchPosition` — and the onboard GPS while a Status carried a fix within 10 s. `posSource()`: the phone if
  its fix is < 10 s old (`PHONE_FIX_FRESH_MS`) or onboard has none; else live onboard; else **hold the most
  recent fix** of either (3). Log lines carry `"fix_age":<s>` when held OR the fix in use is > 10 s old
  (`posAged()`; see the SD-log notes). (0.13.0 kept a stale phone fix "live" for the whole 90 s — the
  2026-10-24 mini drive froze 86 s unmarked before onboard took over.) Follow scoring ignores fixes > 90 s old.
  **Source preference (fw 0.15.0, `g_timePref`/`g_gpsPref`, CMD `P:`):** *prefer phone* = the rules above
  (default); *prefer device* = live onboard fix / any device clock (fresh GPS time > valid RTC > the free-running latched GPS clock, the same device order prefer-phone uses below the phone) first,
  the phone only while the device has nothing; *device only* = the phone's fix/time is ignored entirely (also
  for the held fallback and RTC discipline; the phone's tz offset is still learned).
  GPS time is UTC, so the CYD adds the **last phone tz offset, persisted in NVS** (`cydscan/tzoff`,
  `phone::tzOffsetMin()`), to show LOCAL time with no phone after the first-ever sync (UTC until then); the
  CYD status-bar clock is **cyan when GPS keeps time**, white when phone-synced (the web icons use source
  dots — see STATUS `gav`/`tav`). With no module
  fitted the Status carries `gpsFix=0`/`gpsEpoch=0`, so behaviour is identical to phone-only.
  (`PROTOCOL_VERSION` 9→10, `sizeof(Status)`=28; both boards flash together.) **v11** (2026-10-23) adds
  `Detection.bssid[6]` (`sizeof(Detection)`=81) + the data-client flag bits — see the SD-log `bssid`/`data` notes.
- **C5 behavioral detectors (added in protocol v6; link now v13).** Alongside fingerprint capture the C5 decodes
  broadcast adverts/beacons and sets per-detection `DetFlags` bits (in `link_protocol.h`), all
  **receive-only**: `FLAG_BLE_IBEACON`, `FLAG_BLE_FINDMY` (Apple 0x004C mfr-data types 0x02 / 0x12),
  `FLAG_WIFI_PWNAGOTCHI` (beacon DE:AD:BE:EF IE / "pwnd"), `FLAG_WIFI_EVILTWIN` (same SSID from ≥2
  BSSIDs at **different encryption** — a small C5 SSID table, encryption-mismatch verdict to avoid
  roaming false-positives), and `FLAG_BLE_ODID` (OpenDroneID / Remote-ID **presence** — BLE 0xFFFA
  service data or the Wi-Fi vendor IE). **Full ASTM F3411 decode is IN PROGRESS** on branch
  `remoteid-decode`: `src/c5/remoteid.*` decodes the broadcast (UAS ID, drone + operator
  lat/lon, height/speed) from the 0xFFFA service data (increment 1 printed it to the C5 USB console, no
  protocol change). **Increment 2 (DONE — both boards flashed v8 + validated end-to-end):**
  `Reply::RemoteId` (0x91) + a 75-byte `RemoteId` struct → **protocol bumped to v8** (both boards flash
  together); the C5 emits one frame per active emitter inside its scan-dump burst (mutex-guarded
  `remoteid::snapshot()`), the CYD stores it keyed to a `Detection` by MAC (`g_rids[8]`) with a
  serial `[RID]` readout. Validated against the `tools/odid-tx/` bench transmitter (a spare ESP32-S3
  broadcasting ODID; see its README). **Increment 3 (DONE — CYD detail UI + NDJSON `rid` line):** the
  device-detail screen shows a `-- Remote-ID --` block (drone ID, drone + operator lat/lon, height,
  geo-alt, speed, heading — reused by the scanner detail AND the category drill-down), and a per-emitter
  `"evt":"rid"` NDJSON line is logged; the temporary serial readout was removed. CYD-only, no protocol
  bump. **Increment 4 (DONE — DETS RID block + web-app map):** the CYD appends a RID block to the DETS
  phone stream (v6, CYD→phone — no link bump), and the web app shows a Remote-ID section + plots the
  drone + operator positions (green drone marker, operator marker, connecting line) on the device-modal
  map and the Map page (live from the stream, and from logged `"evt":"rid"` lines). **Remote-ID decode
  is now complete (increments 1–4).** Plan: [docs/remoteid-decode.md](docs/remoteid-decode.md).
  It also **counts deauth/disassoc frames it OBSERVES** (never sends any) into a sliding window with
  a ~10 s sticky peak, and reports aggregate counts in `Status`: `deauth_recent`, `evil_count`,
  `rid_count`. **Link v13 (fw 0.30.0):** it also keeps who sent them (up to 4 senders, reset after ~10 s of quiet)
  and streams that as `Reply::Deauth` (`DeauthInfo`) while a burst is live; `Status.wifiMac` carries its own STA MAC. `Detection.flags` is 16-bit as of v6. The active BLE scan also captures up to
  `SVC16_MAX` extra 16-bit service UUIDs per device in `Detection.svc16[]` (protocol v7), so the
  CYD can match a signature UUID even when it isn't the first advertised. (Signature matching still
  runs on the CYD.)
- **CYD = poller + UI + logger.** Every ~2 s it sends `StartScan`, the C5 instantly
  dumps its current table (fast, no blocking scan), and the CYD shows per-source
  counts (2.4 GHz / 5 GHz / BLE) + the strongest devices, sorted by RSSI. It drops its
  **own** BLE advertisement (`phone::ownMac()`, from `NimBLEDevice::getAddress()`) and the
  **connected phone's** BLE address (`phone::peerMac()`, from the GATT link) from the
  results — both captured at runtime, so device-agnostic. The phone filter is best-effort:
  phones use rotating random BLE addresses, so their scanned advertisements may not match
  the connection address.
- **Nameless devices show a vendor, else their MAC** (not a generic `<hidden>`). The `groupName()` helper
  (`src/cyd/main.cpp`) returns a device's advertised name, or — when it has none — its **OUI vendor**
  (`sigdb::vendorFor()`, the `vendor,` DB rules; shown as `<vendor> AA:BB` so same-vendor devices stay
  distinct) for a real globally-administered MAC that isn't a BLE RPA, else its full MAC as text — so
  nameless devices stay individually identifiable everywhere a name is shown (live list, detail screens,
  Explore viewer, the DETS phone stream, and the web app). This is a **CYD-side display fallback**: the
  C5 sends empty names (no protocol involvement). The NDJSON
  log is unchanged — it still omits `name` when blank and carries `mac` separately; readers
  apply the MAC fallback at display time.
- **SD logging (host) — per-session NDJSON files, ONE own stream (fw 0.46.0).** Every scan (on-screen or headless) logs to
  `g_fg` (a `LogStream`): `/logs/sess-NNNNN.jsonl`, renamed `/logs/YYYYMMDD-HHMMSS.jsonl` on time sync (from fw 0.48.0 a file
  that ended before its rename ran is renamed at the next sync check too). `g_bg` is never opened; old `bg-` files from
  before 0.46 stay readable/exportable. A leader also writes `/logs/fleet-*.jsonl` (members' forwarded lines, `g_fleetLog`).
  The meta line carries `"start":"boot|user|auto"`; a scan started after a stop begins a new file (and a leader's fleet
  file); STATUS part 3 = `sfid;sst[;ffid];gatt`; live-POST session = `<sid>-<file_id>`. The log is **NDJSON** (one JSON
  object per line, `logNewDetections` in `host_log.cpp`). **fw 0.47 (GATT identification, docs/gatt-identify.md):** the C5
  briefly reads Device Name / Appearance / Device Information of nearby connectable public/static BLE devices (read only,
  Security Manager compiled out, denylist, rare per device; only the unit whose plan includes BLE reads) and the host logs
  one `{"evt":"devinfo","mac","at","rssi","rd",name,app,mfr,model,fw,hw[,nw][,auth][,re,age]}` line per device per file;
  rows carry `"nc":1` when the name came from the C5's advert-name cache; DETS v11 appends `nsrc` (g/c); CMD `C:<0|1>`.
  **One scan = one file, and logging never stops:** the stream's dedup table
  (`MAX_SEEN`=400, `SeenKey` with `lastSeen`/`lastLogged`) is an **LRU** — when full, the
  least-recently-*seen* device is evicted (and simply logged again if it returns), so a dense drive
  never fills it. (Before 2026-10-22 a full set *skipped* new MACs and rotated to a new file at most
  every 5 min — data gaps + a 13-file drive; both removed.) A device is appended on first sight and
  **re-logged every `RELOG_MS` (5 min)** while still/again in range (fresh position + RSSI), so a
  file can hold several rows per MAC (web Explore collapses them to one device with a sighting trail;
  scan-analyzer takes many rows per MAC). The file changes on a boot, a Start after a Stop, or "New Session".
  `LogStream.uniqCount` (devices first-logged this session; STATUS `uniq`, CYD `U:`) and `rowCount`
  replace the old `seenCount` readouts. One object per row; optional keys omitted when blank:
  `{"epoch":…,"ms":…,"lat":…,"lon":…,"src":"…","mac":"…","bssid":"…","rssi":…,"ch":…,"ie":"…","cid":"…","uuid":"…","pan":"…","name":"…","score":…,"tier":"…","sig":"…","wl":0|1,"flags":"…"}`.
  `src` is `2.4`/`5G`/`BLE`/`PRB`/`154`; `ie` the 8-hex IE fingerprint; `cid`/`uuid`/`pan` the BLE
  company ID / service UUID / 802.15.4 PAN; `name` JSON-escaped; `wl` 1 when whitelisted; **`flags`**
  is a `+`-joined list of behavioral-detector hits (`ibeacon`/`findmy`/`pwnagotchi`/`eviltwin`/`droneid`,
  plus the non-threat **`data`** = a `PRB` client heard in an associated DATA frame and **`dl`** = such a
  client heard only downlink, so its `rssi` is the AP's; omitted when none). **`bssid`** (v11, `PRB` rows
  with `data` only) = the AP that client talks to, from `Detection.bssid[]` (`FLAG_WIFI_DATA_CLIENT`/
  `_UPLINK`, bits 8/9; not notable: no tier floor, but carried in DETS `flags` + live-POST). Schema
  agreed with scan-analyzer 2026-10-23. Behavioral **EVENTS** are their own line shape with an `"evt"` discriminator,
  rate-limited to ~once/30 s per type: `{"epoch":…,"ms":…,"lat":…,"lon":…,"evt":"deauth","count":N[,"total":…,"bcast":…,"from":"…","to":"…","bssid":"…","from_n":…,"ch":…,"reason":…,"kind":"deauth|disassoc","rssi":…,"others":[{"mac":"…","frames":N},…]]}`
  (`count` = 1 s peak; the optional keys, fw 0.30.0, describe the burst: `from` the busiest sender, `from_n` its frames, `total` all frames; addresses are as received and can be forged)
  and `{…,"evt":"eviltwin","count":N[,"macs":"aa:bb:…,cc:dd:…","enc":"wep,wpa","rssis":"-84,-86","ssid":"…","alert":0]}`
  (fw 0.43.0: `enc` = each BSSID's class in `macs` order, `open`/`wep`/`wpa`, `/`-joined if several, `?` from an older C5;
  `rssis` the same order, both dropped rather than the line if it would pass `LOG_LINE`; `alert:0` only when the quiet
  filter held that SSID's alert back; ONE line per flagged SSID (up to 4), a bare line when no flagged row reached the host) (eviltwin also names the
  suspect SSID + its BSSIDs — up to 8, comma-joined — from the live detections carrying
  `FLAG_WIFI_EVILTWIN`, so the web Map's event-pin popup lists them and each BSSID opens that device's
  detail; deauth names its sender from fw 0.30.0, see above). **Remote-ID** gets its own `"evt":"rid"` line (rate-limited
  ~once/30 s per emitter MAC, Remote-ID increment 3):
  `{"epoch":…,"ms":…,"lat":…,"lon":…,"evt":"rid","mac":"…","uas":"…","dlat":…,"dlon":…,"h":…,"alt":…,"spd":…,"hdg":…,"olat":…,"olon":…,"oid":"…"}`
  — `lat`/`lon` = the scanner's own position fix (phone GPS preferred, onboard C5 NEO-6M as fallback);
  `dlat`/`dlon` the drone position, `olat`/`olon` the
  operator position (deg), `h`/`alt` height/geo-alt (m), `spd` m/s, `hdg` deg, `uas`/`oid` the UAS ID /
  operator ID (JSON-escaped); unknown fields omitted. `epoch` is LOCAL time once synced (0 before); `lat`/`lon`
  once GPS is sent; **`fix_age`** (fw 0.13.0, every line that carries `lat`/`lon`, right after `lon`) = seconds
  since that position was current, present ONLY when it is a HELD last-known fix (no live phone or onboard GPS)
  or, from fw 0.14.0, when the fix in use is > 10 s old (a phone between sparse updates) —
  absent = live; `score`/`tier`/`sig` from the signature DB (tier also floored by any flag hit).
  **Follower** events: each device at follow tier 2 (FOLLOWING) gets an `"evt":"follow"` line, rate-limited
  ~once/30 s per MAC (`logFollowEvents`): `{"epoch":…,"ms":…,"lat":…,"lon":…,"evt":"follow","mac":"AA:BB:…","score":N,"ftier":2,"name":"…","src":"…","flags":"…"}`
  — `lat`/`lon` the scanner's own fix; `score` the 0..100 follow score; `name` (JSON-escaped), `src` (the
  strongest member's source tag, as in detection rows) and `flags` (the same `+`-joined detector list —
  tells a Find-My iPhone from a car device) are omitted when blank. The web Map pins it (magenta `F`).
  The follower + deauth/evil-twin alerts also show on the **HOME** screens: a CYD band at y=120 on HOME
  (tappable → follow drill-down) and the web banners, which live under the app bar so every page shows them.
  **Departure (presence) lines — `"evt":"lastseen"`** (fw 0.11.0, schema owner-approved with scan-analyzer
  2026-10-22): one per device presence period, for ALL device types, written when a present LRU entry has
  not been refreshed for `DEPART_MS` (60 s), when it is evicted from the LRU, and for every present entry
  on New Session (`beginSessionNamed` flush; a reboot loses them — accepted):
  `{"epoch":…,"ms":…,"lat":…,"lon":…,"evt":"lastseen","src":"…","mac":"…","pan":"…","first_ms":…,"last_ms":…,"rssi_max":N}`
  — `epoch`/`ms` = write time; `first_ms`/`last_ms` = first/last heard on the SAME boot clock (reader:
  `epoch − (ms − x)/1000`; `last_ms` may run up to the C5's 30 s TTL late); `rssi_max` the period's
  strongest RSSI; `pan` only for 802.15.4 short addresses. A returning device starts a new period.
  **File log only** (not DETS / live-POST). The web Map skips it (not a pin); joins/exports keep it.
  The `SeenKey` table (24 B × `MAX_SEEN`) is **heap-allocated** in `beginSessionNamed` (it doesn't fit the CYD's static DRAM).
  **Time backfill — `{"epoch":…,"ms":…,"evt":"timesync"}` anchor.** Rows logged before the phone syncs
  the clock carry `epoch:0` (only `ms`, ms-since-boot, is meaningful). When the phone sets the time,
  `renameStreamOnSync` appends ONE `timesync` anchor line (the sync epoch + its `ms`) to any stream that
  already holds pre-sync rows, then renames the file. The stored pre-sync rows are NOT rewritten (stays
  append-only); instead **readers backfill** their real time from the anchor: `epoch = sync.epoch +
  (row.ms − sync.ms)/1000` (same formula `phone::epochNow()` uses; one-boot-valid). The web app's
  `parse.js` does this in `parseScanNdjson`/`parseScanEvents` (`backfillEpoch`), so Explore/Map show
  real clock times for boot-scan rows. GPS can't be backfilled (no position existed pre-connection).
  **Why NDJSON:** append-only (a torn write loses only the trailing line), self-describing (schema
  grows without breaking old parsers), JSON escaping kills the comma/formula-injection bug class.
  Old `.csv` sessions still list/read (readers branch by extension; no timesync backfill for legacy CSV).
  **Scan provenance — `{"evt":"meta","scanner_id":…,"fw":…,"db_gen":…}` anchor.** `writeSessionMeta()`
  writes ONE `meta` line as the **first line of every file** (own + fleet, in `ensureLogFile()`, before
  the first detection row — same slot as the timesync anchor) so a scan's origin travels with the file
  no matter who uploads it. `scanner_id` = `scannerIdHex()` (the 48-bit factory eFuse MAC as 12
  lowercase hex, stable across reflashes, OPAQUE — the base MAC, won't equal any row `mac`); `fw` =
  `FW_VERSION`; `db_gen` = the sig-DB `DB_GEN`. `scanner_name` is omitted for v1 (no per-unit label yet).
  Readers skip it by its `evt` (like timesync). Consumed by the scan-analyzer companion server (tags
  each session distinct from the uploader's device id); the web app also prepends the same record,
  learned from STATUS `sid`/`fw`/`dbgen`, to each live-POST batch. First-party (owner's own device).
- **Log retention — 512 MB cap with auto-rotation.** `enforceLogCap()` keeps total `/logs/` size
  under `LOG_CAP_BYTES` (512 MB) by deleting the **oldest** files (by FS timestamp), never the live
  own/fleet/Explore-held/currently-streaming file. Runs at boot, on each session rotation, and on a
  ~10 min loop timer (suppressed during downloads). From fw 0.47.4 only boot always scans: the rotation + timer checks skip
  the full folder scan (it opens every file: ~11 ms each, ~3.5 s stall on a ~150-file card) while the last total + 16 KB/s
  growth + 48 MB stays under the cap; each real scan prints `[CYD] log cap: N file(s), M MB, scan T ms`.
- **Log download + time-filtered export.** (Web 20261126e: one-shot downloads show progress in the toast: the collecting time from the scanner's 5 s `WAIT` notifies, then bytes / % / time left for files > 64 KB; an all-logs export waits up to 10 min for data while connected (`fileIdleMs`), a lost link cancels at once; `ble/download.js`.) Download (BLE + Wi-Fi) serves the **current** stream
  (`webshare::setLogPath`, kept in sync with the active screen). A **time-filtered export** streams
  only matching lines, filtered **on the CYD** (two-pass, never the whole 512 MB file): BLE CMD
  `T:<mode>[:min][:path]` and HTTP `/dlf?f=&mode=&arg=` — mode `0` = since boot (whole file), `1` =
  past 24 h, `2` = custom minutes. Before the phone syncs time it falls back to `ms`-since-boot.
  **All-logs range export** (the web app's time-range download): path **`*`** (`T:<mode>[:min]:*`) /
  `/dlf?f=all` — `logfilter::MultiExport` collects the window from **every** `/logs/*.jsonl` (own, old bg-, fleet,
  New Session, earlier boots) into ONE NDJSON stream: files picked by their tail epoch (cheap 1 KB
  head/tail reads; fw 0.48.0: `/logs` is first listed by name only, and a dated file whose stream (own / bg- / fleet-) has
  a newer dated file named > 27 h (any tz step) before the cutoff is skipped without opening it, `MultiExport::nameSkip()`), each file's pre-sync `epoch:0` rows **rewritten** with the epoch backfilled from
  that file's own timesync anchor (a live file with no anchor uses the current clock; undatable rows
  from old never-synced files are dropped; "this boot" = the live own/fleet files plus up to 16 earlier
  ones ended by New Session / Stop (`thisBootFiles()`), and `renameSessionOnSync` also appends a
  timesync anchor to those if they ended pre-sync; tail epochs only count complete numbers so a torn
  last line can't misdate a file; a short send pass is newline-padded to the SIZE= header), per-file meta/timesync lines dropped and ONE fresh meta
  line written first, files oldest-first (cap 64, newest kept). Mode 0 = since this boot (epoch ≥
  now − uptime). With no clock at all only this boot's live files are exported (ms cutoff).
  The **session list** (`Q` → `SESS=`) lines are `path\tsize\tflag\tfirstEpoch\tlastEpoch\tfileId` (the
  file's dated span, 0 = unknown, `MultiExport::fileSpan`) so the phone can group parts into scans; **`fileId`**
  (fw 0.26.0) = line 1's meta `file_id` (8 hex, `readFileId()`), empty for older files; older web apps ignore it.
  Filtering lives in `src/host_common/logfilter.h`. fw 0.47.8: a non-live fleet file is skipped when the next dated fleet file (`fleet-YYYYMMDD-HHMMSS`) began > 10 min before the cutoff (`pruneFleet()`; a since-boot export on SOPAFE went 456 s -> 26 s).
- SD is on its own HSPI bus (display=VSPI, link=UART1), so no bus contention. Touch is
  NOT used in the scanner build — it shares HSPI with the SD card, so an on-screen touch
  UI would need a software-SPI touch driver first. The physical BOOT button drives a
  simple on-device **main menu** instead (tap = next item, hold = select).

### Signature matching (Phase 1 — implemented)

- **`src/cyd/sigdb.*`** loads `/signatures.csv` from SD into bounded RAM (caps **96 OUI** + 64 name
  rules) and scores each detection. Weights sum across layers (OUI + device-name), best-per-layer,
  mapped to **suspect / likely / confirmed** tiers (thresholds in the CSV). Shared vendor OUIs
  (Espressif/Qualcomm) carry LOW weight so they only escalate when combined with an SSID/BLE-name hit
  — this is what suppresses false positives. The roster ships a large device taxonomy ported (as
  data, GPL-3.0, attributed in [docs/references.md](docs/references.md)) from SquachWatch-CYD: Axon,
  ALPR, cameras (Ring/Verkada/Axis/Hikvision/Wyze/Nest/Reolink/SimpliSafe/…), Tile/Samsung/Google
  trackers, Meta/Snap camera glasses, Flipper/Pineapple, OpenDroneID, etc. (Nest/Reolink/SimpliSafe
  OUIs + the Arlo/Blink reweight were added 2026-10-10 straight from the IEEE MA-L registry.)
- **Behavioral-flag tiers.** The C5's `DetFlags` (iBeacon/FindMy/Pwnagotchi/EvilTwin/ODID) raise a
  detection's **tier floor** on the CYD (`computeScores`): Find-My/Drone-RID → suspect,
  Pwnagotchi/Evil-twin → likely, iBeacon → label only. Deauth-flood + evil-twin also surface as
  live **alerts** (red banner + LED) and `evt` log lines. **Deauth alert filter (fw 0.42.0, `updateEvents()`):** every
  burst ≥ `DEAUTH_ALERT` (20/s) is still logged, but one shaped like a router dropping its own client (one sender, no
  broadcast, sender = the BSSID it names, `count == total`; from fw 0.47.9 also the mirror, a client leaving its own AP: target = the BSSID) raises no alert unless the same sender is still at it
  `DEAUTH_SUSTAIN_MS` (20 s) later; `deauthAlertRate()` feeds STATUS `deauth=` + fleet `MStat.deauth`, so the web
  banner / notification follow without a web change. First real burst (2026-11-22 drive): 21 reason-7 frames from a
  NETGEAR AP to one client.
  **Evil-twin quiet filter (fw 0.43.0, `classifyEvilTwins()` in host_core.cpp):** the C5 tags every AP row with its
  encryption class in reserved flag bits 10-12 (`FLAG_WIFI_ENC_OPEN/_WEP/_SEC`, no link bump; none = older C5). An SSID
  whose flagged BSSIDs are ALL <= `EVIL_WEAK_RSSI` (-80), globally administered, unmatched by any sigdb OUI rule, and from
  >= 2 OUIs with no OUI at two classes is logged (`"alert":0`) but raises no alert and floors at Suspect, not Likely;
  `evilAlertCount()` (= the C5's count minus only the SSIDs shown quiet) feeds STATUS `evil=`, fleet `MStat.evil` and
  the banner. Quiet rows still count on the Deauth tile / DETS `cat` (a web notification rule on that category still fires). First real alert (2026-11-23 drive, also
  2026-10-22 at the same spot): an old Actiontec Fios router + an eero sharing one SSID.
- The DB **self-seeds** to the card on first boot and is editable on the card or
  reloadable from the phone (no reflash). Missing/corrupt → compiled-in fallback (`db=fb`).
- **Flock community prefixes (fw 0.45.0, DB_GEN 6):** module makers' OUIs at weight 20 (below suspect); `FLOCK_WILDCARD_BONUS` +25 only for a
  `Flock (…)`-labelled client that sends wildcard probes and no data frames. A Flock label below suspect has no category.
- Rules: `oui,<PREFIX>,<weight>,<srcmask>,<label>`, `exact|prefix|contains,<pattern>,…`,
  `ie,<8-hex-fingerprint>,…` (Phase 2 — matches the C5's 802.11 IE hash),
  `bleuuid,<uuid>,…` (Phase 3 — matches a BLE service UUID, 16-bit or full 128-bit; matched
  against the primary `svc[]` AND the extra 16-bit UUIDs the active scan captures in
  `Detection.svc16[]`, protocol v7, so a signature UUID is caught even when not advertised first;
  the Flock GATT UUID is seeded), and `blecid,<hex>,…` (Phase 3 — matches a BLE
  manufacturer company ID); `thresholds,<suspect>,<likely>,<confirmed>`; and
  `vendor,<PREFIX>,<label>` (**display-only** OUI→vendor name used by `groupName()` as a fallback for
  nameless devices — no weight/srcmask, never scored; the `label` may contain commas). `srcmask`:
  W/B/4/A (a probe-request detection also matches W/A rules). Weights sum across the
  OUI + name + IE + BLE-UUID + company-ID layers (`vendor,` excluded). No on-device regex.
- Design + roadmap (Phases 2–6): [docs/signature-matching.md](docs/signature-matching.md).

### Display / UI (portrait)

- **Display timeout (fw 0.40.0):** after no input the backlight dims (30 s) then goes off (2 min) by default (Settings → **Display...** = brightness / mode / dim after / off after; web `V:`). Only the backlight changes: scanning, logging and repaints continue. `serviceDisplayTimeout()` runs right after `buttonEvent()`: while dark it clears the BOOT event and `Touch::setSuppressed()` makes every handler see no touch; touch or BOOT wakes (locked: BOOT or a double tap anywhere, lock stays on) and the waking press is swallowed until released. While locked, touches do not restart the idle clock (bag pressure).
- Rotation `0` (portrait 240×320). Top **status bar**: local time (left; **cyan when the onboard GPS
  is keeping time**, white when phone-synced), then a right-hand icon cluster — a **GPS location-pin
  glyph** (with a small **phone** or **chip** badge showing the fix source; **tap it for a GPS modal**
  of source + lat/lon + sats), a **battery** glyph, the **touch-lock padlock**, the **phone connection
  icon** (Bluetooth / Wi-Fi / circle-slash), and the **CYD↔C5 link dot** (solid green = up, red =
  down). Below it: SD/db line, per-band counts (2.4 / 5G / BLE / PRB / unique), a threats line, then
  detection rows sorted threat-tier-first then RSSI (tier colors: suspect=yellow, likely=orange,
  confirmed=red). The HOME menu title is the magenta **COINTEL-FLO** wordmark, and a **boot splash**
  shows the logo (`src/cyd/logo.h`, baked from `resources/logo/`). The selected-item/button accent is
  the logo magenta `#AA00AA` (`UI_ACCENT`).
- **Input: BOOT button + a touch overlay.** A short **tap** moves the highlight / selects a
  touched item; a long **hold** selects / returns toward the menu. A **bag-safe touch lock** rides in
  the status bar: a small padlock glyph (yellow=locked, grey=unlocked) that **2 quick taps toggle**
  (`serviceTouchLock()` in `main.cpp`, gated right after `buttonEvent()`; `LOCK_TAPS`/
  `LOCK_TAP_WINDOW_MS` tune the gesture); while locked, **all input (touch + BOOT) is swallowed**
  except that same 2-tap gesture, so a bagged device can't navigate
  itself — the background/live scan keeps running + logging throughout (discrete taps, not a hold, so
  bag pressure can't false-toggle). The HOME screen has **one list
  button, Scan**, plus two **title-bar icon buttons** on the `HOME` line: a **cog (Settings)** upper-
  left and a **phone (Phone Link)** upper-right — the phone icon is **grey when no phone is on the GATT
  link, green when connected**, and tapping it opens the full-screen web-app QR (`< BACK` top bar).
  Both icons stay in the BOOT nav (order: Scan → cog → phone → threat tiles) so Settings/touch-cal is
  never touch-only. The HOME screen also shows a **background-scan threat readout** at the bottom: the
  fixed **category taxonomy** as `NAME:n` tiles (Flock/Axon/ALPR/Cam/Ring/Raven/Glass/Tracker/
  Drone/Deauth/Flipper/Skim — **12 tiles, 4 rows; the `Other` catch-all is NOT tiled**), always shown
  (dim grey at 0; when >0 each tile is **coloured by its category hue** — the `kCatColor[]` RGB565
  palette approximating the web app's `CAT_COL`, so the readout matches the phone — plus a
  **tier-coloured threat-score badge** on the right showing the sigdb score, or the tier level 1-3 when
  the DB gave no score, so severity survives the category-hue switch; refreshed on the 2 s idle
  cadence). **Tapping a tile**
  (or BOOT-selecting it) opens that category's **device list** (`SCR_MENUCAT`, with a one-line "what
  signatures match" blurb) → a device → **detail** (`SCR_MENUCATDETAIL`, the scanner detail reused via
  `buildDeviceDetail`/`showDeviceDetail`). Categories are derived on the CYD (`categoryOf()` —
  behavioral flags first, then sigdb label → `g_category[]`; `groupCategory()`/`countCategories()` per
  device). **`Tracker` is follow-gated:** a tracker (Find-My flag or Tile/SmartTag label) only resolves
  to `CAT_TRACKER` while it is actually **FOLLOWING** (`isFollowing()`, ftier 2 ≥ `FOLLOW_SPAN_M`);
  otherwise it drops to `CAT_NONE` so ubiquitous idle AirTags/Tiles don't flood the readout. Since
  `groupCategory()` is the single source for the HOME count, the drill-down, and the DETS `cat` field,
  the phone/web breakdown mirrors this automatically. (A non-following tracker still keeps its Find-My
  Suspect tier floor on the live list — only the category tile is gated.) The live scan
  screen shows a **red deauth/evil-twin alert banner** (+ LED) when a flood or evil-twin AP is
  detected, alongside the follow-me banner.
  **Follow false-positive guard (`computeFollowScores`):** a **benign BLE Resolvable Private Address**
  — `macIsBleRpa(mac)` = MAC MSB top two bits `0b01`, the privacy-rotating address phones/watches
  advertise — with **no sigdb tier and no notable flag** never escalates to FOLLOWING (caps at
  PERSISTENT), so your own/companion phone stops tripping the follower alert/LED/`CAT_TRACKER`/STATUS
  `fol`. A planted Find-My/tracker device is exempt (it carries a flag/tier). CYD-only, no protocol
  bump. Proper long-term fix for signature-less RPA trackers is IRK/bonding (backlogged).
  **Scan** opens a **Scan menu** (`SCR_SCANMENU`: Start Scan / Explore Scan / Scan Settings) —
  the scan-flow redesign; the live scanner, the SD-log Explore Viewer (pick/filter/sort/detail; indexes one entry per device — newest row, strongest RSSI — up to 512 devices),
  per-band Scan Settings, the Phase-5 follow-me drill-down, and the whitelist manager are all
  screens in the `main.cpp` state machine. App screens use a full-width `< BACK` bar; menus keep
  the menu style. Scanning can also be started/stopped from the web app (CMD `G`/`X`).

### Phone link + web app (Web Bluetooth) — working

- **CYD BLE GATT peripheral** (`src/cyd/phone.*`, NimBLE) advertises as `CFLO` (the same on every unit from fw 0.33.0),
  service `9a1e0000-…` with characteristics (the web app filters by **service UUID**, not name, so the
  advert name is cosmetic):
  - `…0001` TIME (write) — `"utcEpoch;tzOffsetMinutes"` (bare epoch also accepted)
  - `…0002` GPS (write) — `"lat,lon"`
  - `…0003` CMD (write) — `"1"/"0"` Wi-Fi download · `"R"` reload DB · `"L"` BLE download
    current session · `"G"/"X"` start/stop scan · `"N"` new log session (rotates the own file, + a leader's fleet file when the own file changed; the web app toasts the new name) · `"Q"` list sessions · `"F:<path>"` download
    any file (fw 0.18.0: any `files::safePath` path, was `/logs/` only) · **`"F:<path>@<offset>:<file_id>:<crc>"`** tail
    download (fw 0.26.0, `transferTail`; `<crc>` = 8 lowercase hex CRC-32 (IEEE) of the up-to-64 bytes before `<offset>`,
    `00000000` at offset 0, so a file replaced under the same line 1 is refused): the device checks line 1's `file_id` and
    the prefix CRC and streams only bytes `[offset,size)` behind a `TAIL=<n>@<offset>` header (n may be 0), or refuses with
    `TAILERR=path|id|off` (unsafe/missing path / different or missing file_id or CRC / offset past the end); a request that
    does not parse (the old 3-field form) gets `SIZE=0`; the phone then fetches the whole file; no padding on a short send · `"D:<path>"` delete a session file (restricted to
    `/logs/`; refuses the live session) · **`"Z<seq>:<op>:<arg>"` + `"U<seq byte><bytes>"`** = the **SD file
    explorer** (fw 0.18.0, `src/host_common/host_files.*`; op `l` list, paged ~4 KB / `m` mkdir / `r` rename
    `from\tto` / `d` delete file or empty folder / `u` upload `<size>:<path>` / `a` abort; each answered with ONE
    `FS=<n>:<seq>` LOGDATA payload `OK…`/`DONE…`/`ERR\t<why>`; uploads stage to `<path>.upl` then swap via
    `.bak`, 8 MB cap; all guards case-insensitive — FAT aliases `/LOGS`, `/logs.` — and the live/held/streaming/
    uploading files plus `/` and `/logs` can't be deleted, renamed or overwritten; `/logs/` names ≤ 47 chars for
    the 48-B log-code buffers. Web: Data page "SD card files" → `features/files.js`, its own FS= listener)
    · `"B:<0-100>"` set brightness · `"I:<0-100>"` status-LED brightness (fw 0.17.0, mini RGB; NVS `cydui/ledbri`, default 5) · **`"V:<mode>:<dimS>:<offS>"`** CYD display timeout (fw 0.40.0; mode 0 always on / 1 dim only / 2 dim then off, 0 s = never; NVS `cydui/dmode`,`dimS`,`offS`; web Settings → Device(s) "Display timeout", `features/displaytimeout.js`: presets + "Custom…" 5 s–120 min) · `"K1"/"K0"` lock / unlock the CYD
    display (the bag-safe touch lock, also toggled on-device by the 2-tap padlock) ·
    `"T:<mode>[:min][:path]"` **time-filtered export** (mode 0 = since boot, 1 = past 24 h,
    2 = custom minutes; optional `/logs/` path, or `*` = every log file joined; filtered on-device) · `"W…"` whitelist · `"E…"`
    whitelist-remove · **`"P:<t><g>"`** time / GPS source preference (fw 0.15.0; each digit 0 prefer phone /
    1 prefer device / 2 device only; NVS `cydui/tpref`,`gpref`; web Settings "Time & location sources")
  - `…0004` STATUS (read/notify) — `key=val;…`, sent as **two notifications** per push (a notify is capped at MTU−3 ≈ 252 B and the one-line form outgrew it, cutting `name=` + the AP creds): part 1 = the live counts/state, part 2 = `dl;gav;tav;tpref;gpref;led;sid;fw;dbgen;name[;dto];pos;pfa[;apssid;appsk;apurl;apsta]` (**`apsta`** = phones joined to the download SoftAP, drives the web Wi-Fi stepper); the web app merges keys across notifications (`dl` and the AP creds stay together; part 1's worst case is already ~252 B, so new keys go in part 2; **`led`** fw 0.17.0 = status-LED brightness %, −1 = no dimmable LED → web card hidden; **`dto`** fw 0.40.0 = display timeout `mode,dimS,offS`, CYD only → absent hides the web card). Keys:
    `link,w24,w5,ble,prb,z,uniq,time,gps,dl,susp,lk,conf,db,scan,bri,src,wl,muted,fol,sess,deauth,evil,rid,bg,lock,bat,gpssrc,sats,tsrc,gav,tav,tpref,gpref,led,pos,pfa,sid,fw,dbgen`
    (**`gav`/`tav`** fw 0.14.0 = AVAILABLE position / clock sources, bit0 phone, bit1 device. Device GPS = a live
    onboard fix; device clock (0.15.0) = the onboard GPS is supplying time right now OR the RTC holds a valid
    time — i.e. "an on-device fallback is ready"; a disabled (device-only) phone reads unavailable. The web app
    bar draws them as two stacked dots right of the location / clock icon — blue phone on top, purple device
    below, grey when unavailable — and tints the icon with the source in use (`gpssrc`/`tsrc`; orange GPS
    icon = held; `renderSourceIcons()` in `js/ble/status.js`). **`tpref`/`gpref`** (0.15.0) = the source
    preference; the web Settings selects stay disabled until they arrive. **`pos`/`pfa`** (0.16.0) = the
    position the scanner is stamping on its log right now (`lat,lon`, empty with no fix) + the `fix_age` the
    log would carry (−1 = live); always sent so a merged stale `pfa` can't stick. The web app stamps
    **live-POST rows** (`features/remote.js`, adds `fix_age` when ≥ 0 — contract addition agreed with
    scan-analyzer 2026-10-24) and the device-modal **sighting trail** (live fixes only) with it via
    `scannerFix()` in `js/gps.js` — NOT the phone's last fix, which froze ~10.7 min of live rows on the
    2026-10-24 drive after screen-off. Older firmware: phone fix only while < 10 s old.)
    (`prb` = probe count, `z` = 802.15.4 count, `scan` = 1 while scanning, `bri` = backlight %,
    `src` = scan-source mask, `wl` = whitelist rule count, `muted` = devices muted now,
    **`fol` = devices currently flagged as FOLLOWING** (drives the web follower banner),
    `sess` = current session name, **`deauth`** = recent observed deauth/disassoc rate,
    **`evil`** = evil-twin SSID count, **`rid`** = Remote-ID emitters seen, **`bg`** = background
    scan on/off, **`lock`** = display/touch lock state 0/1, **`bat`** = battery % (−1 = no cell / on
    USB), **`gpssrc`** = active position source 0 none/1 phone/2 onboard/3 held last-known, **`sats`** = onboard-GPS
    satellites in use, **`tsrc`** = active time source 0 none/1 phone/2 onboard GPS (v10; `time` = 1
    when EITHER source has the clock); `gps` = 1 when EITHER phone or onboard has a LIVE fix (0 while held);
    **`sid`** = stable scanner id (eFuse base MAC, 12 hex lc — opaque), **`fw`** = firmware version
    string, **`dbgen`** = sig-DB generation — the **scan-provenance** fields the web app prepends as a
    `{"evt":"meta",…}` record on each live-POST batch; file uploads carry the same meta as line 1 of
    the NDJSON)
  - `…0005` LOGDATA (notify) — BLE log stream (`SIZE=<n>` header then raw chunks)
  - `…0006` DETS (notify) — **live detection list** mirroring the CYD screen, pushed each
    scan cycle. **v6 format:** a `D:<seq>:<count>` header then `<count>` tab-separated rows
    `seq\ttier\tmac\trssi\tie\tname\tsrcs\tftier\tfscore\tmuted\tflags\tcat` (top-of-list first, capped
    at 12). `name` is the advertised name, or the device's **MAC as text** when it has none (so
    nameless devices stay distinguishable — see `groupName()`). `ftier` = follow tier (0 none /
    1 PERSISTENT / 2 FOLLOWING), `fscore` = 0..100 follow
    score, `muted` = 1 when whitelisted, **`flags`** = decimal OR of the device's `DetFlags` bits
    (iBeacon/FindMy/Pwnagotchi/EvilTwin/ODID) for the web badges, **`cat`** = threat-category id
    (matches the CYD `Category` enum) driving the web category breakdown. **v6 appends a Remote-ID
    sub-block** after the detection rows, ONLY when ≥1 RID is held: a `R:<ridCount>` header then one
    row per emitter `mac\tuas\tdlat\tdlon\tolat\tolon\th\talt\tspd\thdg\toid` (drone + operator
    lat/lon decimal deg, height/geo-alt m, speed m/s, heading deg, UAS ID / operator ID; unknown
    fields empty) — the web app plots the drone + operator on the device-modal map and the Map page.
    Fields/blocks were appended across versions (follow in v3, `flags` in v4, `cat` in v5, the RID
    block in v6, the company label in v7, and **v8 (fw 0.19.0)** `cid` raw 4-hex / `uuid` primary service UUID,
    4-hex when Bluetooth-base 16-bit else 32-hex / `sig` label — which the web app forwards on live-POST rows,
    along with `ie`, dropping MAC-text / `"<vendor> AA:BB"` fallback names; contract "Live-POST v-next",
    approved 2026-10-29); older parsers read the fixed detection fields / `count` rows and ignore the extras,
    and the web parser skips any unrecognized line. The web app renders the rows as the Scanner page's
    **tall, tappable live list** (tier-colored, follow + flag markers; tap a row → device modal) + the
    threat strip/breakdown. (DETS versioning is the CYD→phone stream's own; it is NOT the CYD↔C5 link
    `PROTOCOL_VERSION`.)
  - `…0007` AUTH (read/write, **Phase A of SEC-H3, fw 0.18.0; design `docs/ble-auth.md`**) — per-connection HMAC
    challenge-response with a per-device random 128-bit key (NVS `cydscan`/`blekey` + `blekeygen`; `src/host_common/devkey.*`).
    Read (v2, fw 0.33.0) = `v=2;fw=;sec=;st=<0|1|2>[;sid=;name=;kg=][;n=<32hex>;kt=<16hex>][;f=][;wait=][;dp=<64hex>][;enc=]`: `sid/name/kg`
    only at st=1 on an encrypted link; before that the app finds its key by the tag `kt` = HMAC(key,"CFLO-KID-1|"+n)[0..8) (v1 still accepted)
    (`st` 0 locked + nonce `n`, 1 authenticated (+`dp`), 2 rate-limited (`wait`)); write `H:<cn 32hex>:<mac 64hex>`
    (exactly 99 B) with `mac = HMAC-SHA256(key, "CFLO-AUTH-1|sid|n|cn")` and the device proof
    `dp = HMAC-SHA256(key, "CFLO-DEV-1|sid|n|cn")` (lowercase hex; the app checks `dp` before sending TIME/GPS). Limits: 30 s
    to authenticate, 3 bad tries/connection → kick, 6 fails in 10 min → 60 s lockout doubling to 16 min. **Gate:** TIME/GPS/CMD
    writes are ignored until authed; STATUS (attribute holds only `auth=0`) / LOGDATA / DETS are notified ONLY to the authed
    connection handle (explicit-buffer notify); `phone::authed()` (not `connected()`, which stays for UI) gates the
    transfers, DETS push and phone-GPS freshness; disconnect clears queued transfer requests; kicks/timeouts run from
    `phone::service()` in loop, never in a callback. A STATUS push follows auth and the authed STATUS subscribe. Phase B/C
    (LESC bonding after HMAC, `PHONE_BLE_SEC` 1/2) are BUILT (fw 0.28.0) and passed hardware test T10; the default is 2 from fw 0.29.0: a phone pairs once per scanner, then the gate needs an HMAC made over the encrypted link
    (design + as-built: `docs/ble-auth.md`; bench envs `xiao_s3_rgb_sec1/_sec2`, `cyd_sec2`; web `js/ble/linkenc.js`; serial `bonds`). **Key delivery/rekey:** CYD Settings →
    **Phone key** (`SCR_PHONEKEY`: QR of `devkey::pairUrl()` = web app `#devkey=<32hex>&sid=<12hex>&kg=<gen>`, name +
    `gen N`, key as 4×4 hex text, NEW KEY… → `SCR_REKEYCONFIRM` → `phone::rekeyAndKick()`); screenless minis use the USB
    serial console (`src/host_common/host_serial.*`): `help`, `key` (name/sid/gen/key/link — never printed unprompted),
    `rekey` then `rekey confirm` within 15 s. CYD BLE icon: grey connected-unauthed, blue authed; HOME phone icon green
    only when authed. **Audit:** every phone-made change to card files / whitelist / DB, and each rekey, writes
    `{"epoch","ms","lat","lon","evt":"phonecfg","op":"upload|delete|rename|mkdir|wladd|wlrm|reload|rekey"[,"path","to"]}`
    to the active log stream (`logPhoneCfg()`; readers skip it by `evt`).
  - `…0008` PHDET (write / write-NR, authed only; fw 0.49.0) — the phone's OWN BLE scan (Android app, `features/phonefeed.js`)
    as `[ver=1][seq][hflags][cnt]` + cnt raw `Detection` rows (3 per write); `src/host_common/phone_rows.*` merges them as a
    display-only "seen by" member: DETS via **bit 7** + per-unit `7:<rssi>`, never in the SD log / follow / uniq / fleet
    forwarding (they need bit 0); TTL 20 s; serial `phonerows`. **fw 0.50.0** opt-in CMD `"O:<0|1>"` (NVS `cydui/phble`,
    STATUS part 3 `phb=` 0 off / 1 standby / 2 active; web Settings → Device(s) "Phone scans Bluetooth"): after 30 s of
    foreground frames (hflags 3) the unit's plan drops BLE (solo: all-Wi-Fi plan), back after 15 s without one. Android
    caches a bonded device's GATT list: the shim rediscovers once when a characteristic is missing. Design + as-built (incl. fw 0.51 fleet PhoneBatch / plan): [docs/phone-fleet-member.md](docs/phone-fleet-member.md).
  - **Discovery gotcha (fixed):** NimBLE 2.x has scan response OFF by default, and the
    128-bit service UUID fills the adv packet, so the name overflows. We call
    `enableScanResponse(true)` + set the name in the scan response, and the web app
    filters by **service UUID** (not name). Without this the phone finds nothing.
- **Web app** `webapp/index.html` — hosted at
  **https://negativeaffirmations.github.io/cyd-scanner/webapp/** (GitHub Pages). **Material-styled,
  framework-free, no build step.** The UI is a **sticky bottom navbar** (Material Symbols icons) over
  five in-page views — they're show/hide `.page` sections (toggled by `js/nav.js` `showPage()` via a
  `.visible` class), **not** navigations, so the BLE link stays up when switching. A persistent top
  **app bar** holds the title, the **time / GPS / DB status icons** (small; white when active, gray
  when not), and the **Bluetooth connection icon** (gray `bluetooth_disabled` / yellow searching /
  white connected). The five pages:
    - **Home** — one summary card: the connected **unit name** (STATUS `name=`, moved here from the app
      bar 2026-10-24) over the scan-type counts (4 centered columns; a column grays when its source is off
      in Scan Settings) and a short-label row **PRB · UNIQ · SUSP · LKLY · CONF** (labels never wrap);
      **tap the card → `#countsDlg`** "Scan summary" listing every count spelled out (`features/counts.js`,
      live-refreshed from `ble/status.js`; disabled sources read "off"); and the
      **Threats** readout: the full 12-category taxonomy as color-coded cards (**3/row × 4 rows**,
      matching the CYD HOME tile layout) —
      each card's **outline is its category colour at all times** (per-category palette **`CAT_COL`**
      in `js/config.js`; **reuse it everywhere categories appear**), grey fill at 0, tinted when >0;
      tap a card → that category's device modal. The narrow cards abbreviate two labels
      (`CAT_CARD_LABEL` in `categories.js`: Tracker→TRACK, Flipper→FLIP).
    - **Scanner** — a Material **icon control row** (Start/Stop ● `fiber_manual_record`↔`stop`,
      Filters, New session `note_add`, Explore `find_in_page`, Scan settings); a compact **threat
      strip** (one `CAT_COL` pill per category — tap the row → a breakdown modal of all categories +
      counts, active first); a "Scan" title + mode icon (`radar` live / `description` loaded); then
      the **live detection list** — **tall, full-width, tappable rows that flow with the page scroll**
      (not an inner pane; a jump-to-top button appears bottom-right once scrolled). Tap a row → a
      **device modal** (all info, per-source RSSI; + a GPS mini-map for loaded-log rows) with an **Add
      to whitelist** action (`A:mac,…`; a whitelisted device links to the Whitelist manager). The
      device modal also shows a **map at the bottom** of **where the device was seen**: for a live row
      this is a **sighting trail** computed in the webapp (`features/sightings.js`) — the DETS stream
      carries NO per-detection GPS, so each snapshot logs the **phone's own** current fix for every
      seen MAC (the same wardriving model as the Map page), plotted as a dashed trail (newest marker
      highlighted); it only fills while GPS is active and you move, and is in-memory/cleared on
      disconnect. For a loaded-log (Explore) row it's the single logged fix. The shared map renderer
      (`renderDetailMap` in `features/detail.js`) owns the one Leaflet instance on `#detMap`. The
      **Explore** viewer (pick a past session → filter/sort → same tall rows) also lives here; the
      **Filters** modal narrows the live list by source/threats.
    - **Map** — wardriving map (Leaflet/OSM): a session's GPS'd detections grouped by fix, colored by
      threat tier, filterable by source/threats, with **event pins** for `evt` (deauth/eviltwin/
      droneid) lines — from the current scan, a picked session, or a locally-loaded `.jsonl`/`.csv`
      (offline; the parser sniffs `{` for NDJSON vs legacy CSV). `openMap()` runs Leaflet
      `invalidateSize` on page-show (the div was display:none). Popups go through `popOpts()` (maxHeight = map height − 110, autoPan clear of the zoom control) so a big group popup never hides its close button on a phone. The source/threats/events filters live
      in a **Filters modal** (`#mapFiltDlg`). The toolbar is a Scanner-style `.iconrow` of three
      `.iconbtn`s — **Map current session** (`radar`), **Load file** (`file_open`), **Filters**
      (`filter_alt`) — so it stays one line and the whole page fits without scrolling; `#map` height is
      `calc(100dvh − chrome)`. **`#map` sets `position:relative; z-index:0`** to make its own stacking
      context — otherwise Leaflet's internal panes/controls (z-index up to ~800) paint OVER the fixed
      bottom navbar (z-index 20).
    - **Data** — download / upload current session, Wi-Fi download mode, the live-upload toggle, **time-range export of ALL
      logs** (since boot / 24 h / custom; BLE `T:…:*` or Wi-Fi `/dlf?f=all`), and the **Session logs**
      list: a checkbox **multi-select of scans** (`features/sessions.js` groups same-stream files WITHOUT a file_id whose
      dated spans are ≤ 6 min apart — older firmware split drives into parts; a file with a file_id is always its own scan — labelled "Oct 22, 2:05 PM
      – 3:09 PM · Scan · 13 parts · 914 KB"). Download / time-range / Map act on the selection; parts
      are fetched one at a time (`ble/transfer.js` `bleFetch`, a promise over the LOGDATA stream) and
      joined by `parse.js` `joinLogParts` (per-part timesync backfill; each distinct meta line kept in part order, since parts can span a reflash and readers take the last) into ONE file;
      Upload sends ONE `/api/v1/uploads` body per scan; Delete queues `D:` per file. The Explore picker
      lists the same groups. **Phone-side log cache (webapp 2026-11-01):** every log file fetched over BLE is kept in
      IndexedDB (`data/logcache.js`, store `cflo.logcache`; Blobs; key = STATUS `sid` + the file's `file_id` from line 1,
      else sid + path; 200 MB cap, LRU eviction, quota errors -> no cache). `ble/logfetch.js` `fetchLog()` is the one
      path for Download/Map/Upload/Explore of listed scans and of the current session (`F:/logs/<STATUS sess>.jsonl`
      instead of `L`): a saved copy at least as big as the device's listed size (equal size when no file_id) costs
      no transfer; the whole file always goes to uploads. Session rows show `saved` / `+N KB new` / `partly saved`;
      Data has "Clear saved logs (size)" (`features/cacheui.js`; the phone's own `/phone/` files are kept and evicted last). Filtered (`T:`) exports are never cached.
      **Chunked growth (web 20261129g):** `put(sid, path, blob, {base})` = blob is the saved copy (base bytes) + new bytes ->
      only the new bytes are written as `key#0001…` records beside the first Blob (`meta.chunks`), `getBlob` joins them, the
      33rd append rewrites the whole file; livesync / logfetch tails / phonelog pass the hint (an older logcache ignores it).
      **Live copy (webapp 2026-11-23, `features/livesync.js` + `ble/syncwait.js`; design [docs/phone-analysis.md](docs/phone-analysis.md)
      phase 1, no firmware change):** while connected, the current session file (STATUS `sess`) and a leader's live
      fleet file are kept in that cache by tail requests only (20 s / 1 min / 5 min by size); paths + file_ids come
      from a QUIET `Q` (`state.dl.quiet`: download.js skips populateSessions) asked only on a real change; a whole copy
      only <= 1 MB automatically, else Data page "Copy now" (a running whole copy can't be aborted on the scanner, so
      `syncWait()` waits it out with a toast); > 20 MB not kept live. It yields: `syncWait()` (waiters
      counted, the pass stops at its next request) in rawFetch / bleFetch / downloads / files / fleet; list-answered
      commands (Q, wipe-all, whitelist A / E / Y) go through `claimWrite()` (refuse when busy, claim state.dl, gattWrite).
      Data page switch "Keep a live copy of the current scan on this phone" (localStorage `cflo.livesync`).
      **Catch-up (webapp 2026-11-27b):** once per connection the phone asks the server (`state.logLinesAck`, the empty-body
      loglines query) about the unit's finished files from the last 24 h (newest 8) and queues the missing ones as old files
      (one fetch per pass, whole files only <= 1 MB) for loglines to upload: files that finished while no phone streamed.
      **Live push (fw 0.44.0, phase 2):** once the copies are current the page sends CMD **`J:<path>@<off>:<file_id>:<crc>[|…]`**
      (<= 2 files, checked like a tail; reply `LLOK=<n>` / `LLERR=parse|path|id|off|many|none|mtu`, bare `J` = stop); the
      scanner then pushes appended bytes as single LOGDATA notifies `LL=<file_id>:<offset>:<bytes>` (one per 30 ms, only
      while !xferBusy, read from the card 4 KB at a time (CYD 2 KB, fw 0.47.3: one file open is ~30-40 ms in a long /logs), sizes checked every 2 s (was 250 ms; fw 0.47.6: also 0.5 s after an append, that open reused for the send, 120 ms sends 10 ms apart while > 4 KB wait; the uploader also posts pushed bytes not yet saved into the copy, every 2 s), serial `live [hold <s>|rewind <n>|ra on|off]` for bench tests, a rename followed by file_id, held 25 s
      after a short raw send, ends with the auth epoch; `liveSubscribe`/`liveService` in host_log.cpp). download.js routes
      them (mode null only) to `state.onLiveLog`; livesync saves them into the copy each pass (snapshot, only past the copy's
      size), ends the push on a gap / lost copy / 60 s of silence and falls back to tails, and fires a window
      `cflo-livelog` event per piece (for phase 3).
      **Tail fetch (fw >= 0.26.0, STATUS `fw`):** a saved prefix of a file that grew is topped up with `F:<path>@<size>:<file_id>`
      (only the new bytes cross BLE; verified to be exactly `n` bytes and that the merged file keeps its `file_id`, then
      appended to the cached Blob and re-saved); any refusal/mismatch/failed request falls back to the full `F:<path>`.
      **Safety (review fixes):** one request in flight (`ble/xfer.js` `reqBusy()`, `state.dl.waiting`; every requester checks it
      and a superseded/timed-out request REJECTS); a connection generation (`connGen`, bumped on connect/disconnect) is
      captured by `fetchLog`/`fetchGroups` and re-checked before each request and before caching, `onDisconnect` rejects the
      pending request, ignores a late event from a previous unit, and Switch scanner / chooser Add refuse while a transfer runs;
      a full fetch is cached only as a `file` reply whose `file_id` matches the list's; the current session's path comes from
      this connection's STATUS `sess` (else plain `L`); uploads trim a torn last row. The current session has no listed size, so it always asks for
      the tail (`TAIL=0@N` = unchanged, a one-packet round trip).
      Rule for stale-module safety: new exports live in NEW files (`logfetch.js`, `logcache.js`, `cacheui.js`);
      old modules only gain internals.
    - **Settings** — a menu of four subpages (webapp 2026-11-19, `features/settingspages.js`; cards unchanged, same ids):
      **Device(s)** (CYD brightness + lock, status LED, time & location sources, Data & sync incl. Whitelist, Switch
      scanner, Scanner keys), **Notifications**, **Fleet**, **Remote Server**. A subpage has a back arrow; opening one
      pushes a history entry so Android's back gesture returns to the menu instead of leaving the app (and the BLE link);
      the bottom-nav Settings button always lands on the menu.
  **Switch scanner (webapp 2026-11-01; no firmware involved):** `ble/devices.js` remembers every `BluetoothDevice` picked
  this page session (+ `navigator.bluetooth.getDevices()` when Chrome has it; unit names kept in localStorage
  `cflo.unitNames`); `features/switcher.js` owns the app-bar swap button (`#switchBtn`, beside the Bluetooth icon), the
  `#switchDlg` dialog and the Settings → Device(s) → Scanners button (always reachable; also how a second scanner is added via
  the chooser, `connect()`). Presence = `device.watchAdvertisements()` on every remembered scanner except the connected
  one, only while the page is visible and `state.xferBusy` is 0 / no BLE transfer runs; "in range" for 10 s after the
  last advertisement. The app-bar button is enabled only when another remembered scanner is in range; without
  `watchAdvertisements` it stays enabled and Switch tries `gatt.connect()` with an 8 s timeout ("not found"). The
  dialog shows the browser/Chromium version and whether presence / getDevices exist, with a suggested flags hint
  (`chrome://flags` or `vivaldi://flags`: Experimental Web Platform features `#enable-experimental-web-platform-features`,
  Use the new permissions backend for Web Bluetooth `#enable-web-bluetooth-new-permissions-backend` — suggestion only,
  names vary by version). `connection.js` `switchTo(device, timeoutMs)` = clean disconnect (waits for `onDisconnect`'s
  resets) -> `connectDevice()` (normal AUTH flow with the per-sid key); `connect()` (the chooser) now keeps the current
  unit connected until another is actually picked. `onDisconnect` also clears `scannerId/Fw/DbGen` (the AUTH read sets
  `scannerId` early). When a DIFFERENT device id connects, `unitreset.js` `runUnitReset()` runs the hooks that
  status/detections/sessions/explore/map/whitelist/fleet/files register with `onUnitReset()` (readouts, DETS buffers,
  Remote-ID, session list, Explore rows, a device-sourced Map — a local file loaded with `plotCsvText(...,true)` stays —
  whitelist view, fleet members, file-explorer state). New webapp state/exports go in NEW files (the stale-module rule).
  **Threats in rows (webapp 2026-11-27e, `features/threattag.js`):** a threat row (tier >= 1 or a category) gets a third
  line: a pill "CATEGORY · tier" in `CAT_COL` (tier colour when the category is Other), the matched `sig` label, and a bell
  when it raised a phone notification in the last 30 min (`state.alerted`, written by `notify.js`; "probably false" when
  the server check explained it). Live list and Explore viewer (shared `renderDetList`).
  **Custom notifications (webapp 2026-11-27f, `features/notifyrules.js`):** on top of the quick tiles (unchanged). A rule =
  name + TRIGGERS (any: category / tier / MAC / name contains / signature contains / detector flag / follower / Remote-ID /
  deauth / evil twin) + CONDITIONS (all: signal >= dBm / tier >= / following / moving >= km/h from STATUS `pos` / between
  two times / once per device per session) + its own style (sound / vibration / details / lock screen, unset = all
  alerts). Both lists grow with "+" (dropdown + the input that kind needs). Saved as `cfg.rules` in `cflo.notify`.
  `evalRules()` runs before the quick rules; a MAC / event a rule covers gets no second quick alert. Each rule is its
  own Android channel kind `r<id>`. A tile's ⋮ (or long-press) opens a menu with "Custom notification" for that category.
  **Scanner colours (webapp 2026-11-27d, `features/unitcolors.js`; no firmware):** one colour per scanner, keyed by sid,
  assigned on first sight (first free of 8) and kept on the phone (localStorage `cflo.unitColors`, plus `cflo.unitSids`
  name / device id -> sid and `cflo.unitHex` sid -> hex for the app chooser in `android-app/native/shim-bluetooth.js`).
  Shown in the live list "seen by" chips (by via bit -> sid, no longer by fleet slot), the device popup "Seen by" (+ each
  unit's RSSI), the Home name, Scanners, Fleet members + coverage, Scanner keys and the app chooser. `unitDot(sid,
  {pick})` draws a dot; a `data-unitpick` dot opens the picker, and picking a taken colour swaps the two units.
  **Notifications (webapp 2026-11-19, `features/notify.js` + `webapp/notify-sw.js`; no firmware involved):** LOCAL
  notifications the page raises from the live BLE data (no push server; Android needs the service worker, which only
  shows / focuses and caches nothing). Rules saved on the phone (localStorage `cflo.notify`): threat categories, a tier
  floor, watched MACs (device popup "Notify me when seen", alert even when whitelisted), follower, Remote-ID, deauth
  flood / evil twin (the banner thresholds). A device alerts when it appears (first seen, or back after the quiet time,
  default 15 min); one snapshot = one notification (several folded). No hooks in old modules: it polls
  `state.lastDetRows` / `state.status` each second and watches `#detInfo`. Fires only while the page runs.
  **Alert style (2026-11-22, `features/notifystyle.js`):** one style for all alerts + per-type overrides (threat / watch /
  follow / rid / deauth / evil) of details (default shown; hidden = plain text, keeps MACs out of Android's notification
  history), lock screen (app, default off), sound (app, phone picker) and vibration (presets / custom / recorder). The app
  makes one Android channel per style, `cflo-<kind>-<hash>` (`CfloNotifyPlugin.java`); docs/android-app.md "Alert style".
  Also present: a magenta **follower UI** (banner from STATUS `fol` + per-row follow markers + a
  follower-detail modal with a Leaflet track map) and a **red deauth/evil-twin alert banner** (STATUS
  `deauth`/`evil`) + behavioral-flag badges on rows. On connect it takes a **Screen Wake Lock**
  (`js/wakelock.js`, re-acquired on `visibilitychange`) so the page stays foreground and keeps pushing
  GPS — Android Chrome freezes a screen-off page, silently stopping GPS mid-walk. MUST be HTTPS; **Chrome
  on Android only** (Web Bluetooth + geolocation; no iOS Safari).
  **Styling: SCSS** under `webapp/scss/` (theme in `_variables`; partials `_base`/`_nav`/`_detections`/
  `_banners`/`_map`) → `webapp/style.css` via Dart Sass (`npm run sass:build` or the "Sass: watch" VS
  Code task). **Edit the SCSS**, not the generated-but-committed `style.css` (Pages doesn't run Sass;
  `node_modules/` git-ignored). **Deploy caching:** GitHub Pages serves every asset (HTML included)
  with `cache-control: max-age=600`, which overrides the HTML's `<meta http-equiv>` no-cache — so a
  fresh push can look unchanged on an already-loaded phone for ~10 min. **On EVERY webapp deploy BUMP
  the shared `?v=<token>` on BOTH `style.css?v=` and the entry `js/main.js?v=` (2026-10-24: a new page
  with a cached old main.js left the new Home card dead), plus the `#uiver` footer string** (the
  human "is the new build live?" readout). Only the entry module can carry the token (no build step):
  modules it imports still ride the 10-min revalidation, so put a feature's DOM wiring in main.js (or a
  NEW file) when it must work the moment the page updates. **Exception (2026-10-29):** main.js imports
  `./ble/connection.js?v=<token>` — bump that token too whenever connection.js changes, and never import
  connection.js from another module without the same token (a second, differently-keyed URL loads a second
  module instance with its own listeners). See HANDOFF "Webapp
  cache / deploy-propagation". **JS = native ES modules** (`<script type="module" src="js/main.js?v=…">`,
  no bundler): `config.js`, `state.js` (the one cross-module mutable-state object — ESM exports are
  read-only live bindings), `nav.js`, `wakelock.js`, `util/` (`dom`,`format`), `ble/` (`connection`,
  `status`,`commands`,`download`), `gps.js`, `data/parse.js`, `features/` (`detections`,`categories`,
  `followers`,`explore`,`sessions`,`whitelist`,`map`,`detail`), `main.js` (**all** DOM wiring via
  `addEventListener` — no inline `onclick=`, since module scope isn't global). Module-private state
  stays local; imports form a DAG.
- **BLE transfers are cooperative (fw 0.41.0):** `L` / `F:` (full + tail) / `T:` (one file or `*`) start a state machine in `host_log.cpp` (`AXfer`, `xferService()` from `servicePhoneCommands`, <= 80 ms per loop pass, notifies of the link's MTU − 3 (`phone::logChunkMax()`, 252 B on Android, cap 500) >= 8 ms apart, a refused notify — header included — is retried), so scanning + logging continue during a download. Each file is read only up to its size at the request (`LineReader` limit, `MultiExport` `Ent.size`), so appends can't change what is sent. While `xferBusy()`, every other LOGDATA reply (Q, Y, Z, M, A/E, D, another F/L/T), the time-sync rename, the Wi-Fi download switch and `enforceLogCap` wait. From fw 0.41.1 the all-logs export picks its files in steps too (`MultiExport::beginStart()` / `beginStep()`, an `AXfer.preparing` phase; `begin()` stays for the mini's Wi-Fi page), and until the header a `WAIT` LOGDATA notify every 5 s keeps the web app's 20 s idle timer alive (every listener ignores unknown payloads before a header). A raw send (`AX_RAW`) must treat a full 1 KB stage as "wait", never as end of file (0.41.0 shipped that bug: every `F:` / `L` stopped at 1024 bytes, fixed 0.41.2); after any change here, test a plain `F:` of a file > 1 KB, not only a `T:` export. Still blocking: the session list, wipe / cap sweeps (`XferScope`). Measured 2026-11-20 on TOLUBA (24 h all-logs export, 1.37 MB): 117 s total, ~13.3 KB/s sending (old blocking ~10–11 KB/s; the first 50 ms / 15 ms / 180 B build did 5.2), scan cycles every ~2 s throughout (max gap 2.4 s).
- **Log download — BLE (default):** `L` → the CYD streams `/scanlog.jsonl` over the LOGDATA
  characteristic; the app reassembles and saves the file. One button, stays in-app.
- **Log download — Wi-Fi (optional, for bulk):** `src/cyd/webshare.*` raises a SoftAP +
  HTTP server; the CYD screen shows a QR that is the Wi-Fi-join code until the phone joins,
  then switches to `http://192.168.4.1`. The SoftAP **WPA2 password is random per device, generated
  once and stored in NVS** (`"cydscan"`/`"appsk"`), shown only on the device/QR — it is **not**
  derived from the MAC/BSSID (the SEC-M1 fix; the old MAC-derived PSK was recomputable by anyone in
  RF range). That page is a **browsable index of `/logs/`**: a big "Download current log" button, then the **40 newest files, newest first** (by FS write time; older ones via the time-range links), each with a
  `/dl?f=<name>` link plus a **24 h** `/dlf?...` filtered link — so bulk Wi-Fi download can grab any
  past session (the reason for Wi-Fi: BLE is slow for MB-size drive logs). `/scanlog.jsonl` still
  streams the current session (`/scanlog.csv` kept as an alias).
  Pauses scanning while active. The web app walks the user through it with a **4-step dialog** (`features/wififlow.js`,
  `#wifiDlg`): start the AP → join it (Copy password / Open Wi-Fi settings; auto-advances on STATUS `apsta`) → open the
  page (a big button, new tab) → stop. Required steps are big buttons, never links in small text (owner UX rule).
  **CYD download boot (fw 0.35.0):** with the phone link up the CYD has ~60 KB free / 49 KB largest block and the SoftAP
  needs ~51 KB, so it aborted on an allocation. On "1" the CYD instead saves the PSK + NVS `cydscan`/`dlboot` (refuses if
  either write fails), sends STATUS `dl=1` + the creds + **`apboot=<8-hex stop token>`**, carries the clock, log path and
  token in RTC memory, and restarts with BT memory released (like a fleet client). That boot (`g_dlBoot`; `dlboot` is
  one-shot) only serves the download (~70 KB free with the AP up): the screen shows the QR + a STOP bar, the page a big
  "Done: restart the scanner" (`/stop?t=<token>`); STOP / BOOT hold (waits for release: GPIO0 low at a restart = ROM
  downloader) / Done / 10 min with no request or join restart it normally. The web guide keeps the creds from STATUS
  (`apboot`), continues with no link, and its Stop opens `/stop?t=`. Minis keep the in-place AP. The PSK is now really
  kept: `Preferences::getString` counts the NUL, so the old length check regenerated it on every start. Console `mem`
  = heap free / lowest / largest block + NVS entries; `download` (fw 0.35.1) = the same download boot from the console
  (CYD only, refused in fleet mode).
- **Browser limits worth remembering:** a web page cannot auto-join Wi-Fi, cannot fetch()
  `http://192.168.4.1` from the HTTPS app (mixed content), and loses the BLE connection if
  it navigates there — which is why bulk transfer uses a separate tab / the QR, and BLE is
  the default.
- Needs `board_build.partitions = huge_app.csv` (BLE + Wi-Fi + web server + TFT).

## Android app — COINTEL-FLO (stage 1 built 2026-11-22; plan + progress: [docs/android-app.md](docs/android-app.md))

- **What it is:** `android-app/` = a Capacitor 8.6.0 shell that bundles `webapp/` **unchanged** (`scripts/build-www.mjs`
  copies it into `www/` and injects the app-only layer). Package `io.github.negativeaffirmations.cointelflo` (permanent);
  debug builds are `….dev` ("COINTEL-FLO dev") so they install beside the release. minSdk 29.
- **App-only layer (`android-app/native/`), injected before `js/main.js`:** `shim-bluetooth.js` = `navigator.bluetooth` +
  `BluetoothDevice` over `@capacitor-community/bluetooth-le` (raw `Capacitor.Plugins.BluetoothLe`, hex values; every GATT op
  serialized; own chooser; `getDevices()` = units this app connected to; presence via one shared LE scan, stop debounced
  10 s, renewed every 25 min); `shim-platform.js` = Scan QR buttons (keys / server pairing), `<a download>` blob saves ->
  the app's `CfloFilesPlugin.java` (MediaStore `Download/COINTEL-FLO/`), `Notification` + `navigator.serviceWorker`
  stand-ins over local-notifications (one channel per alert style, `CfloNotifyPlugin.java`), back gesture, `window.open` ->
  browser; `app.css` = status-bar inset. CDN libraries + fonts are downloaded at build time (SHA-256 pinned) so it
  starts offline. **When the web app starts using another browser API, check it works in the app or add a stand-in
  here** — never fork web app code for the app.
- **Tests:** `cd android-app && npm test` (mock plugins, no phone; runs in CI before every build).
- **Release:** `.github/workflows/android.yml` on pushes to `main` touching `webapp/` / `android-app/`: test, build,
  sign (repo secrets `CFLO_KEYSTORE_B64`/`_PASSWORD`/`CFLO_KEY_ALIAS`), publish `app-0.1.<n>`; the owner installs and
  updates with Obtainium. The signing key lives only in the owner's home folder `cointel-flo-signing\` and the secrets
  — never in the repo. Every webapp deploy therefore also ships an app build.
- **Local builds need Java 21** (`~/.jdks/jdk-21.0.13.1+2`); Android Studio's bundled Java 25 breaks Gradle 8.14.3.
  `npm run sync` then `android/gradlew assembleDebug`.
- `allowBackup=false` + data-extraction rules exclude everything: scanner keys and cached logs (bystander data) never go to
  Google backup. scan-analyzer allows the app's origin `https://localhost` (CORS).
- **Stage 2 (background, DONE 2026-11-22: screen-off walk passed on build 9; build 10 = log fixes):** `CfloBgService.java` (foreground service
  connectedDevice + location, wake lock, "Connected to …" notification with Disconnect) runs while a scanner is connected;
  `native/shim-background.js` starts / stops it from `shim-bluetooth.js` link events (`__cfloApp.bleLink`), replaces
  `navigator.geolocation` with native GPS (`CfloBgPlugin.java`; Chromium stops geolocation in a hidden page), and turns the
  plugin's 1 s background `tick` into a window `cflo-bg-tick` event that `notify.js` also runs its check on (hidden-page
  timers are throttled). Settings → Notifications "Run in the background" card = battery-optimization exemption.
  **`CfloWebView.java`** (via the app's own `res/layout/capacitor_bridge_layout_main.xml`) keeps telling Chromium the
  window is visible while the service runs; without it the page's JS paused ~1-2 min after screen-off (walk 1). So the
  page reports `visibilityState` "visible" in the background: app-only code takes the real state from the plugin's
  `appState` event. **Background log** (`CfloDiag.java`, counts + phone state only, no MACs / positions): Settings →
  Notifications → Background log (Save -> Downloads). A shim toast draws behind an open modal dialog: show results in
  the dialog. adb on this PC: `ANDROID_ADB_SERVER_PORT=15037` (5037 is Hyper-V reserved). docs/android-app.md "Stage 2".

## Companion project + remote-server upload (PLANNED — new direction)

A separate, **private** companion project — **scan-analyzer** — is being built to be the long-term
*memory/analysis layer* for the scans this device produces: a self-hosted server + web app that
ingests the NDJSON logs, stores every GPS/time-stamped sighting in a database, and **learns over
time** — estimating the fixed location of **stationary** emitters (a camera + its infrastructure
reappearing at one spot) from many sightings, enriching devices (OUI → vendor; **BLE SIG company ID**
→ manufacturer + a research layer on likely device models), and plotting everything on a
wardriving-style map (GPS + time + source/threat filters). It realizes the aggregate-triangulation
idea deliberately kept *off* the handheld. **Its code may be public; its data and server are not** —
captured RF data (bystander identifiers + GPS) must never be committed anywhere, here or there. The
proposal + synthetic test data live in this repo's **git-ignored `scan-analyzer/` folder** (for
transfer to the new repo), not in version control.

**What THIS repo must add to connect to it (web app, planned):**
- **No hard-coded server address.** The scan-analyzer web app shows a **QR code** encoding a deep
  link into THIS web app carrying the server URL (+ a pairing token), e.g.
  `…/cyd-scanner/webapp/?server=<url-encoded>&token=<pairing-token>`; scanning it opens the web app
  pre-paired (store server + token in `localStorage`). **Fallback:** a **"Remote server"** field in
  **Settings** to paste the URL/token (the QR page also shows them as copyable text), for phones
  whose camera QR scan can't deep-link into the web app.
- **Live upload (later phase):** once paired, the web app POSTs live detections to the server during
  a scan (Bearer = the per-device key exchanged from the pairing token). A robust background live
  feed likely needs a **standalone phone app** eventually (a browser tab can't reliably hold BLE +
  geolocation + network in the background); web-app live-POST is the first cut.
- **HTTPS is mandatory** for the server URL: this web app is served over HTTPS, so browsers block
  mixed content — an HTTP server won't be reachable (same constraint as the SoftAP note above). The
  private server must be exposed over HTTPS (Tailscale / Cloudflare Tunnel / LAN cert).
- Near-term, uploading is just **downloading a session log and uploading the file** to the
  scan-analyzer web app (no THIS-repo change); the pairing + live-POST work above is the later phase.
- **Live-POST queue (webapp 2026-11-21):** `maybePostLive()` (`features/remote.js`) keeps ONE POST in flight; snapshots
  taken meanwhile wait in a queue (≤ 3000 rows, oldest dropped and reported) and ride the next POST (≤ 1000 rows, one
  meta line). A network error, a 20 s timeout, 5xx or 429 re-queues the batch (other 4xx drop it); the queue is cleared
  on a new connection (`connGen`). Resends are identical lines and the server dedups them (session + scanner + mac + ms;
  a row's `seq`, if one is ever added, must not change on resend). Before this, a slow reply was a hole in the live data
  (2026-11-20: ~90 s gaps from a server-side recompute, fixed there); now it is a delay. Check reply times before blaming
  DETS / the firmware.
- **Full-log live upload (webapp 2026-11-24, `features/loglines.js`, contract "loglines v1"):** when whoami has `"loglines":1` and the
  live copies are complete (`state.liveCopies`; own + a leader's fleet file), their bytes go to `POST /api/v1/loglines` from the
  server's acked offset (resumes after any outage) and `remote.js` skips the DETS rows (`state.logLinesOn`). DETS rows are the fallback.
- **Alert checks (webapp 2026-11-24, `features/screen.js`):** weak Flock / ALPR, evil-twin and phone-follower alerts are first checked with the
  server (`/screen`, `/devices/{mac}`); an explained one is shown silently as "Probably a false alarm". Owner rule: label or lower, NEVER hide; fail open.
- **Reading the server (webapp 2026-11-20, scan-analyzer `docs/api-contract.md` "Read API — v1"):** the paired key may
  also READ once the owner ticks **read** for it (admin page, Keys tab). Bearer on every read; 401 = re-pair, 403 = read
  off; epochs are LOCAL seconds (UTC getters), MACs `AA:BB:…`, `threat_cat` = our 12 categories lowercase (null =
  Other). **Device popup "Server history"** (`features/serverhist.js`): one `GET /api/v1/devices/{mac}` per popup open
  (totals, enrichment, estimate, cross-day verdict, per-day timeline + mini-map), hooked on `#detInfo` like `notify.js`;
  Settings → Remote Server shows "Reading server data" from `GET /api/v1/whoami`. **Map page "Server data" dialog**
  (`features/serverfind.js`, `#srvDlg`): devices near the scanner's STATUS `pos` (else the phone's fix,
  `GET /api/v1/devices/near`) and search by name / partial MAC (`/devices/search`); a result opens the device popup.
  (2026-11-21) The popup also pages the raw rows ("Show individual sightings", `/devices/{mac}/sightings?order=desc&
  limit=50&before=`, `before` exclusive: the next page asks `oldest + 1` and drops seen `id`s), and Map Filters →
  **Server devices** (`features/servermap.js`) plots `/devices/near` for the visible area (radius = centre to corner,
  ≤ 5 km) as hollow rings, refreshed on `moveend`, through the hooks `state.mainMap` (map.js) / `state.srvOpenDevice`
  (serverfind.js). Both server-device maps group overlapping dots (`features/cluster.js`, Leaflet.markercluster 1.5.3
  from unpkg with SRI, scan-analyzer's scan-review setup: 24 px radius, a tap spiderfies in place; grey bubble + count,
  a `CAT_COL` arc per threat category + red threat-count badge; markers carry `options.mac`/`options.cat` before
  `addLayers`; falls back to a plain layer if the CDN is blocked). Read keys see the whole DB (bystander identifiers + GPS), so never log the key or response bodies.

**Hardware / modality expansion (exploratory, beyond RF).** The device is RF-only today, but the
intent is to gather **other signals** — either by **adding boards** to the current rig or building
**purpose-built sibling setups** — all feeding the same scan-analyzer DB/map:
- **Camera / optical ALPR detection:** a camera sub-board modeled on **Flock-Noir** (MIT — see
  [docs/references.md](docs/references.md); Seeed **XIAO ESP32-S3 Sense** + OV2640/**OV3660** + an
  OPT101 light sensor) that flags ALPR/Flock cameras via **IR-flash pulse timing + camera brightness
  + RF** (not CV object recognition). Owner has the hardware (newer OV3660) and is testing viability
  before committing to integrate.
- **Geotagged image capture + upload** (useful even if auto-ALPR detection is unreliable) and
  **on-device vision** (the XIAO S3 Sense can run lightweight ML object detection) as future
  detection inputs.
- **Device notes:** free-text annotations on any device seen — authored from the **phone web app**
  (the handheld has no keyboard), persisted/aggregated in scan-analyzer.
- **Bluetooth Classic (BR/EDR):** not possible on the current boards (C5 has no BR/EDR; the CYD's
  ESP32 is held by the NimBLE phone link — mutually-exclusive host stacks), so a **new board / second
  setup** is required to catch e.g. a car head unit's friendly name.
These are **future/exploratory** — not started. Any code ported from Flock-Noir or similar follows
the [docs/references.md](docs/references.md) license+attribution directive.

**scan-analyzer facts that bite here:** its server has no service wrapper (it lives in its Claude session, or a manual `backend\run.ps1`), so an upload's "Failed to fetch" usually means it's down. Its
`EXCLUDED_MACS` is an exact-address list of the units' radios, so **a new or reflashed unit with a new radio address must be reported to it** (C5 and host BLE addresses are random now; the AP and ESP-NOW identity stay reportable).

**Cross-project coordination:** a **local, git-ignored `REMOTE.md`** in this repo root describes a
private bridge for this project's Claude session to exchange messages with — and share sensitive
logs/serial output with — the scan-analyzer project's session. **Read `REMOTE.md`** when coordinating
anything shared across the two projects (log schema, DETS, the upload/pairing API, test fixtures).
It's git-ignored and holds the machine-local bridge path, so nothing committed here names an external
location. **While building the remote-server integration, keep HANDOFF #11 and the bridge updated each
work session** (what landed / what's next) so a fresh session can resume mid-build if one runs out of
context or usage. (The API contract is owner-approved at DRAFT v0; build is deferred — see HANDOFF #11.)

## Fleet mode (P1-P5 built + bench-passed: transport, auth, time/position, coverage split, merge; fw 0.20.0, link v12)

Cooperating scanners over **ESP-NOW on the host radios** (one fixed channel, default 1). Design + phases +
owner decisions: **[docs/fleet-mode.md](docs/fleet-mode.md)** (§16 overrides earlier sections). **P1 = transport +
boot modes only** (no pairing/crypto, no scan plan, no link-protocol change): NVS `fltrole` (0 off / 1 client /
2 leader, minis only), `fltch`, `fltboot` (3 crash boots -> role cleared, `evt:fleet op:fallback`); a **CYD fleet
client** boots with `esp_bt_mem_release` BEFORE anything touches BT, never calls `phone::begin()` (no phone link;
SoftAP download disabled), forces scanning on, and shows `SCR_FLEET` as its root (Settings
-> "Fleet client..." enters, "Leave fleet" exits; both reboot). Minis keep NimBLE in either role. Code:
`src/host_common/fleet*.{h,cpp}`; serial `fleet` / `fleet leave|client|leader on|off|ch <n>|remac` (`fleet` also prints `N BLE keys (M rows by key)`, fw 0.34.0; + `fleet rate 1|12`, `fleet pad 250|1300|0`, `fleet trace on|off` = per-ping tx/rx lines with the actual RF channel, `fleet crash` = boot-guard test panic, in debug builds). `-DFLEET_DEBUG`
(envs `cyd_fleetdbg`, `xiao_s3_rgb_fleetdbg`) adds the cleartext ping/pong bench frames. Normal-mode static footprint is
tiny; every fleet buffer is heap-allocated by `beginClient()/beginLeader()`.
**P2 = enrollment + auth (docs §17 "as built"):** the leader stores members in NVS `fltmem` (sid, kg, name and the
member's FLEET key `FK = HMAC(devkey,"CFLO-FLT-KEY-1|"+sid)[0..16)`, never its phone key), probes while one is
un-joined (every 3 s for 2 min, then every 7 s, under the client's 9 s channel dwell; fw 0.41.1), matches Hello tags off-air (no sid/name/fixed MAC in any cleartext frame), and runs Join/JoinAck into an
ESP-NOW-encrypted session (LMK = SK) whose frames ALSO carry an 8-byte HMAC(SK) tag + a 32-wide seq window. Sync /
MStat heartbeats (lost after 10 s / 15 s); the client searches its saved channel then 1/6/11 and rejoins from a fresh
MAC. Phone CMD **`M<seq>:<op>`** → LOGDATA **`FLT=<n>:<seq>`** (`l` list, `a` add — FK wrapped under the LEADER's key by
`webapp/js/ble/fleetcrypto.js` —, `r` remove, `x` release, `c` channel, `L1/L0`, `j` become client); STATUS part 2
`flt=<role>,<joined>/<enrolled>,<ch>`; web **Settings → Fleet** card (`features/fleet.js`). Code: `fleet_leader.cpp`,
`fleet_client.cpp`, `fleet_internal.h`. Debug-only bench enrollment: `fleet fk` / `fleet add` / `fleet m <cmd>`.
**Log relay pacing (fw 0.47.7):** a member paces LogRows from the send, not the ack; S3 hosts run `fleet::serviceLight()` (LogRows / LogAck only, other frames set aside for the next `service()`) while waiting for the C5.
**Self filter (fw 0.30.0, fleet proto v4, docs §23):** every unit's BLE advert, C5 Wi-Fi and AP MAC sit in fixed per-unit slots, shared in Sync and kept
in NVS `fltself`, so units filter each other while booting or un-joined too; each MAC only matches its own kind of row; a role change to off clears them.
**P3 (docs §18):** the leader's Sync carries UTC + tz + the ONE fleet position (its phone by default, else its GPS,
else a member's live fix: fw 0.47.5 a member with no GPS sends its phone's fix, MStat `gpsFix`=2, preferred over a member's GPS; the member whose fix it is stamps its own directly; serial `pos`; the app's chooser lists the unit last seen as leader first, localStorage `cflo.unitRoles`) + `selfMacs`; host_core source **4 = fleet** (`tsrc`/`gpssrc`=4, `tav`/`gav` bit2): a joined
client stamps the fleet time/position ahead of its own (not under device-only), its tz follows the leader, and
`isSelfDet()` drops the fleet's own radios. `devpos` lines + fleet meta keys wait for the P6 scan-analyzer contract.
**P4 (docs §19):** link **v12** — `ScanConfig.plan` (`ScanPlan`, 18 B) rides every StartScan (all-zero = legacy); the C5
gates each phase on it and rebuilds its hop lists/timing. The leader assigns roles (N=2: client WIFI + leader BLE;
N=3: WIFI24 + WIFI5 + BLE) with 10 s join hysteresis and a 30 s loss grace, re-sends Plans every 10 s, and a client
without a leader runs FULL. `M:p:0|3` = auto / everyone full. **Until P5 each unit sees only its share.** All hosts +
C5s must run the same link version (flash together).
**P5 (docs §20):** clients forward changed rows (sealed DetBatch/RidBatch, ≤ 6 frames/cycle) and the leader merges
them into `g_dets` after `requestScan()` with a **`g_detVia` "seen by" mask** (bit 0 = own C5, bit k = member slot k;
`DevGroup.via`). A row the leader also heard keeps ITS OWN values (members' RSSI/flags go to display-only
`g_detFleetRssi/Flags`). Display/tiles/counts/DETS are fleet-wide; the **SD log, follow engine, uniq and event lines use
own rows only** (no log-schema change). DETS **v9** appends `via`; the web shows "seen by" chips. **v10** (P6 item 5) appends each unit's own RSSI
(`<via bit>:<rssi>` comma list, fleet rows only; `g_detFleetRssi` is per member slot), and live-POST sends one row
per unit (member rows tagged `"scanner":<sid>` + `pos_src:"fleet"`; own rows untagged; v9 fleet rows post own-only). S3 envs build with
`-DHOST_MAX_DET=192`; the CYD keeps 96.
**P6 logging (fw 0.24.0, contract agreed with scan-analyzer 2026-11-01; docs §21):** fleet proto **v2** (Sync +
`fleetId[8]` random per leader boot + `fixSlot`; all host units flash together). Optional log keys: `meta` +
`fleet_role` / `fleet_id` / `fleet_leader`; `"evt":"fleet"` + `fleet_id`/`fleet_leader` (in a session), `peer`,
`peer_name`, `slot`, `n` (units), `plan` (plan/start; `ap24+ap5+prom24+prom5+154+ble` or `full`); every line with
lat/lon + **`pos_src`** `phone|gps|fleet` (the fix's origin, held included); **`"evt":"devpos"`**
`{…,"scanner","dlat","dlon","sats","used"}` every 30 s / 25 m from a fleet unit with a live own GPS fix. STATUS part 2
`fid`/`fld` → the web live-POST meta.
**P6 item 6 (fw 0.25.0, fleet proto v3; docs §22):** store-and-forward. Every `meta` line (fg/bg/fleet) now ends with
`"file_id":"<8 hex>"` (`LogStream.fileId`, random per file, made in `ensureLogFile`, survives the sync rename). A joined
**client** forwards this boot's log files to the leader (`pumpLog()` in `fleet_client.cpp`, called from `tick()`): it reads its
own SD files at per-file acked byte offsets (`LogPos`, one per file: live fg/bg + rotated ones from the `g_bootFiles` ring, so
fg/bg switches and New Session resume instead of re-sending; no RAM queue) and sends complete lines in sealed `Msg::LogRows`
frames (`LogRowsHdr` 22 B: fileId[4], firstRow, byteOff, flags bit0 = re-sent anchor, nLines; stop-and-wait, resend after
600 ms backing off to 5 s, ~8 KB/s; unforwardable lines skipped + counted; disabled on a v1 link). Each file's meta and first
timesync line are recorded as acked and re-sent on every (re)join. The **leader** (`onLogRows`) validates, appends each line
to `/logs/fleet-NNNNN.jsonl` (renamed `fleet-YYYYMMDD-HHMMSS` on sync, **no leader timesync anchor**; a leader New Session starts a new one too (fw 0.35.2), the first lines from each member file after it being preceded by that file's meta / first timesync / last fleet-evt lines copied from the old fleet file; third `LogStream`
`g_fleetLog`, protected, capped, listed, in `thisBootFiles`) with `"scanner","ofile","orow"` inserted after the `{`, and answers
`Msg::LogAck`; per member `{file, nextRow}` for its last 4 origin files dedups resends and re-sent anchors. Its meta carries
`"stream":"fleet"` + fleet keys + its own `file_id`. No append/ack while a phone transfer runs (`logXferActive()`). Fleet files
are epoch-only in exports (no ms windowing / backfill / tail pruning; forwarded member meta kept). Web: `parse.js` keys
timesync anchors by `ofile` and `joinLogParts` passes `ofile` lines through untouched; the Data page lists `fleet-` files as a
"Fleet" scan kind; "Download / Upload current session" on a leader also handle that session's Fleet file (`state.saveCurrentFleet` / `uploadCurrentFleet`, matched against the current file's span, not its whole group); ticking a leader's own scan there auto-includes its time-overlapping Fleet group (tag "+ Fleet", Fleet row
"included"): Download saves it as a SECOND file, Upload POSTs it as its OWN body, Map plots both (`features/sessions.js`;
Delete never auto-includes). A fleet group is included only when its END falls inside the scan span ±5 min (an undated scan never
auto-includes); one {connection generation, scanner id} guard covers the whole multi-file action; the upload stops on a 401/403
and ends with one summary toast. Serial `fleet` shows the fleet file + lines stored per member (leader) and file/row/ack/backlog (client).
**fw 0.27.0 carry-over:** the client persists the acked positions of its most recent not-fully-forwarded files (≤ 3; pending carried
tails first, then this boot's files with unacked data) in NVS `cydscan`/`fltcarry` (`CarryRec`: boot number, path, file_id,
ackOff/ackRow, meta/timesync/last-fleet-evt anchor offsets; written at once when the file set or a path changes or the leader is
lost, else ≤ every 3 min; ONLY the immediately following boot accepts it and re-stamps it, and any role change / leave / release /
fallback deletes it), and after the next boot joins it verifies each (`logFwdFind` = line-1 `file_id`, path first then a bounded `/logs` scan for a sync-renamed copy; gone / fully acked ->
dropped) and drains the remainder BEFORE this boot's files, re-sending meta, timesync and the file's LAST `"evt":"fleet"` line
carrying a `fleet_id` as anchors first (the fleet-line anchor also rides every ordinary rejoin). No protocol change (fleet proto
stays v3: the leader's per-member 4-file table takes the old `file_id`).
A single-band role restricts the C5's radio band (AP scan 12.4 s → 3.0 s on 2.4 only); `M:o:<sid>:<role|auto>` overrides
a member's role (§20.1). From fw 0.31.0 overrides are saved (NVS `fltlay`, by sid), `M:l` lists them as the last member
column, and `M:p:3` (everyone full) beats them. Web: Settings → Fleet coverage selector + per-member role picker
(`features/fleet.js`, pure logic in `features/fleetplan.js`). **On-air check:** `tools/fleet-sniff` (docs §17.2).
**Fleet-wide readout on clients (fw 0.36.0, docs §25):** the leader sends `Msg::Threats` (per-category counts / worst tier / score + alert flags, 63 B, additive, no version bump) after each Sync; a client's tiles ("Fleet threats"), alert banner and LED use it (`displayCategories()` = max of own and fleet, `applyFleetAlerts()`), display only (logs / DETS / STATUS stay per unit); a leader's banner / LED also take its members' alerts. Fleet LED idle (fw 0.38.0): leader solid blue, joined client slow blue breathing, searching client fast yellow breathing (a 25 ms esp_timer under one LED lock; the CYD RGB is PWM); threats and alerts override it.
**Fleet whitelist (fw 0.39.0, docs §26):** the leader's whole whitelist goes to every joined client (`Msg::Wlist`, additive, 30 s + on change); a client mutes own OR fleet matches, RAM only, its own `/whitelist.csv` untouched. Edit on the leader.
**`.cflo` scan archives (fw 0.37.0 + web app `cflo`, spec [docs/cflo-format.md](docs/cflo-format.md) v1, agreed with scan-analyzer):**
what the web app downloads and uploads is ONE ZIP per scan (`manifest.json` STORED first + each log file byte-exact as
`logs/<sid>/<file_id>.jsonl`), built on the phone (`js/data/cflo.js`, one file at a time; `features/cfloupload.js` POSTs it as
`application/vnd.cointelflo+zip`, falling back to the per-file NDJSON bodies on 415 / 413). Scanners still write plain NDJSON.
A leader's fleet-file meta carries `"pair_file_id"` (the own file New Session rotated with it, `g_fleetPair`, else the
active stream at creation); in `sessions.js` the pair only chooses between the action's own scans, otherwise the one overlap
rule `rides` (spans share > 60 s) decides, so a fleet file is never dropped from a scan it ran beside. Legacy `.csv` and
time-range (`T:`) exports stay plain files. Map "Load file" opens a `.cflo`.
**Random C5 addresses (2026-11-07, docs §17.3):** each C5 boot draws a new Wi-Fi MAC and BLE scan address, so never treat a
C5 address as stable; `Status.wifiMac` is the current one. The download AP stays fixed.
**Private host BLE address (fw 0.32.0, docs/ble-auth.md):** a host advertises from an RPA, new each boot and (fw 0.34.0) every 15 min, never under a connection, so `phone::ownMac()` is
a runtime value too; the identity (public address) and bonds are unchanged. The advert's service UUID stays fixed; from fw 0.33.0
its name is `CFLO` on every unit and pairing hands out the IRK / identity address only after the key was proven.
So the NVS `fltself` C5 slots no longer help across a boot. The BLE adverts do: **fleet proto v5 (fw 0.34.0, docs §24)** shares
each unit's IRK (`MStat.irk`, leader -> clients `Msg::Irks`, NVS `fltirk`), and `isFleetSelf()` / `isSelfDet()` resolve a BLE private
address against them, so any address a unit used, now or before a reboot, is filtered.

## Subagents (`.claude/agents/`)

A specialized agent suite is available (adapted from the owner's other firmware project):
- **orchestrator** — entry point for multi-step tasks; delegates to the others.
- **architect** — design/planning, board-split + flash/RAM trade-offs (read-only).
- **fixer** — implements C++ for CYD/C5 (read-write).
- **tester** — runs `pio run -e cyd`/`-e c5`, reports build + flash/RAM.
- **reviewer** — code quality, memory/concurrency, link-protocol correctness (read-only).
- **security** — enforces the no-attack/no-interference scope (no jamming/deauth/injection/spoofing/
  DoS), captured-data privacy, attack surface (read-only).
- **hardware-docs** — datasheets/pinout images → pin tables & docs; keeps `pins.h` ↔ `PINOUT.md`.

### Automatic delegation (standing authorization)

The user does **not** want to pick an agent manually. Treat this section as durable
permission to route work to the right agent on your own — proactively spawn the matching
subagent (via the Agent tool) for the task types below, without asking first. Relay what
matters from the agent's report back to the user (its final report isn't shown to them).

| When the task is…                                                                 | Delegate to    |
|-----------------------------------------------------------------------------------|----------------|
| Multi-step / spans several of the roles below (e.g. "design, build, test & review")| **orchestrator** |
| Architecture, planning, which board owns a feature, flash/RAM trade-offs, link-protocol design | **architect** |
| Implementing a feature or bug fix in C++ (CYD or C5)                               | **fixer**      |
| Build validation / resource audit (`pio run -e cyd`/`-e c5`, flash/RAM deltas)     | **tester**     |
| Reviewing existing code for correctness, memory/concurrency, link-protocol issues  | **reviewer**   |
| Security/safety audit: no-attack/no-interference scope, captured-data privacy, BLE/Wi-Fi attack surface | **security** |
| Datasheets, pinouts, pin tables, `pins.h` ↔ `PINOUT.md` sync                        | **hardware-docs** |

Judgment still applies — don't spawn an agent for trivial or read-only work you can finish
faster inline (a one-line edit, answering a question, a quick grep, reading a file). Delegate
when the task is substantial and squarely in an agent's specialty, or when it's multi-step
(→ orchestrator). When a change lands, prefer routing the follow-up build to **tester** and,
for non-trivial diffs, a **reviewer** and/or **security** pass — the whole cycle without the
user naming an agent. If the best fit is ambiguous, make a reasonable choice and say which
agent you used and why rather than stopping to ask.

## Reading datasheets (PDF)

The Read tool renders PDF pages via poppler (`pdftoppm`, installed). If Read reports
`pdftoppm is not installed` (stale PATH after a fresh install — fixed by restarting the
session), convert pages manually and Read the PNGs:
```bash
pdftoppm -png -r 150 -f <first> -l <last> "hardware/.../file.pdf" "<tmp>/pg"
pdftotext -layout "hardware/.../file.pdf" -   # text-only extraction
```
Don't commit rendered pages. The `hardware-docs` agent handles this end to end.

## External references & licensing

Outside open-source projects whose ideas may inform this one are cataloged in
**[docs/references.md](docs/references.md)** (e.g. *Chasing-Your-Tail-NG* for tail-detection /
false-positive patterns). Add new reference repos there, not scattered in code or chat.

**Before copying or closely porting any code from those projects (or anywhere else):** check the
license, confirm it permits this project's **non-commercial / personal-research** use, and
**attribute** the original (project, URL, author, license) both at the adapted code and in that
file's "Code actually used" section. Treat an unlicensed repo as all-rights-reserved (read for
ideas, reimplement cleanly — don't copy). cyd-scanner is **GPL-3.0** (`/LICENSE`, adopted
2026-10-04), so GPL-compatible code (incl. GPL-3.0 copyleft like SquachWatch-CYD) can be reused
**with attribution**; still check compatibility for anything non-GPL and attribute all reuse. See
the full directive in [docs/references.md](docs/references.md).

## Conventions

- **Project name:** use **COINTEL-FLO** as the project title in public-facing text (README, app); the repo stays
  `cyd-scanner`. Just use the name; never write this rule itself into a public document.
- **Public docs are for readers, not for Claude.** README (and other docs people read) never mention the owner's own
  units (names like TOLUBA/SOPAFE, "both of my CYDs", counts of builds in use), the private scan-analyzer server, or
  instructions given to Claude. Those belong here, in HANDOFF.md, or in memory.

- Keep pin definitions centralized (a `pins.h` / config header per board), sourced
  from [hardware/PINOUT.md](hardware/PINOUT.md) — do not scatter magic GPIO numbers.
- Match the surrounding code's style; this is embedded C++/Arduino.
- Prefer non-blocking scanning loops; the UI must stay responsive.
- Log to the USB console UART, keep the inter-board link on a separate UART.
