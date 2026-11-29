# The phone as a fleet member

The Android app can scan Bluetooth LE with the phone's own radio (the Phone page). This document describes how those
rows reach the scanners, how the scanners show them, and how the phone can take over a scanner's Bluetooth scan.
All of it is receive-only scanning plus traffic between the user's own devices.

## Pieces

| Part | Where |
|---|---|
| Phone scan, its own log file | `webapp/js/features/phonescan.js`, `phonelog.js` |
| Sender (phone → connected unit) | `webapp/js/features/phonefeed.js` |
| Receiver + merge + BLE handover | `src/host_common/phone_rows.{h,cpp}` |
| GATT characteristic `9a1e0008` (PHDET) | `src/host_common/phone.cpp` |
| Fleet forwarding (client → leader) | `fleet_client.cpp` `forwardCycle()`, `fleet_leader.cpp` `onPhoneBatch()` |
| Fleet plan with the phone on BLE | `fleet_leader.cpp` `assignRoles()` |
| "Phone scans Bluetooth" setting | `webapp/js/features/phoneble.js` (Settings → Device(s)) |

## 1. Phone → connected unit (PHDET)

While the phone scan runs and a unit is connected and authenticated, the app writes the devices the phone heard in
the last 15 s to characteristic `9a1e0008` (write without response; ignored until the connection is authenticated,
like TIME / GPS / CMD).

Frame: `[ver=1][seq][hflags][cnt]` followed by `cnt` raw `link_protocol::Detection` rows (81 bytes each, the same
struct the C5 sends; 3 rows fit a 252-byte write). `hflags` bit 0 = unfiltered (foreground) scan, bit 1 = screen on.

Rate: every 2 s, only rows that are new, moved ≥ 6 dB, or changed flags / name, plus a 10 s refresh; at most 24 rows
per pass. While a log transfer runs, at most 6 rows per pass, so rows stay alive without slowing the transfer.

The unit keeps a row for 20 s after its last update and drops every phone row when the phone disconnects.

## 2. Merge on the unit

`phonerows::merge()` runs once per scan cycle, after the fleet members' rows (units get the first claim on the
table). A row the unit (or a member) already has keeps its own values; the phone's RSSI and flags go to display-only
side arrays, and "seen by" bit 7 is set. Otherwise the row is added with "seen by" = bit 7 only.

Phone rows appear in the live list, the category tiles and the DETS stream (`7:<rssi>` in the per-unit RSSI list).
They never go into the unit's SD log, the follow engine, the unique count or event lines, and are never forwarded as
the unit's own rows: all of those require "seen by" bit 0. The phone logs its own file instead.

Android keeps a bonded device's service list across connections, so after a firmware update that adds a
characteristic the app's Bluetooth layer rediscovers the services once when a characteristic is missing.

## 3. The phone takes over Bluetooth (opt-in)

Setting: CMD `O:<0|1>`, saved on the unit; STATUS `phb` = 0 off / 1 standing by / 2 active.

When the setting is on and the phone has sent foreground frames (`hflags` 3) for 30 s, the unit's scan plan drops
its Bluetooth phase: a solo unit runs every Wi-Fi phase, a fleet role keeps its share minus Bluetooth. A frame that
is not foreground (screen off: the phone's background scan is filtered to known threat signatures), 15 s without a
frame, or the phone disconnecting gives Bluetooth back on the next scan poll.

Each change writes `{"evt":"phoneble","on":1|0[,"why":"screen"|"silent"|"phone"|"setting"]}` to the unit's log.
While the phone covers Bluetooth, the unit's GATT identification reads pause (they need its own Bluetooth scan).

## 4. Fleet

- **Phone on the leader:** while it covers Bluetooth, nobody needs the BLE role. With one member the leader takes
  5 GHz and the member 2.4 GHz; with more, the members split the bands and the leader runs all of Wi-Fi.
- **Phone on a client:** the client forwards the phone rows it received since its last cycle to the leader
  (`Msg::PhoneBatch` 0x25, the `DetBatch` layout, one frame per cycle, each row once). The leader merges them as
  phone rows and keeps them even when no phone is connected to the leader. A leader with older firmware ignores
  the message.

## Testing without a walk

- Serial `phonerows` on a unit: rows held, frames received, bad frames, merges, rows from members, handover state.
- Serial `fleet` on a client: `phone rows` forwarded.
- A test frame can be written from the app's page (dev build, WebView debugger) to `9a1e0008`.
