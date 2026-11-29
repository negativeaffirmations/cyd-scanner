// host_log.cpp — see host_log.h. Code moved verbatim from the CYD main.cpp (docs/mini-build.md §4).
#include <Arduino.h>
#include <SD.h>
#include <Preferences.h>
#include <time.h>
#include <esp_random.h>
#include <stdarg.h>
#include "host_log.h"
#include "host_board.h"
#include "host_ui.h"
#include "host_files.h"
#include "logfilter.h"
#include <new>
#include "phone.h"
#include "fleet.h"
#include "webshare.h"
#include "whitelist.h"
#include "devinfo.h"

// Every log append goes through openAppend(): it marks a live-pushed file as grown, so the push looks at its size on
// the next pass instead of waiting for the 2 s poll (fw 0.47.6). Same task as liveService(), and the write finishes
// before it runs again, so the size it then reads includes the new line.
static void liveNoteAppend(const char* path);
static File openAppend(const char* path) { liveNoteAppend(path); return SD.open(path, FILE_APPEND); }

// Copy a device-controlled free-text field, replacing delimiter-breaking characters
// (comma, tab, CR/LF and other control chars) with a space so plain delimiter-split
// parsing of the tab-delimited DETS rows stays correct (the log uses jsonEscape instead).
void sanitizeField(char* dst, size_t cap, const char* src) {
  size_t i = 0;
  for (; i + 1 < cap && src[i]; i++) {
    char c = src[i];
    dst[i] = (c == ',' || (uint8_t)c < 0x20 || c == 0x7F) ? ' ' : c;
  }
  dst[i] = 0;
}

// Escape a device-controlled string for use inside a JSON string literal (no surrounding
// quotes): " \ and control chars (<0x20, 0x7F) become escapes. Bounded and NUL-terminated;
// stops before a whole escape sequence would overflow, so output is always valid JSON.
void jsonEscape(char* dst, size_t cap, const char* src) {
  size_t o = 0;
  for (size_t i = 0; src[i]; i++) {
    uint8_t c = (uint8_t)src[i];
    char esc[7];
    size_t n;
    if (c == '"' || c == '\\') { esc[0] = '\\'; esc[1] = (char)c; n = 2; }
    else if (c == '\n') { memcpy(esc, "\\n", 2); n = 2; }
    else if (c == '\r') { memcpy(esc, "\\r", 2); n = 2; }
    else if (c == '\t') { memcpy(esc, "\\t", 2); n = 2; }
    else if (c < 0x20 || c == 0x7F) { n = snprintf(esc, sizeof(esc), "\\u%04X", c); }
    else { esc[0] = (char)c; n = 1; }
    if (o + n + 1 > cap) break;
    memcpy(dst + o, esc, n);
    o += n;
  }
  if (cap) dst[o] = 0;
}

bool g_sdOk = false;
// Legacy CSV header (schema v5): only used to recognize header-only old .csv files in the sweep.
static const char* kLogHeader =
    "epoch,ms_since_boot,lat,lon,source,mac,rssi,channel,ie,cid,uuid,pan,name,score,tier,signature";

LogStream g_fg;  // zero-init (.bss); path set by openSession()
LogStream g_bg;
LogStream g_fleetLog;  // fleet leader: forwarded member lines (P6 item 6)
char g_streamingPath[100] = "";

// Blocking phone transfers (see XferScope below). Fleet event lines raised meanwhile (fleet::service() keeps running
// between chunks) are formatted at once but appended only after the transfer, so a file never grows between an
// export's counting pass and its send pass (the SIZE= header would undercount).
static uint8_t  g_xferDepth = 0;
static constexpr int XFER_DEFER_MAX = 8;
static char*    g_xferDefer = nullptr;            // XFER_DEFER_MAX x LOG_LINE, heap only while lines are held
static uint16_t g_xferDeferLen[XFER_DEFER_MAX];
static int      g_xferDeferN = 0, g_xferDeferDropped = 0;
static void appendActiveLine(const char* ln, int n);   // defined with logFleetEvent

// Keepalive for long non-sending passes (counting, directory scans) that serve a phone request: services the phone
// link + fleet (phone::transferAlive) at most every 20 ms and reports whether the requesting phone (ep = its
// authEpoch when the request started) is still the authenticated one. The send loops call transferAlive per chunk.
static bool xferAlive(uint32_t ep) {
  static uint32_t last = 0, lastEp = 0;
  static bool alive = true;
  if (ep == lastEp && millis() - last < 20) return alive;
  last = millis(); lastEp = ep;
  alive = phone::transferAlive(ep);
  return alive;
}
// Same servicing for sweeps no phone is waiting on (log cap, bulk delete).
static void xferKeepAlive() {
  static uint32_t last = 0;
  if (millis() - last < 20) return;
  last = millis();
  phone::service();
  fleet::service();
}

struct XferScope {
  XferScope() { g_xferDepth++; hostXferBegin(); }
  ~XferScope() {
    hostXferEnd();
    if (--g_xferDepth) return;
    for (int i = 0; i < g_xferDeferN; i++) appendActiveLine(g_xferDefer + i * LOG_LINE, g_xferDeferLen[i]);
    g_xferDeferN = 0;
    free(g_xferDefer); g_xferDefer = nullptr;
    if (g_xferDeferDropped) Serial.printf("[log] %d fleet line(s) dropped during a transfer (buffer full)\n", g_xferDeferDropped);
    g_xferDeferDropped = 0;
  }
};

bool logXferActive() { return g_xferDepth > 0; }

bool bgCtx() { return g_bgScan && !hostboard::foregroundScan(); }
LogStream& activeStream() { return g_fg; }   // fw 0.46.0: one own stream (g_bg is never opened)
// .cflo pairing: the own stream a leader New Session rotated together with the fleet file (null = none yet: the fleet
// file names the active stream when it is created). Set at rotation time, not at fleet-file creation, because the
// Scan menu's New Session rotates fg while the menu itself is a bg context.
static LogStream* g_fleetPair = nullptr;
void syncSharePath() {
  static char last[48] = "";
  const char* cur = activeStream().path;
  if (strcmp(last, cur) == 0) return;
  strncpy(last, cur, sizeof(last) - 1);
  webshare::setLogPath(cur);
}

// Short-address 15.4 devices are only unique within a PAN, so key them by panId too
// (pan = 0 for every other source, which keeps their key source+MAC).
static uint16_t seenPan(const Detection& d) {
  return (d.source == (uint8_t)Source::Ieee802154 && !(d.flags & FLAG_154_EXTENDED)) ? d.panId : 0;
}
// Index of this device in the stream's table, or -1.
static int seenFind(const LogStream& st, const Detection& d) {
  uint16_t pan = seenPan(d);
  for (int i = 0; i < st.seenCount; i++)
    if (st.seen[i].source == d.source && st.seen[i].pan == pan && memcmp(st.seen[i].mac, d.mac, 6) == 0) return i;
  return -1;
}
// Evicted entries still inside a presence period: their lastseen lines are written by
// logNewDetections() after it closes the cycle's file handle (one handle per file at a time).
// Bounded; in the (extreme) overflow case the oldest victims' lines are skipped, never their rows.
static constexpr int EVICT_Q = 16;  // a PRESENT victim means 400 devices heard within DEPART_MS: rare
static SeenKey g_evicted[EVICT_Q];
static int     g_evictedN = 0;

// Insert a device; when the table is full, evict the least-recently-SEEN entry (a device that is
// still in range is refreshed every cycle, so it is never the victim). Never fails. The new entry is
// "due" (lastLogged = ms - RELOG_MS); the caller stamps lastLogged once its row is actually written.
static int seenInsert(LogStream& st, const Detection& d, uint32_t ms) {
  if (!st.seen) return -1;  // table allocation failed at boot: can't dedup, so don't log (never spam)
  int idx = st.seenCount;
  if (idx < MAX_SEEN) {
    st.seenCount++;
  } else {
    idx = 0;
    for (int i = 1; i < MAX_SEEN; i++)
      if ((uint32_t)(ms - st.seen[i].lastSeen) > (uint32_t)(ms - st.seen[idx].lastSeen)) idx = i;
    if (st.seen[idx].present && g_evictedN < EVICT_Q) g_evicted[g_evictedN++] = st.seen[idx];
  }
  SeenKey& k = st.seen[idx];
  k.source = d.source;
  k.pan = seenPan(d);
  memcpy(k.mac, d.mac, 6);
  k.lastSeen = k.firstSeen = ms;
  k.lastLogged = ms - RELOG_MS;
  k.rssiMax = d.rssi;
  k.srcType = srcTypeOf(srcTag(d));
  k.present = 1;
  st.uniqCount++;
  return idx;
}

// Delete leftover header-only session logs (no detections were ever written). Past boots
// created a file up front, so a card can accumulate many ~90-byte empties; sweep them on
// startup. A file with even one data row is larger than the header and is kept.
static void sweepEmptySessions() {
  const size_t emptyMax = strlen(kLogHeader) + 2;  // legacy .csv: header + CRLF, nothing else
  File dir = SD.open("/logs");
  if (!dir) return;
  char victims[16][48];
  int nv = 0;
  for (File e = dir.openNextFile(); e; e = dir.openNextFile()) {
    // .jsonl has no header, so an empty one is 0 bytes; .csv is header-only.
    String en = e.name();
    bool jl = en.endsWith(".jsonl");
    if (!e.isDirectory() && e.size() <= (jl ? 0 : emptyMax) && nv < 16) {
      String nm = en;                             // may be a full path or a bare basename
      int slash = nm.lastIndexOf('/');
      String base = slash >= 0 ? nm.substring(slash + 1) : nm;
      snprintf(victims[nv++], sizeof(victims[0]), "/logs/%s", base.c_str());
    }
    e.close();
  }
  dir.close();
  for (int i = 0; i < nv; i++) {
    if (SD.remove(victims[i])) Serial.printf("[CYD] removed empty session log %s\n", victims[i]);
  }
}

// Start a fresh per-boot session log under /logs/. Named by a boot counter so it works
// before the phone has synced wall-clock time; renamed to /logs/YYYYMMDD-HHMMSS.jsonl once
// time is known (renameSessionOnSync). The file itself is created lazily on the first
// logged detection (ensureLogFile), so idle boots leave no empty file behind. Rows still
// carry absolute epoch after sync.
// Shared by boot + "New Session" + the background stream: bump the persistent counter (monotonic
// across boots and new sessions, so names never repeat; the bg stream has its own counter), adopt
// the counter name, reset that stream's dedup, and re-arm the time-sync rename (named=false) so the
// next renameSessionOnSync() gives it a date-time name if time is known.
// Session files that ENDED this boot (New Session / bg toggle). They keep valid ms-since-boot, so the
// time-window export can still date them, and renameSessionOnSync() appends a timesync anchor to
// any that ended before the clock was known (else their epoch:0 rows could never be dated).
struct BootFile { char path[48]; char fileId[9]; bool anchored; bool named; uint32_t endMs; };   // named: has its date-time name; endMs: when it ended (boot clock)
static constexpr int BOOT_FILES = 16;   // fw 0.46.0: 8 -> 16, Stop then Start ends a file too
static BootFile g_bootFiles[BOOT_FILES];
static int g_bootFileN = 0;  // ring write count
static int fleetOldFiles(const char** out, int cap);   // with the fleet-file code below
static void rememberBootFile(const LogStream& st) {
  if (!st.started || !st.path[0]) return;
  BootFile& b = g_bootFiles[g_bootFileN++ % BOOT_FILES];
  snprintf(b.path, sizeof(b.path), "%s", st.path);
  memcpy(b.fileId, st.fileId, sizeof(b.fileId));
  b.anchored = st.named;  // a date-named file was created/renamed after sync (rows dated or anchored)
  b.named = st.named;
  b.endMs = millis();
}
int thisBootFiles(const char** out, int cap) {
  int n = 0;
  if (n < cap && g_fg.path[0]) out[n++] = g_fg.path;
  if (n < cap && g_bg.path[0]) out[n++] = g_bg.path;
  if (n < cap && g_fleetLog.path[0]) out[n++] = g_fleetLog.path;
  int have = g_bootFileN < BOOT_FILES ? g_bootFileN : BOOT_FILES;
  for (int i = 0; i < have && n < cap; i++) out[n++] = g_bootFiles[i].path;
  n += fleetOldFiles(out + n, cap - n);   // fleet files closed by a New Session (own ring: they need no anchoring)
  return n;
}

static void writeDepartures(LogStream& st, uint32_t ms, bool all);  // below, with the line writers
void beginSessionNamed(LogStream& st, bool bg) {
  writeDepartures(st, millis(), true);  // close out every presence period in the outgoing file
  rememberBootFile(st);
  if (!st.seen) {
    st.seen = (SeenKey*)calloc(MAX_SEEN, sizeof(SeenKey));
    if (!st.seen) Serial.printf("[CYD] %s seen table: out of memory (logging disabled)\n", bg ? "bg" : "fg");
  }
  Preferences p; p.begin("cydscan", false);
  const char* key = bg ? "bgcnt" : "bootcnt";
  uint32_t n = p.getULong(key, 0) + 1;
  p.putULong(key, n);
  p.end();
  snprintf(st.path, sizeof(st.path), bg ? "/logs/bg-%05lu.jsonl" : "/logs/sess-%05lu.jsonl", (unsigned long)n);
  st.named        = false;   // re-arm rename-on-sync
  st.started      = false;   // file is created lazily on the first row (ensureLogFile)
  st.fileId[0]    = 0;       // made when the file is created, or earlier by ownFileId() (STATUS, after the radios are up)
  snprintf(st.start, sizeof(st.start), "auto");   // the caller says boot / user
  st.seenCount    = 0;       // fresh per-session dedup
  st.uniqCount    = 0;
  st.rowCount     = 0;
  Serial.printf("[CYD] %s session log (created on first detection): %s\n", bg ? "bg" : "fg", st.path);
}

void openSession() {
  SD.mkdir("/logs");
  if (SD.exists("/scanlog.csv")) SD.remove("/scanlog.csv");  // retire the legacy single file (CSV era)
  sweepEmptySessions();
  beginSessionNamed(g_fg, false);
  snprintf(g_fg.start, sizeof(g_fg.start), "boot");
  resetFollow();          // a "following" judgement is per continuous trip
}

// Open the background stream's session (boot with bg on, and when bg is toggled on). A pending bg
// session that never wrote a row is reused rather than burning another counter value.
void openBgSession() {   // fw 0.46.0: the background scan logs to the one own stream too
  if (!g_sdOk || g_fg.path[0]) return;
  beginSessionNamed(g_fg, false);
}

void logScanStarting(bool wasActive) {
  if (wasActive || !g_sdOk) return;
  const bool had = g_fg.started;
  if (g_fg.started || !g_fg.path[0]) beginSessionNamed(g_fg, false);   // a file with no row yet is reused
  else g_fg.named = false;   // reused: take a current date-time name at the next sync check, not the one from hours ago
  if (had && fleet::role() == fleet::ROLE_LEADER) { g_fleetPair = &g_fg; fleetLogRotate(); }   // one scan = own + fleet file
  snprintf(g_fg.start, sizeof(g_fg.start), "user");
  syncSharePath();
  Serial.printf("[CYD] scan started: log %s\n", g_fg.path);
}

// Start a fresh session without rebooting (Scan menu / phone CMD "N"). fw 0.37.2: rotates BOTH the foreground and the
// background stream, so whatever is logged next -- now, or after a scan start / stop switches stream -- goes to a new
// file (before, a New Session during the background scan only rotated bg, and a scan started afterwards carried on in
// the old fg file). A stream whose current file was never created is already fresh and is kept (no counter burnt).
// The fleet file pairs with the stream that is logging now (the Scan menu's forceFg: the manual scan it opens next).
// The writer opens with FILE_APPEND and closes every cycle, so there is no handle to flush.
void startNewSession(bool forceFg) {
  (void)forceFg;   // fw 0.46.0: one own stream
  const bool had = g_fg.started;
  if (g_fg.started || !g_fg.path[0]) beginSessionNamed(g_fg, false);
  else g_fg.named = false;   // reused: a current date-time name at the next sync check
  snprintf(g_fg.start, sizeof(g_fg.start), "user");
  // The members' rows start a new fleet file too, but only when the own file really changed (fw 0.46.1): an own file
  // with no row is reused, and rotating the fleet file alone left the phone uploading the old one.
  if (had && fleet::role() == fleet::ROLE_LEADER) {
    g_fleetPair = &g_fg;
    fleetLogRotate();
  }
  resetFollow();
  enforceLogCap(false);   // rotation trigger: trim /logs/ to the cap (skipped while far under it)
  syncSharePath();
}

// Create the (empty) session file the first time a row needs writing. NDJSON has no header, but we
// write a one-line {"evt":"meta"} provenance anchor as the FIRST line (scan-analyzer tags each
// session with the scanner + sig-DB generation that produced it; readers skip it by its "evt" like
// the timesync anchor). No-op once created. Returns false if SD is unavailable or can't be opened.
static void writeSessionMeta(File& f, const LogStream& st);  // defined with FW_VERSION/DB_GEN below
// Give a stream its file_id if it has none yet. Normally made when the file is created, but the fleet file's meta can
// name the leader's own file (pair_file_id) before that file has written a row, so it may be made early; it stays.
static void makeFileId(LogStream& st) {
  if (st.fileId[0]) return;
  uint8_t b[4];
  esp_fill_random(b, sizeof(b));
  snprintf(st.fileId, sizeof(st.fileId), "%02x%02x%02x%02x", b[0], b[1], b[2], b[3]);
}
const char* ownFileId() { makeFileId(g_fg); return g_fg.fileId; }

bool ensureLogFile(LogStream& st) {
  if (st.started) return true;
  if (!g_sdOk || !st.path[0]) return false;
  // fw 0.48.0 backstop: FILE_WRITE truncates. A file already at this not-yet-created stream's name (another rename
  // took it) is never overwritten: this stream takes "<name>-b.jsonl" instead (a name no date parser treats as dated).
  if (SD.exists(st.path)) {
    char alt[48];
    const size_t n = strlen(st.path);
    if (n > 6 && n + 2 < sizeof(alt)) {
      snprintf(alt, sizeof(alt), "%.*s-b.jsonl", (int)(n - 6), st.path);
      Serial.printf("[CYD] log name %s already taken: using %s\n", st.path, alt);
      snprintf(st.path, sizeof(st.path), "%s", alt);
    }
    if (SD.exists(st.path)) return false;
  }
  File f = SD.open(st.path, FILE_WRITE);
  if (!f) return false;
  makeFileId(st);   // P6 item 6: the file's own random id, fixed for its life (survives the sync rename)
  writeSessionMeta(f, st);
  f.close();
  st.started = true;
  Serial.printf("[CYD] session log created: %s\n", st.path);
  return true;
}

// Once the phone provides wall-clock time, rename a boot-counter session file to a date-time name
// (fg: YYYYMMDD-HHMMSS.jsonl, bg: bg-YYYYMMDD-HHMMSS.jsonl). Runs once per session (even if the
// rename fails, it won't retry-spam).
static void renameStreamOnSync(LogStream& st, const char* prefix) {   // prefix: "" fg, "bg-", "fleet-"
  if (st.named || !st.path[0] || !g_sdOk || !timeHasSync()) return;
  time_t t = (time_t)epochLocal();
  struct tm tmv;
  gmtime_r(&t, &tmv);  // epoch is stored already-localized, so gmtime gives local fields
  char nn[48];
  snprintf(nn, sizeof(nn), "/logs/%s%04d%02d%02d-%02d%02d%02d.jsonl", prefix,
           tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
           tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
  if (SD.exists(nn)) { st.named = true; return; }  // name taken; keep the current one
  if (!st.started) {
    // File not created yet (no detections logged): just adopt the date-time name so the
    // file is born correctly named when the first row is written.
    strncpy(st.path, nn, sizeof(st.path) - 1);
    st.path[sizeof(st.path) - 1] = 0;
    Serial.printf("[CYD] session log will use %s\n", st.path);
  } else {
    // This file already holds pre-sync rows (epoch:0, ms = ms-since-boot). Append a one-line
    // timesync ANCHOR so a reader can backfill their real time: epoch = sync.epoch +
    // (row.ms - sync.ms)/1000 (same formula epochNow() uses; valid because it's one boot).
    // (Not the fleet file: its rows are members' lines on foreign clocks, each origin's own forwarded timesync dates them.)
    File mf;
    if (&st != &g_fleetLog) mf = openAppend(st.path);
    if (mf) {
      mf.printf("{\"epoch\":%lu,\"ms\":%lu,\"evt\":\"timesync\"}\n",
                (unsigned long)epochLocal(), (unsigned long)millis());
      mf.close();
    }
    if (SD.rename(st.path, nn)) {
      Serial.printf("[CYD] session log renamed %s -> %s\n", st.path, nn);
      strncpy(st.path, nn, sizeof(st.path) - 1);
      st.path[sizeof(st.path) - 1] = 0;
    }
  }
  st.named = true;
}
void renameSessionOnSync() {
  renameStreamOnSync(g_fg, "");
  renameStreamOnSync(g_bg, "bg-");
  renameStreamOnSync(g_fleetLog, "fleet-");
  if (g_sdOk && timeHasSync()) {  // earlier this-boot files that ended pre-sync: anchor them too
    int have = g_bootFileN < BOOT_FILES ? g_bootFileN : BOOT_FILES;
    for (int i = 0; i < have; i++) {
      BootFile& b = g_bootFiles[i];
      if (b.anchored) continue;
      b.anchored = true;
      if (!SD.exists(b.path)) continue;
      File mf = openAppend(b.path);
      if (!mf) continue;
      mf.printf("{\"epoch\":%lu,\"ms\":%lu,\"evt\":\"timesync\"}\n",
                (unsigned long)epochLocal(), (unsigned long)millis());
      mf.close();
      Serial.printf("[CYD] timesync anchor appended to earlier session %s\n", b.path);
    }
    // fw 0.48.0: a file that ended before its rename ran (a 2 s scan while a phone transfer held the sync check off) kept
    // its sess-NNNNN / bg-NNNNN name for good. Rename it now, like the live file (its anchor was appended above).
    // Named by when the file ENDED (not now): the stream's next file began after that, so names keep increasing within
    // the stream, which the export's name skip (logfilter nameSkip) relies on. Never a live stream's name; a taken name
    // steps one second earlier (up to 30 tries). An Explore-held file waits (its hold is by path).
    for (int i = 0; i < have; i++) {
      BootFile& b = g_bootFiles[i];
      if (b.named) continue;
      if (!SD.exists(b.path)) { b.named = true; continue; }
      if (hostui::exploreHolds(b.path)) continue;                // retried on the next sync check
      const char* base = strrchr(b.path, '/');
      const char* prefix = (base && !strncmp(base + 1, "bg-", 3)) ? "bg-" : "";
      const uint32_t agoS = (millis() - b.endMs) / 1000;
      const uint32_t now = epochLocal();
      if (now <= agoS) { b.named = true; continue; }
      char nn[48];
      bool done = false;
      for (uint32_t back = 0; back < 30 && !done; back++) {
        time_t t = (time_t)(now - agoS - back);
        struct tm tmv;
        gmtime_r(&t, &tmv);
        snprintf(nn, sizeof(nn), "/logs/%s%04d%02d%02d-%02d%02d%02d.jsonl", prefix, tmv.tm_year + 1900, tmv.tm_mon + 1,
                 tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
        if (!strcasecmp(nn, g_fg.path) || !strcasecmp(nn, g_bg.path) || !strcasecmp(nn, g_fleetLog.path) || SD.exists(nn))
          continue;
        done = true;
      }
      b.named = true;                                            // one try per file: a failed rename keeps its name
      if (!done || !SD.rename(b.path, nn)) continue;
      Serial.printf("[CYD] earlier session renamed %s -> %s\n", b.path, nn);
      snprintf(b.path, sizeof(b.path), "%s", nn);
    }
  }
  syncSharePath();
}

static void reseedDbIfNeeded() {
  Preferences p;
  p.begin("cydscan", false);
  uint32_t gen = p.getULong("dbgen", 0);
  if (gen != DB_GEN) {
    if (SD.exists("/signatures.csv")) SD.remove("/signatures.csv");
    p.putULong("dbgen", DB_GEN);
    Serial.printf("[CYD] DB reseed (gen %lu -> %lu); signatures.csv rewritten from firmware\n",
                  (unsigned long)gen, (unsigned long)DB_GEN);
  }
  p.end();
}

// Stable per-unit scanner id: the 48-bit factory eFuse MAC as 12 lowercase hex chars (computed once).
// Globally unique and constant across reflashes. OPAQUE — this is the BASE MAC, so it won't equal any
// scanned `mac` row (the BLE/Wi-Fi interface MACs derive from it with offsets). First-party: the
// owner's own device, not bystander data.
const char* scannerIdHex() {
  static char id[13] = {0};
  if (!id[0]) {
    uint64_t mac = ESP.getEfuseMac();
    snprintf(id, sizeof(id), "%04x%08x", (unsigned)(uint16_t)(mac >> 32), (unsigned)(uint32_t)mac);
  }
  return id;
}

const char* scannerName() {
  static char nm[24] = {0};
  if (!nm[0]) {
    static const char kCons[] = "BDFGHKLMNPRSTVZ";  // 15 (no C/J/Q/W/X/Y: unambiguous when read aloud)
    static const char kVow[]  = "AEIOU";
    uint64_t mac = ESP.getEfuseMac();
    uint32_t h = 2166136261u;                       // FNV-1a over the 6 MAC bytes
    for (int i = 0; i < 6; i++) h = (h ^ (uint8_t)(mac >> (8 * i))) * 16777619u;
    char w[7];
    for (int i = 0; i < 3; i++) {                   // 3 consonant-vowel syllables: 75^3 = 421,875 words
      w[2 * i]     = kCons[h % 15]; h /= 15;
      w[2 * i + 1] = kVow[h % 5];   h /= 5;
    }
    w[6] = 0;
    snprintf(nm, sizeof(nm), "CFLO-%s-%s", hostboard::boardTag(), w);
  }
  return nm;
}

// Provenance anchor written as the first line of every session stream (see ensureLogFile). scanner_name
// = scannerName() (the advertised unit name; scanner_id stays the stable key).
// P6 item 1: + fleet_role while a fleet role is set, and fleet_id / fleet_leader while in a fleet session. A client
// that joins after the file was created gets them from its "join" evt line instead.
// P6 item 6: + "stream":"fleet" on the leader's fleet file, and "file_id" (the file's random id) last on every stream.
static void writeSessionMeta(File& f, const LogStream& st) {
  f.printf("{\"evt\":\"meta\",\"scanner_id\":\"%s\",\"scanner_name\":\"%s\",\"fw\":\"%s\",\"db_gen\":%lu",
           scannerIdHex(), scannerName(), FW_VERSION, (unsigned long)DB_GEN);
  if (&st == &g_fleetLog) {
    f.print(",\"stream\":\"fleet\"");
    // .cflo (docs/cflo-format.md §5): the leader's own file this fleet file was started beside (the stream New Session
    // rotated with it, else the active one), so a reader can pair them exactly. The fleet file does not rotate on a
    // later fg/bg context change, so it can run beside more than one own file; it names only the first.
    LogStream& own = g_fleetPair ? *g_fleetPair : activeStream();
    makeFileId(own);
    f.printf(",\"pair_file_id\":\"%s\"", own.fileId);
  }
  if (fleet::role() != fleet::ROLE_OFF) {
    f.printf(",\"fleet_role\":\"%s\"", fleet::role() == fleet::ROLE_LEADER ? "leader" : "client");
    char id[17], leader[13];
    if (fleet::fleetIdent(id, leader)) f.printf(",\"fleet_id\":\"%s\",\"fleet_leader\":\"%s\"", id, leader);
  }
  if (&st != &g_fleetLog && st.start[0]) f.printf(",\"start\":\"%s\"", st.start);   // fw 0.46.0: boot / user / auto
  if (st.fileId[0]) f.printf(",\"file_id\":\"%s\"", st.fileId);
  f.print("}\n");
}

void initSD() {
  g_sdOk = hostboard::sdBegin();  // board-specific SPI pins + SD.begin()
  if (!g_sdOk) { Serial.println("[CYD] SD unavailable - logging disabled"); return; }
  reseedDbIfNeeded();  // delete an outdated /signatures.csv so sigdb::begin() re-seeds it
  openSession();       // create this boot's /logs/sess-NNNNN.jsonl (renamed on time sync)
  enforceLogCap(true); // rotation trigger: boot (always scans: measures the total)
  syncSharePath();
  Serial.println("[CYD] SD ready");
}

// Append to an NDJSON line buffer. snprintf returns the would-be length, so a plain
// "n += snprintf(ln+n, sizeof-n, ...)" chain underflows once n passes the buffer; instead
// any truncation parks n at cap+1 (sticky), which the caller treats as "drop this line".
static void lnAppend(char* ln, int& n, const char* fmt, ...) __attribute__((format(printf, 3, 4)));
static void lnAppend(char* ln, int& n, const char* fmt, ...) {
  if (n > (int)LOG_LINE) return;  // already overflowed
  va_list ap; va_start(ap, fmt);
  int w = vsnprintf(ln + n, LOG_LINE - n, fmt, ap);
  va_end(ap);
  if (w < 0 || n + w >= (int)LOG_LINE) n = (int)LOG_LINE + 1;
  else n += w;
}

// Scanner position for a log line: ,"lat":..,"lon":.. when any fix exists, plus ,"fix_age":<s> when that
// fix is HELD (no live source; the last known one is reused) or the fix in use is > 10 s old (e.g. a
// phone between sparse updates), so readers can tell an inferred position from a live one. Omitted
// entirely with no fix ever.
static void appendPos(char* ln, int& n) {
  PosFix f = posSnapshot();  // one snapshot: lat, lon and fix_age always describe the same fix
  if (!f.src || !isfinite(f.lat) || !isfinite(f.lon)) return;
  lnAppend(ln, n, ",\"lat\":%.6f,\"lon\":%.6f", f.lat, f.lon);
  if (f.aged) lnAppend(ln, n, ",\"fix_age\":%lu", (unsigned long)(f.ageMs / 1000));
  // P6 item 4: whose fix this is. "fleet" = the leader's shared position (a client), or a member's GPS (a leader).
  if (f.from) lnAppend(ln, n, ",\"pos_src\":\"%s\"", f.from == 1 ? "phone" : f.from == 2 ? "gps" : "fleet");
}

int logNewDetections() {
  int n = 0;
  LogStream& st = activeStream();  // headless bg cycle -> bg stream; on-screen scan -> fg stream
  if (bgCtx() && !st.path[0]) openBgSession();
  File f;  // opened lazily on the first new detection so idle boots write no file
  uint32_t ms = millis();
  uint32_t epoch = epochLocal();
  for (int i = 0; i < g_detCount; i++) {
    if (!(g_detVia[i] & 1)) continue;   // fleet: a member's row is logged on ITS card, never twice (docs §9.5)
    const Detection& d = g_dets[i];
    int si = seenFind(st, d);
    if (si >= 0) {
      SeenKey& k = st.seen[si];
      if (!k.present) { k.present = 1; k.firstSeen = ms; k.rssiMax = d.rssi; }  // back: new presence period
      else if (d.rssi > k.rssiMax) k.rssiMax = d.rssi;
      k.lastSeen = ms;
      if (ms - k.lastLogged < RELOG_MS) continue;  // logged recently: no new row yet
    } else {                                                  // (else: a due re-sighting row)
      si = seenInsert(st, d, ms);
      if (si < 0) continue;
      n++;  // "new" = first sighting this session
    }
    if (!f && ensureLogFile(st)) f = openAppend(st.path);
    if (!f) continue;
    char safe[97];  // escaped name (32 B name, worst case \uXXXX per byte truncates safely)
    jsonEscape(safe, sizeof(safe), d.name);
    const sigdb::ScoreResult& sc = g_score[i];
    char sig[49];
    jsonEscape(sig, sizeof(sig), detLabel(i));
    char flagStr[64]; flagTokens(d.flags, flagStr, sizeof(flagStr));
    char panStr[5]; panStr[0] = 0;  // hex PAN, 802.15.4 only
    if (d.source == (uint8_t)Source::Ieee802154 && d.panId) snprintf(panStr, sizeof(panStr), "%04X", d.panId);
    char uuidStr[33]; uuidStr[0] = 0;
    for (int k = 0; k < 16; k++)
      if (d.svc[k]) { for (int j = 0; j < 16; j++) sprintf(uuidStr + j * 2, "%02X", d.svc[j]); break; }
    // Whitelist state of this device, looked up per-group by MAC (buildGroups() ran this
    // cycle). Stamped into the log so downstream tools can filter muted detections.
    bool wl = false;
    for (int k = 0; k < g_groupCount; k++)
      if (memcmp(g_groups[k].mac, d.mac, 6) == 0) { wl = g_groups[k].whitelisted; break; }
    // One NDJSON object per line; optional keys are omitted when blank. Worst case (every
    // optional key + a fully escaped name): ~60 B fixed/numeric + 96 name + 48 sig + 32 uuid
    // + key text ~ 440-480 B, inside the 512 B buffer. lnAppend() is overflow-proof anyway.
    char ln[LOG_LINE];
    int n2 = 0;
    lnAppend(ln, n2, "{\"epoch\":%lu,\"ms\":%lu", (unsigned long)epoch, (unsigned long)ms);
    appendPos(ln, n2);
    lnAppend(ln, n2,
             ",\"src\":\"%s\",\"mac\":\"%02X:%02X:%02X:%02X:%02X:%02X\",\"rssi\":%d,\"ch\":%d",
             srcTag(d), d.mac[0], d.mac[1], d.mac[2], d.mac[3], d.mac[4], d.mac[5],
             d.rssi, d.channel);
    if (d.flags & FLAG_WIFI_DATA_CLIENT)  // the AP this associated client talks to (v11)
      lnAppend(ln, n2, ",\"bssid\":\"%02X:%02X:%02X:%02X:%02X:%02X\"",
               d.bssid[0], d.bssid[1], d.bssid[2], d.bssid[3], d.bssid[4], d.bssid[5]);
    if (d.ie_hash)   lnAppend(ln, n2, ",\"ie\":\"%08lX\"", (unsigned long)d.ie_hash);
    if (d.companyId) lnAppend(ln, n2, ",\"cid\":\"%04X\"", d.companyId);
    if (uuidStr[0])  lnAppend(ln, n2, ",\"uuid\":\"%s\"", uuidStr);
    if (panStr[0])   lnAppend(ln, n2, ",\"pan\":\"%s\"", panStr);
    if (safe[0])     lnAppend(ln, n2, ",\"name\":\"%s\"", safe);
    if (safe[0] && (d.flags & FLAG_BLE_NAME_CACHED)) lnAppend(ln, n2, ",\"nc\":1");   // the C5 filled the name from its advert-name cache
    lnAppend(ln, n2, ",\"score\":%d,\"tier\":\"%s\"", sc.score, sigdb::tierName(sc.tier));
    if (sig[0])      lnAppend(ln, n2, ",\"sig\":\"%s\"", sig);
    if (flagStr[0])  lnAppend(ln, n2, ",\"flags\":\"%s\"", flagStr);
    lnAppend(ln, n2, ",\"wl\":%d", wl ? 1 : 0);
    if (n2 > (int)LOG_LINE - 2) continue;  // can't close the object in-buffer: drop the row, never write truncated JSON
    ln[n2++] = '}'; ln[n2++] = '\n';
    if (f.write((const uint8_t*)ln, n2) != (size_t)n2) continue;  // not written: stays due, retried next cycle
    st.seen[si].lastLogged = ms;
    st.rowCount++;
  }
  if (f) f.close();
  // Departure lines: LRU victims from this cycle, then devices quiet for DEPART_MS -- in BOTH streams
  // (the inactive stream's devices go quiet too and are closed out into its own file).
  writeDepartures(st, ms, false);
  LogStream& other = (&st == &g_fg) ? g_bg : g_fg;
  if (other.seenCount) writeDepartures(other, ms, false);
  return n;
}

// One {"evt":"lastseen"} line for a presence period (see DEPART_MS in host_log.h).
static void lastSeenLine(File& f, const SeenKey& k, uint32_t epoch, uint32_t ms) {
  static const char* const kTag[] = {"2.4", "5G", "BLE", "PRB", "154"};
  char ln[LOG_LINE];
  int n = 0;
  lnAppend(ln, n, "{\"epoch\":%lu,\"ms\":%lu", (unsigned long)epoch, (unsigned long)ms);
  appendPos(ln, n);
  lnAppend(ln, n, ",\"evt\":\"lastseen\",\"src\":\"%s\",\"mac\":\"%02X:%02X:%02X:%02X:%02X:%02X\"",
           kTag[k.srcType < 5 ? k.srcType : 0], k.mac[0], k.mac[1], k.mac[2], k.mac[3], k.mac[4], k.mac[5]);
  if (k.source == (uint8_t)Source::Ieee802154 && k.pan) lnAppend(ln, n, ",\"pan\":\"%04X\"", k.pan);
  lnAppend(ln, n, ",\"first_ms\":%lu,\"last_ms\":%lu,\"rssi_max\":%d}\n",
           (unsigned long)k.firstSeen, (unsigned long)k.lastSeen, (int)k.rssiMax);
  if (n <= (int)LOG_LINE) f.write((const uint8_t*)ln, n);
}

// Close out presence periods in `st`: the queued LRU victims (active stream only), plus every present
// entry quiet for >= DEPART_MS -- or ALL present entries when `all` (session end).
static void writeDepartures(LogStream& st, uint32_t ms, bool all) {
  bool evict = (&st == &activeStream()) && g_evictedN > 0;
  bool any = evict;
  for (int i = 0; i < st.seenCount && !any; i++)
    if (st.seen[i].present && (all || ms - st.seen[i].lastSeen >= DEPART_MS)) any = true;
  if (!any) return;
  if (!g_sdOk || !st.path[0] || !ensureLogFile(st)) { if (evict) g_evictedN = 0; return; }
  File f = openAppend(st.path);
  if (!f) { if (evict) g_evictedN = 0; return; }
  uint32_t epoch = epochLocal();
  if (evict) {
    for (int i = 0; i < g_evictedN; i++) lastSeenLine(f, g_evicted[i], epoch, ms);
    g_evictedN = 0;
  }
  for (int i = 0; i < st.seenCount; i++) {
    SeenKey& k = st.seen[i];
    if (!k.present || !(all || ms - k.lastSeen >= DEPART_MS)) continue;
    lastSeenLine(f, k, epoch, ms);
    k.present = 0;
  }
  f.close();
}

// Append one event line to the current session log:
//   {"epoch":..,"ms":..,["lat":..,"lon":..,]"evt":"deauth"|"eviltwin","count":N[,"macs":"..","enc":"..","rssis":"..","ssid":..[,"alert":0]]}
// For "eviltwin" we also name the suspect SSID + its BSSIDs (comma-joined, up to EVIL_MAX_BSSID),
// pulled from the live detections that currently carry FLAG_WIFI_EVILTWIN, so the map/log identifies
// the culprit APs instead of a bare count. "deauth" names its sender (appendDeauth). No "mac" key, so the Explore row parser skips it; the web Map renders it as a pin.
// Per-device "rid" and "follow" event lines have their own writers below (logRidEvents / logFollowEvents).
// Who sent the burst (link v13): the busiest sender in full, the rest in `others`. `count` stays the 1 s peak;
// `total` is every frame in the burst. Sender addresses are as received and can be forged.
static void appendDeauth(char* ln, int& n, const link_protocol::DeauthInfo& di) {
  lnAppend(ln, n, ",\"total\":%u,\"bcast\":%u", (unsigned)di.total, (unsigned)di.bcast);
  int top = -1;
  for (int i = 0; i < di.n; i++) if (top < 0 || di.senders[i].count > di.senders[top].count) top = i;
  if (top < 0) return;
  const link_protocol::DeauthSender& s = di.senders[top];
  auto mac = [&](const char* key, const uint8_t* m) {
    lnAppend(ln, n, ",\"%s\":\"%02X:%02X:%02X:%02X:%02X:%02X\"", key, m[0], m[1], m[2], m[3], m[4], m[5]);
  };
  mac("from", s.src); mac("to", s.dst); mac("bssid", s.bssid);
  lnAppend(ln, n, ",\"from_n\":%u,\"ch\":%u,\"reason\":%u,\"kind\":\"%s\",\"rssi\":%d", (unsigned)s.count, (unsigned)s.channel,
           (unsigned)s.reason, s.subtype == 10 ? "disassoc" : "deauth", (int)s.rssi);
  int emitted = 0;
  for (int i = 0; i < di.n; i++) {
    if (i == top) continue;
    const uint8_t* m = di.senders[i].src;
    lnAppend(ln, n, "%s{\"mac\":\"%02X:%02X:%02X:%02X:%02X:%02X\",\"frames\":%u}", emitted ? "," : ",\"others\":[", m[0], m[1], m[2], m[3], m[4], m[5],
             (unsigned)di.senders[i].count);
    emitted++;
  }
  if (emitted) lnAppend(ln, n, "]");
}

// "eviltwin" (fw 0.43.0): one line per flagged SSID among this unit's own rows, so "ssid", "macs", "enc", "rssis" and
// "alert" all describe the same network. With no flagged own row (the C5 counted one we never received), one bare line.
static void logEvilTwin(File& f, int count) {
  static constexpr int EVIL_MAX_BSSID = 8, EVIL_MAX_SSID = 4;
  bool done[MAX_DET] = {};
  int lines = 0;
  for (int i = 0; i < g_detCount && lines < EVIL_MAX_SSID; i++) {
    if (done[i] || !(g_detVia[i] & 1) || !(g_dets[i].flags & FLAG_WIFI_EVILTWIN)) continue;   // own BSSIDs only
    char ln[LOG_LINE];
    int n = 0;
    lnAppend(ln, n, "{\"epoch\":%lu,\"ms\":%lu", (unsigned long)epochLocal(), (unsigned long)millis());
    appendPos(ln, n);
    lnAppend(ln, n, ",\"evt\":\"eviltwin\",\"count\":%d", count);
    int idx[EVIL_MAX_BSSID], k = 0;
    for (int j = i; j < g_detCount; j++) {
      if (done[j] || !(g_detVia[j] & 1) || !(g_dets[j].flags & FLAG_WIFI_EVILTWIN) ||
          strncmp(g_dets[j].name, g_dets[i].name, sizeof(g_dets[i].name)) != 0) continue;
      done[j] = true;
      if (k < EVIL_MAX_BSSID) idx[k++] = j;
    }
    lnAppend(ln, n, ",\"macs\":\"");
    for (int a = 0; a < k; a++) {
      const uint8_t* m = g_dets[idx[a]].mac;
      lnAppend(ln, n, "%s%02X:%02X:%02X:%02X:%02X:%02X", a ? "," : "", m[0], m[1], m[2], m[3], m[4], m[5]);
    }
    lnAppend(ln, n, "\"");
    // Each BSSID's encryption class in "macs" order: open / wep / wpa (WPA, WPA2, WPA3, OWE), "/"-joined if several,
    // "?" from an older C5; then its RSSI. Both are extras: dropped if the line wouldn't fit (the SSID is the AP
    // owner's choice and can escape to 96 bytes), never the line itself.
    char enc[8 * 14 + 1], rs[8 * 5 + 1];
    int en = 0, rn = 0;
    for (int a = 0; a < k; a++) {
      const uint16_t fl = g_dets[idx[a]].flags;
      if (a) en += snprintf(enc + en, sizeof(enc) - en, ",");
      int start = en;
      if (fl & FLAG_WIFI_ENC_OPEN) en += snprintf(enc + en, sizeof(enc) - en, "%sopen", en > start ? "/" : "");
      if (fl & FLAG_WIFI_ENC_WEP)  en += snprintf(enc + en, sizeof(enc) - en, "%swep",  en > start ? "/" : "");
      if (fl & FLAG_WIFI_ENC_SEC)  en += snprintf(enc + en, sizeof(enc) - en, "%swpa",  en > start ? "/" : "");
      if (en == start) en += snprintf(enc + en, sizeof(enc) - en, "?");
      rn += snprintf(rs + rn, sizeof(rs) - rn, "%s%d", a ? "," : "", (int)g_dets[idx[a]].rssi);
    }
    char ssid[97] = {0};
    if (g_dets[i].name[0]) jsonEscape(ssid, sizeof(ssid), g_dets[i].name);
    const int tail = (ssid[0] ? (int)strlen(ssid) + 10 : 0) + 10 + 3;   // ssid + "alert":0 + the close
    if (n + en + 9 + tail <= (int)LOG_LINE) lnAppend(ln, n, ",\"enc\":\"%s\"", enc);
    if (n + rn + 11 + tail <= (int)LOG_LINE) lnAppend(ln, n, ",\"rssis\":\"%s\"", rs);
    if (ssid[0]) lnAppend(ln, n, ",\"ssid\":\"%s\"", ssid);
    if (evilQuiet(i)) lnAppend(ln, n, ",\"alert\":0");   // logged, but the quiet filter held this SSID's alert back
    lnAppend(ln, n, "}\n");
    if (n <= (int)LOG_LINE) f.write((const uint8_t*)ln, n);
    lines++;
  }
  if (!lines) {
    char ln[LOG_LINE];
    int n = 0;
    lnAppend(ln, n, "{\"epoch\":%lu,\"ms\":%lu", (unsigned long)epochLocal(), (unsigned long)millis());
    appendPos(ln, n);
    lnAppend(ln, n, ",\"evt\":\"eviltwin\",\"count\":%d}\n", count);
    if (n <= (int)LOG_LINE) f.write((const uint8_t*)ln, n);
  }
}

void logEvent(const char* evt, int count) {
  LogStream& st = activeStream();
  if (bgCtx() && !st.path[0]) openBgSession();
  if (!ensureLogFile(st)) return;
  File f = openAppend(st.path);
  if (!f) return;
  if (!strcmp(evt, "eviltwin")) { logEvilTwin(f, count); f.close(); return; }
  char ln[LOG_LINE];
  int n = 0;
  lnAppend(ln, n, "{\"epoch\":%lu,\"ms\":%lu", (unsigned long)epochLocal(), (unsigned long)millis());
  appendPos(ln, n);
  lnAppend(ln, n, ",\"evt\":\"%s\",\"count\":%d", evt, count);
  if (!strcmp(evt, "deauth") && g_deauthInfo.total) appendDeauth(ln, n, g_deauthInfo);
  lnAppend(ln, n, "}\n");
  if (n <= (int)LOG_LINE) f.write((const uint8_t*)ln, n);
  f.close();
}

// Audit line for a change the PHONE made to device config / card files (SEC-H3, docs/ble-auth.md):
//   {"epoch":..,"ms":..,["lat":..,"lon":..,]"evt":"phonecfg","op":"upload|delete|rename|mkdir|wladd|wlrm|reload|rekey"
//    [,"path":"..."[,"to":"..."]]}   (rename = path + to; path omitted when not applicable)
// Written to the active stream so the scan log records who-changed-what alongside the sightings.
void logPhoneCfg(const char* op, const char* path, const char* to) {
  LogStream& st = activeStream();
  if (bgCtx() && !st.path[0]) openBgSession();
  if (!g_sdOk || !ensureLogFile(st)) return;
  File f = openAppend(st.path);
  if (!f) return;
  char ln[LOG_LINE];
  int n = 0;
  lnAppend(ln, n, "{\"epoch\":%lu,\"ms\":%lu", (unsigned long)epochLocal(), (unsigned long)millis());
  appendPos(ln, n);
  lnAppend(ln, n, ",\"evt\":\"phonecfg\",\"op\":\"%s\"", op);
  char esc[200];
  if (path && path[0]) { jsonEscape(esc, sizeof(esc), path); lnAppend(ln, n, ",\"path\":\"%s\"", esc); }
  if (to && to[0])     { jsonEscape(esc, sizeof(esc), to);   lnAppend(ln, n, ",\"to\":\"%s\"", esc); }
  if (n <= (int)LOG_LINE - 2) {  // room to close the object; else drop (never write truncated JSON)
    lnAppend(ln, n, "}\n");
    if (n <= (int)LOG_LINE) f.write((const uint8_t*)ln, n);
  }
  f.close();
}

// {"epoch":..,"ms":..,["lat":..,"lon":..,]"evt":"phoneble","on":1|0[,"why":".."]} -- the connected phone took over this
// unit's BLE scan (on:1) or gave it back (on:0; why = screen (the phone went to the background / screen off), silent (no
// frame for 15 s), phone (disconnected), setting (turned off)). Written when the plan sent to the C5 changes
// (phone_rows.cpp adjustPlan), so a reader knows when this unit's own BLE rows stop / restart (scan-analyzer 2026-11-29).
void logPhoneBle(bool on, const char* why) {
  LogStream& st = activeStream();
  if (bgCtx() && !st.path[0]) openBgSession();
  if (!g_sdOk || !ensureLogFile(st)) return;
  File f = openAppend(st.path);
  if (!f) return;
  char ln[LOG_LINE];
  int n = 0;
  lnAppend(ln, n, "{\"epoch\":%lu,\"ms\":%lu", (unsigned long)epochLocal(), (unsigned long)millis());
  appendPos(ln, n);
  lnAppend(ln, n, ",\"evt\":\"phoneble\",\"on\":%d", on ? 1 : 0);
  if (why && why[0]) lnAppend(ln, n, ",\"why\":\"%s\"", why);   // fixed ASCII words, no escaping needed
  if (n <= (int)LOG_LINE - 2) {
    lnAppend(ln, n, "}\n");
    if (n <= (int)LOG_LINE) f.write((const uint8_t*)ln, n);
  }
  f.close();
}

// {"epoch":..,"ms":..,["lat":..,"lon":..,]"evt":"fleet","op":"..","role":"client|leader"} -- fleet mode transitions
// (docs/fleet-mode.md §9.5). scan-analyzer needs it to explain a role-limited client file.
static void appendActiveLine(const char* ln, int n) {
  LogStream& st = activeStream();
  if (bgCtx() && !st.path[0]) openBgSession();
  if (!g_sdOk || !ensureLogFile(st)) return;
  File f = openAppend(st.path);
  if (!f) return;
  f.write((const uint8_t*)ln, n);
  f.close();
}

void logFleetEvent(const char* op, const char* role, const fleet::EventInfo* x) {
  char ln[LOG_LINE];
  int n = 0;
  lnAppend(ln, n, "{\"epoch\":%lu,\"ms\":%lu", (unsigned long)epochLocal(), (unsigned long)millis());
  appendPos(ln, n);
  lnAppend(ln, n, ",\"evt\":\"fleet\",\"op\":\"%s\",\"role\":\"%s\"", op,
           role ? role : fleet::role() == fleet::ROLE_LEADER ? "leader" : "client");
  char id[17], leader[13];
  if (fleet::fleetIdent(id, leader)) lnAppend(ln, n, ",\"fleet_id\":\"%s\",\"fleet_leader\":\"%s\"", id, leader);
  if (x) {
    if (x->peer[0]) lnAppend(ln, n, ",\"peer\":\"%s\"", x->peer);
    if (x->peerName[0]) { char esc[6 * 20 + 1]; jsonEscape(esc, sizeof(esc), x->peerName); lnAppend(ln, n, ",\"peer_name\":\"%s\"", esc); }
    if (x->slot >= 0) lnAppend(ln, n, ",\"slot\":%d", x->slot);
    if (x->n >= 0) lnAppend(ln, n, ",\"n\":%d", x->n);
  }
  if (!strcmp(op, "plan") || !strcmp(op, "start")) {   // not on a client join: its Plan arrives right after
    char plan[48]; fleet::planString(plan, sizeof(plan));
    lnAppend(ln, n, ",\"plan\":\"%s\"", plan);
  }
  if (n > (int)LOG_LINE - 2) return;   // no room to close the object: drop (never write truncated JSON)
  lnAppend(ln, n, "}\n");
  if (n > (int)LOG_LINE) return;
  // Mid-transfer: keep the line (its own epoch/ms) for after -- except radio_fail, which a reboot follows at once.
  if (g_xferDepth && strcmp(op, "radio_fail")) {
    if (!g_xferDefer) g_xferDefer = (char*)malloc(XFER_DEFER_MAX * LOG_LINE);
    if (!g_xferDefer || g_xferDeferN >= XFER_DEFER_MAX) { g_xferDeferDropped++; return; }
    memcpy(g_xferDefer + g_xferDeferN * LOG_LINE, ln, n);
    g_xferDeferLen[g_xferDeferN++] = (uint16_t)n;
    return;
  }
  appendActiveLine(ln, n);
}

// Log one "rid" event line per Remote-ID emitter, rate-limited per MAC to once per EVENT_LOG_GAP_MS.
//   {"epoch":..,"ms":..,["lat":..,"lon":..,]"evt":"rid","mac":"..",["uas":..,"dlat":..,"dlon":..,"h":..,
//    "alt":..,"spd":..,"hdg":..,"olat":..,"olon":..,"oid":..]}  (unknown fields omitted)
// Worst case (two 20-char strings escaping to ~120 B each) stays inside LOG_LINE; lnAppend is overflow-safe.
void logRidEvents() {
  static uint8_t  ringMac[MAX_RID][6];
  static uint32_t ringLast[MAX_RID];
  static bool     ringUsed[MAX_RID];
  static int      ringNext = 0;
  uint32_t now = millis();
  for (int i = 0; i < g_ridStoreCount; i++) {
    if (!(g_ridVia[i] & 1)) continue;   // a member's Remote-ID is logged by that member
    const RemoteId& r = g_rids[i];
    int slot = -1;
    for (int k = 0; k < MAX_RID; k++)
      if (ringUsed[k] && memcmp(ringMac[k], r.mac, 6) == 0) { slot = k; break; }
    if (slot >= 0 && now - ringLast[slot] < EVENT_LOG_GAP_MS) continue;
    if (slot < 0) {  // first sighting: take the next ring slot (round-robin eviction)
      slot = ringNext; ringNext = (ringNext + 1) % MAX_RID;
      memcpy(ringMac[slot], r.mac, 6); ringUsed[slot] = true;
    }
    ringLast[slot] = now;

    LogStream& st = activeStream();
    if (bgCtx() && !st.path[0]) openBgSession();
    if (!ensureLogFile(st)) return;
    File f = openAppend(st.path);
    if (!f) return;
    char uas[LOG_ID_ESC], oid[LOG_ID_ESC];
    jsonEscape(uas, sizeof(uas), r.uasId);
    jsonEscape(oid, sizeof(oid), r.operatorId);
    char ln[LOG_LINE];
    int n = 0;
    lnAppend(ln, n, "{\"epoch\":%lu,\"ms\":%lu", (unsigned long)epochLocal(), (unsigned long)millis());
    appendPos(ln, n);
    lnAppend(ln, n, ",\"evt\":\"rid\",\"mac\":\"%02X:%02X:%02X:%02X:%02X:%02X\"",
             r.mac[0], r.mac[1], r.mac[2], r.mac[3], r.mac[4], r.mac[5]);
    if (uas[0]) lnAppend(ln, n, ",\"uas\":\"%s\"", uas);
    if (r.droneLat != RID_LL_UNK || r.droneLon != RID_LL_UNK)
      lnAppend(ln, n, ",\"dlat\":%.6f,\"dlon\":%.6f", r.droneLat / 1e7, r.droneLon / 1e7);
    if (r.heightM != RID_ALT_UNK) lnAppend(ln, n, ",\"h\":%d", r.heightM);
    if (r.altGeoM != RID_ALT_UNK) lnAppend(ln, n, ",\"alt\":%d", r.altGeoM);
    if (r.headingDeg != RID_HDG_UNK)
      lnAppend(ln, n, ",\"spd\":%.1f,\"hdg\":%u", r.speedCms / 100.0, (unsigned)r.headingDeg);
    if (r.operatorLat != RID_LL_UNK || r.operatorLon != RID_LL_UNK)
      lnAppend(ln, n, ",\"olat\":%.6f,\"olon\":%.6f", r.operatorLat / 1e7, r.operatorLon / 1e7);
    if (oid[0]) lnAppend(ln, n, ",\"oid\":\"%s\"", oid);
    if (n <= (int)LOG_LINE - 2) {  // room to close the object; else drop (never write truncated JSON)
      lnAppend(ln, n, "}\n");
      if (n <= (int)LOG_LINE) f.write((const uint8_t*)ln, n);
    }
    f.close();
  }
}

// One "devinfo" line per device per log file (keyed by the active stream's file_id), again when its fields change:
//   {"epoch":..,"ms":..,["lat":..,"lon":..,]"evt":"devinfo","src":"BLE","mac":"..","at":"public|static","rssi":N,
//    "rd":"n,a,m,o,f,h"[,"name":..][,"app":N][,"mfr":..][,"model":..][,"fw":..][,"hw":..][,"nw":1][,"auth":1]}
// rd = the fields the C5 attempted (n name, a appearance, m maker, o model, f firmware, h hardware); a name skipped
// for privacy counts as attempted, with nw:1. Strings are printable ASCII, at most 31/23/23/15/15 chars (struct size - NUL).
// Only this unit's own C5 results (requestScan fills devinfo from its own link).
void logDevInfoEvents() {
  const int cap = devinfo::capacity();
  if (!cap) return;
  LogStream& st = activeStream();
  makeFileId(st);
  const uint32_t fid = (uint32_t)strtoul(st.fileId, nullptr, 16);
  static uint32_t lastFid = 0;
  if (fid != lastFid) {                                // a new log file (session / stream switch): name every device heard now again
    lastFid = fid;
    for (int k = 0; k < g_detCount; k++) {
      if (g_dets[k].source != (uint8_t)Source::BleScan || !(g_detVia[k] & 1)) continue;
      for (int i = 0; i < cap; i++) { devinfo::Entry* e = devinfo::entryAt(i); if (e && !memcmp(e->di.mac, g_dets[k].mac, 6)) e->pending = true; }
    }
  }
  int todo = 0;
  for (int i = 0; i < cap; i++) { devinfo::Entry* e = devinfo::entryAt(i); if (e && e->pending) todo++; }
  if (!todo) return;
  if (bgCtx() && !st.path[0]) openBgSession();
  if (!g_sdOk || !ensureLogFile(st)) return;
  File f;
  for (int i = 0; i < cap; i++) {
    devinfo::Entry* e = devinfo::entryAt(i);
    if (!e || !e->pending) continue;
    const link_protocol::DevInfo& d = e->di;
    const uint32_t h = devinfo::fieldHash(d);
    if (e->loggedFile == fid && e->loggedHash == h) { e->pending = false; continue; }
    char name[64], mfr[48], model[48], fw[32], hw[32];
    jsonEscape(name, sizeof(name), (d.have & DI_NAME) ? d.name : "");
    jsonEscape(mfr, sizeof(mfr), (d.have & DI_MFR) ? d.mfr : "");
    jsonEscape(model, sizeof(model), (d.have & DI_MODEL) ? d.model : "");
    jsonEscape(fw, sizeof(fw), (d.have & DI_FW) ? d.fw : "");
    jsonEscape(hw, sizeof(hw), (d.have & DI_HW) ? d.hw : "");
    char rd[16]; int rn = 0;
    static const struct { uint8_t bit; char c; } kRd[] = {{DI_NAME, 'n'}, {DI_APPEAR, 'a'}, {DI_MFR, 'm'}, {DI_MODEL, 'o'}, {DI_FW, 'f'}, {DI_HW, 'h'}};
    for (const auto& r : kRd) if (d.tried & r.bit) rn += snprintf(rd + rn, sizeof(rd) - rn, "%s%c", rn ? "," : "", r.c);
    rd[rn] = 0;
    char ln[LOG_LINE];
    int n = 0;
    lnAppend(ln, n, "{\"epoch\":%lu,\"ms\":%lu", (unsigned long)epochLocal(), (unsigned long)millis());
    appendPos(ln, n);
    lnAppend(ln, n, ",\"evt\":\"devinfo\",\"src\":\"BLE\",\"mac\":\"%02X:%02X:%02X:%02X:%02X:%02X\",\"at\":\"%s\",\"rssi\":%d,\"rd\":\"%s\"",
             d.mac[0], d.mac[1], d.mac[2], d.mac[3], d.mac[4], d.mac[5], d.addrType ? "static" : "public", (int)d.rssi, rd);
    if (name[0])  lnAppend(ln, n, ",\"name\":\"%s\"", name);
    if (d.have & DI_APPEAR) lnAppend(ln, n, ",\"app\":%u", (unsigned)d.appearance);
    if (mfr[0])   lnAppend(ln, n, ",\"mfr\":\"%s\"", mfr);
    if (model[0]) lnAppend(ln, n, ",\"model\":\"%s\"", model);
    if (fw[0])    lnAppend(ln, n, ",\"fw\":\"%s\"", fw);
    if (hw[0])    lnAppend(ln, n, ",\"hw\":\"%s\"", hw);
    if (d.have & DI_NAME_WITHHELD) lnAppend(ln, n, ",\"nw\":1");
    if (d.have & DI_AUTH)         lnAppend(ln, n, ",\"auth\":1");
    // The same values already logged in an earlier file (New Session / a new file): a copy, not a new read. re:1 + the
    // read's age in s, so readers don't count it as a read (agreed with scan-analyzer 2026-11-25).
    // Or the C5 says it is a cached copy this host never saw being read (e.g. after a host reboot): re:1, age unknown.
    if ((e->loggedFile && e->loggedFile != fid && e->loggedHash == h) || !e->readMs) {
      lnAppend(ln, n, ",\"re\":1");
      if (e->readMs) lnAppend(ln, n, ",\"age\":%lu", (unsigned long)((millis() - e->readMs) / 1000));
    }
    if (n <= (int)LOG_LINE - 2) {  // room to close the object; else drop (never write truncated JSON)
      lnAppend(ln, n, "}\n");
      if (!f) f = openAppend(st.path);
      if (!f) return;               // stays pending: tried again next cycle
      if (n <= (int)LOG_LINE && f.write((const uint8_t*)ln, n) != (size_t)n) continue;
    }
    e->loggedFile = fid; e->loggedHash = h; e->pending = false;
  }
  if (f) f.close();
}

// Log one "follow" event line per device currently FOLLOWING (ftier 2), rate-limited per MAC to once
// per EVENT_LOG_GAP_MS. Same ring-buffer idiom as logRidEvents().
//   {"epoch":..,"ms":..,["lat":..,"lon":..,]"evt":"follow","mac":"..","score":N,"ftier":2
//    [,"name":"..","src":"..","flags":".."]}  (blank/unknown fields omitted)
// "flags" is the same +-joined detector list as the detection rows (tells a Find-My iPhone from a car).
void logFollowEvents() {
  if (followAlertN() <= 0) return;
  static uint8_t  ringMac[MAX_DET][6];
  static uint32_t ringLast[MAX_DET];
  static bool     ringUsed[MAX_DET];
  static int      ringNext = 0;
  uint32_t now = millis();
  for (int i = 0; i < g_followCount; i++) {
    const FollowState& fs = g_follow[i];
    if (fs.ftier != 2) continue;
    int slot = -1;
    for (int k = 0; k < MAX_DET; k++)
      if (ringUsed[k] && memcmp(ringMac[k], fs.mac, 6) == 0) { slot = k; break; }
    if (slot >= 0 && now - ringLast[slot] < EVENT_LOG_GAP_MS) continue;
    if (slot < 0) {  // first sighting: take the next ring slot (round-robin eviction)
      slot = ringNext; ringNext = (ringNext + 1) % MAX_DET;
      memcpy(ringMac[slot], fs.mac, 6); ringUsed[slot] = true;
    }
    ringLast[slot] = now;

    // Device facts from its DevGroup (same MAC lookup as computeFollowScores()).
    char safe[97]; safe[0] = 0;
    char flagStr[64]; flagStr[0] = 0;
    const char* src = "";
    for (int k = 0; k < g_groupCount; k++) {
      const DevGroup& g = g_groups[k];
      if (memcmp(g.mac, fs.mac, 6) != 0) continue;
      if (g.nameIdx >= 0 && g.nameIdx < g_detCount) jsonEscape(safe, sizeof(safe), g_dets[g.nameIdx].name);
      if (g.rep >= 0 && g.rep < g_detCount) src = srcTag(g_dets[g.rep]);
      flagTokens(g.flags, flagStr, sizeof(flagStr));
      break;
    }

    LogStream& st = activeStream();
    if (bgCtx() && !st.path[0]) openBgSession();
    if (!ensureLogFile(st)) return;
    File f = openAppend(st.path);
    if (!f) return;
    char ln[LOG_LINE];
    int n = 0;
    lnAppend(ln, n, "{\"epoch\":%lu,\"ms\":%lu", (unsigned long)epochLocal(), (unsigned long)millis());
    appendPos(ln, n);
    lnAppend(ln, n, ",\"evt\":\"follow\",\"mac\":\"%02X:%02X:%02X:%02X:%02X:%02X\",\"score\":%d,\"ftier\":2",
             fs.mac[0], fs.mac[1], fs.mac[2], fs.mac[3], fs.mac[4], fs.mac[5], (int)fs.score);
    if (safe[0])    lnAppend(ln, n, ",\"name\":\"%s\"", safe);
    if (src[0])     lnAppend(ln, n, ",\"src\":\"%s\"", src);
    if (flagStr[0]) lnAppend(ln, n, ",\"flags\":\"%s\"", flagStr);
    if (n <= (int)LOG_LINE - 2) {  // room to close the object; else drop (never write truncated JSON)
      lnAppend(ln, n, "}\n");
      if (n <= (int)LOG_LINE) f.write((const uint8_t*)ln, n);
    }
    f.close();
  }
}

// ---- Cooperative phone transfers (fw 0.41.0) ----------------------------------------------------------------------
// A BLE download / export no longer blocks loop(): it is a small state machine that xferService() (called from
// core::servicePhoneCommands every loop pass) advances for at most AX_BUDGET_MS per call, so scanning, logging, the
// fleet and the UI keep running while a log goes to the phone. Wire format unchanged: a "SIZE=<n>" (or "TAIL=<n>@<off>")
// header on LOGDATA, then exactly <n> raw bytes in <= 180 B notifies, >= 15 ms apart.
// - Every file is read only up to the size it had when the transfer started (LineReader limit / AX_RAW end), so lines
//   appended meanwhile never change what is sent, and an export's counting and sending passes see the same bytes.
// - One transfer at a time. While one runs, servicePhoneCommands leaves the other LOGDATA requests pending (they are
//   consume-on-read), and the time-sync rename + log-cap sweep wait (an export reopens files by path; the cap could
//   delete a file the all-logs export listed). g_streamingPath keeps a single-file transfer's file protected.
// - A notify the stack refuses (out of buffers: DETS / STATUS share the link now) is retried, never skipped.
namespace {
enum AxKind : uint8_t { AX_RAW, AX_FILT, AX_MULTI };
constexpr uint32_t AX_BUDGET_MS = 80;    // per xferService() call
constexpr uint32_t AX_GAP_MS    = 8;     // between notifies (the blocking sender used 15; a refused notify is retried now)
static uint32_t g_liveHoldUntil = 0;     // live-log push held after a raw send ended short (see liveService)
constexpr size_t   AX_CHUNK_MAX = 500;   // notify payload cap; the real size = the link's MTU - 3 (phone::logChunkMax)
constexpr size_t   AX_Q         = 1024;  // staged output; a line is staged only with LINE_CAP + 16 free
struct AXfer {
  AxKind   kind = AX_RAW;
  bool     preparing = false;            // AX_MULTI: still picking the files (MultiExport::beginStep)
  bool     sending = false;              // false = counting pass (AX_FILT / AX_MULTI)
  bool     prodDone = false;             // nothing more to stage (padding aside)
  bool     pad = false;                  // exports: pad a short send pass with newlines up to `total`
  bool     padSaid = false;
  uint32_t ep = 0;                       // the requesting phone (phone::authEpoch() at the request)
  File     f;
  logfilter::LineReader rd{f};
  uint32_t pos = 0, end = 0;             // AX_RAW: send bytes [pos, end)
  uint32_t total = 0, sent = 0, lines = 0;
  logfilter::Cutoff cut{};
  logfilter::MultiExport* mx = nullptr;
  int      fi = -1;                      // AX_MULTI: current file index (-1 = open the next one)
  int      nFiles = 0;
  uint32_t nextMs = 0, t0 = 0;
  uint32_t keepMs = 0;                   // last "WAIT" keepalive (before the header; set at the request)
  size_t   qn = 0;
  size_t   chunk = 180;                  // notify payload for this transfer (MTU - 3, <= AX_CHUNK_MAX)
  uint8_t  q[AX_Q];
  char     line[logfilter::LINE_CAP];
  char     out[logfilter::LINE_CAP + 16];
  char     what[100] = "";               // path or label, for the console line
  char     hdr[32] = "";                 // the SIZE= / TAIL= header still to send ("" = sent)
};
AXfer* g_ax = nullptr;
bool   g_capPending = false;             // a log-cap sweep was skipped while a transfer ran
}  // namespace

bool xferBusy() { return g_ax != nullptr; }

void exportPickBench(int mode, int minutes, bool old) {
  if (xferBusy() || !g_sdOk) { Serial.println("[xpick] busy (a phone transfer runs) or no SD"); return; }
  const char* boot[THIS_BOOT_MAX];
  int nb = thisBootFiles(boot, THIS_BOOT_MAX);
  logfilter::MultiExport mx(mode, minutes < 1 ? 1 : (uint32_t)minutes, epochLocal(), millis(), boot, nb);
  mx.setNameSkip(!old);
  const uint32_t t0 = millis();
  int n = mx.begin();
  Serial.printf("[xpick] mode %d%s: %d file(s) picked in %lu ms (%d skipped by name, %d older fleet, %d beyond cap)\n", mode,
                old ? " (0.47 picking)" : "", n, (unsigned long)(millis() - t0), mx.nameSkipped(), mx.fleetSkipped(), mx.dropped());
  for (int i = 0; i < n; i++) Serial.printf("[xpick]   %s %lu B\n", mx.filePath(i), (unsigned long)mx.fileSize(i));
}

static void axFinish(bool complete) {
  AXfer* x = g_ax;
  if (!x) return;
  if (x->f) x->f.close();
  delete x->mx;
  Serial.printf("[CYD] BLE %s %s: %u/%u bytes in %lu ms (%u B chunks)%s\n", x->kind == AX_RAW ? "sent" : "export", x->what,
                (unsigned)x->sent, (unsigned)x->total, (unsigned long)(millis() - x->t0), (unsigned)x->chunk, complete ? "" : " (phone left)");
  g_streamingPath[0] = 0;
  delete x;
  g_ax = nullptr;
  if (g_capPending) { g_capPending = false; enforceLogCap(false); }
}

// A new transfer (only when none runs: callers are gated by servicePhoneCommands). nullptr = out of memory.
static AXfer* axNew(AxKind k, const char* what) {
  if (g_ax) return nullptr;
  AXfer* x = new (std::nothrow) AXfer();
  if (!x) return nullptr;
  x->kind = k;
  x->ep = phone::authEpoch();
  x->t0 = millis();
  x->keepMs = x->t0;
  x->chunk = phone::logChunkMax();
  if (x->chunk > AX_CHUNK_MAX) x->chunk = AX_CHUNK_MAX;
  snprintf(x->what, sizeof(x->what), "%s", what);
  g_ax = x;
  return x;
}

// Queue the header: xferService sends it (retrying while the stack is out of buffers) before any data, then waits
// 30 ms (the blocking sender's delay(30)) before the first chunk.
static void axHeader(AXfer& x, const char* hdr) {
  snprintf(x.hdr, sizeof(x.hdr), "%s", hdr);
  x.nextMs = millis();
}

// One line of the current pass: counted, or staged for sending.
static inline void axLine(AXfer& x, const char* p, size_t n) {
  if (!x.sending) { x.total += n; x.lines++; return; }
  memcpy(x.q + x.qn, p, n);
  x.qn += n;
}

// Advance the line source (single filtered file or the all-logs set) until the pass ends, the budget is spent, or (when
// sending) the stage is too full for another line. True = the pass is complete.
static bool axLines(AXfer& x, uint32_t t0) {
  size_t len;
  for (;;) {
    if (millis() - t0 >= AX_BUDGET_MS) return false;
    if (x.sending && AX_Q - x.qn < logfilter::LINE_CAP + 16) return false;
    if (x.kind == AX_FILT) {
      if (!x.rd.next(x.line, len)) return true;
      if (logfilter::keep(x.line, x.cut)) axLine(x, x.line, len);
      continue;
    }
    if (x.fi < 0 || !x.f) {                       // AX_MULTI: open the next file
      if (x.f) x.f.close();
      if (++x.fi >= x.mx->count()) return true;
      x.f = SD.open(x.mx->filePath(x.fi), "r");
      if (!x.f) continue;                         // gone: skip it (same in both passes; the cap / renames wait)
      x.rd.reset(x.mx->fileSize(x.fi));
    }
    if (!x.rd.next(x.line, len)) { x.f.close(); x.f = File(); continue; }
    const char* src; size_t slen;
    if (x.mx->filter(x.fi, x.line, len, x.out, &src, &slen)) axLine(x, src, slen);
  }
}

// The counting pass is over: send the header and rewind for the sending pass.
static void axStartSend(AXfer& x) {
  char hdr[24];
  if (x.kind == AX_MULTI) {
    char meta[160];
    int metaN = sessionMetaLine(meta, sizeof(meta));
    if (x.total) x.total += (uint32_t)metaN; else metaN = 0;   // nothing in range: SIZE=0, not a lone meta line
    snprintf(hdr, sizeof(hdr), "SIZE=%u", (unsigned)x.total);
    axHeader(x, hdr);
    Serial.printf("[CYD] BLE multi export: %d file(s)%s, %u bytes\n", x.nFiles,
                  x.mx->dropped() ? " (oldest beyond cap skipped)" : "", (unsigned)x.total);
    if (x.f) { x.f.close(); x.f = File(); }
    x.fi = -1;
    memcpy(x.q, meta, metaN); x.qn = metaN;
  } else {
    snprintf(hdr, sizeof(hdr), "SIZE=%u", (unsigned)x.total);
    axHeader(x, hdr);
    x.f.seek(0);
    x.rd.reset(x.end);
  }
  x.sending = true;
  x.pad = true;
  if (!x.total) x.prodDone = true;
}

static void axProduce(AXfer& x, uint32_t t0) {
  if (x.prodDone) {
    if (x.pad && x.sent + x.qn < x.total) {      // a short send pass (SD read hiccup): newline padding to SIZE=
      if (!x.padSaid) {
        x.padSaid = true; Serial.printf("[CYD] BLE export short by %u bytes: padding\n", (unsigned)(x.total - x.sent - x.qn)); }
      size_t k = x.total - x.sent - x.qn;
      if (k > AX_Q - x.qn) k = AX_Q - x.qn;
      memset(x.q + x.qn, '\n', k);
      x.qn += k;
    }
    return;
  }
  if (x.kind == AX_RAW) {
    if (x.pos >= x.end) { x.prodDone = true; return; }
    size_t want = AX_Q - x.qn;
    if (!want) return;                               // the stage is full: wait for it to drain (NOT the end of the file)
    if (want > x.end - x.pos) want = x.end - x.pos;
    int r = x.f.read(x.q + x.qn, want);
    if (r > 0) { x.qn += r; x.pos += r; }
    if (r <= 0 || x.pos >= x.end) x.prodDone = true;   // a short read ends a raw send early (the phone times out)
    if (r <= 0) g_liveHoldUntil = millis() + 25000;     // ...meanwhile it still expects file bytes: no live-log push frames
    return;
  }
  if (axLines(x, t0)) x.prodDone = true;
}

// Advance the running transfer by up to AX_BUDGET_MS. Called every loop pass (servicePhoneCommands).
void xferService() {
  AXfer* px = g_ax;
  if (!px) return;
  AXfer& x = *px;
  if (!phone::peerAlive(x.ep)) { axFinish(false); return; }   // the phone left / re-authenticated: never send to a new one
  const uint32_t t0 = millis();
  // Nothing reaches the phone until the files are picked and counted (~14 s for a 24 h export on a full card), and
  // the web app gives up after 20 s of silence. A "WAIT" notify every 5 s keeps it waiting: every listener ignores a
  // LOGDATA payload that isn't a header it knows, but any notify counts as activity (download.js / transfer.js).
  if ((x.preparing || !x.sending) && t0 - x.keepMs >= 5000) {
    if (phone::logNotify((const uint8_t*)"WAIT", 4)) x.keepMs = t0;
  }
  if (x.preparing) {                                 // all-logs export: pick the files a step at a time
    if (!x.mx->beginStep(AX_BUDGET_MS)) return;
    x.preparing = false;
    x.nFiles = x.mx->count();
    Serial.printf("[CYD] BLE multi export: %d file(s) picked in %lu ms (%d skipped by name, %d older fleet file(s) skipped)\n", x.nFiles,
                  (unsigned long)(millis() - x.t0), x.mx->nameSkipped(), x.mx->fleetSkipped());
    return;                                          // count from the next pass (the budget may be spent)
  }
  if (!x.sending) {                                  // counting pass
    if (!axLines(x, t0)) return;                     // budget spent
    axStartSend(x);
  }
  while (millis() - t0 < AX_BUDGET_MS) {
    if (x.hdr[0]) {                                  // the header first, retried until the stack takes it
      if ((int32_t)(millis() - x.nextMs) < 0) { delay(1); continue; }
      if (!phone::logNotify((const uint8_t*)x.hdr, strlen(x.hdr))) { x.nextMs = millis() + 5; continue; }
      x.hdr[0] = 0;
      x.nextMs = millis() + 2 * AX_GAP_MS;
      continue;
    }
    axProduce(x, t0);
    if (!x.qn) {
      if (x.prodDone) { axFinish(true); return; }
      return;                                        // the line source spent the budget
    }
    if ((int32_t)(millis() - x.nextMs) < 0) { delay(1); continue; }
    if (x.qn < x.chunk && !x.prodDone) continue;   // wait for a full chunk (the stage refills above)
    size_t n = x.qn < x.chunk ? x.qn : x.chunk;
    if (!phone::logNotify(x.q, n)) { x.nextMs = millis() + 5; continue; }   // stack busy: retry the same bytes
    memmove(x.q, x.q + n, x.qn - n);
    x.qn -= n;
    x.sent += n;
    x.nextMs = millis() + AX_GAP_MS;
  }
}

// Start a raw send of [from, sz) of an open file after `hdr` (the caller validated it). Protects the path meanwhile.
static void axStartRaw(File& f, const char* path, uint32_t from, uint32_t sz, const char* hdr) {
  AXfer* x = axNew(AX_RAW, path);
  if (!x) { f.close(); phone::logNotify((const uint8_t*)"SIZE=0", 6); Serial.println("[CYD] BLE dl: out of memory"); return; }
  x->f = f;
  x->pos = from; x->end = sz; x->total = sz - from;
  x->sending = true;
  if (from && !x->f.seek(from)) x->end = from;     // nothing readable: the phone times out, its cache stays intact
  strncpy(g_streamingPath, path, sizeof(g_streamingPath) - 1);   // guard: not deleted / rotated away mid-stream
  g_streamingPath[sizeof(g_streamingPath) - 1] = 0;
  axHeader(*x, hdr);
  if (x->pos >= x->end) x->prodDone = true;
}

// Stream an SD file to the phone over BLE: a "SIZE=<n>" header, then the raw file in
// chunks. The web app reassembles and saves it (no Wi-Fi needed).
static void streamFileOverBle(const char* path) {
  if (!g_sdOk || !SD.exists(path)) {
    phone::logNotify((const uint8_t*)"SIZE=0", 6);
    Serial.printf("[CYD] BLE dl: no file %s\n", path);
    return;
  }
  File f = SD.open(path, "r");
  if (!f) { phone::logNotify((const uint8_t*)"SIZE=0", 6); return; }
  uint32_t sz = f.size();
  char hdr[24];
  snprintf(hdr, sizeof(hdr), "SIZE=%u", (unsigned)sz);
  axStartRaw(f, path, 0, sz, hdr);
}

// Time-filtered BLE export: filter ON the device, never stream the whole file. Two passes over the file (up to its
// size at the request): pass 1 sums the lines inside the window (the SIZE= header), pass 2 streams only those lines.
static void streamFilteredOverBle(const char* path, const logfilter::Cutoff& c) {
  if (!g_sdOk || !SD.exists(path)) { phone::logNotify((const uint8_t*)"SIZE=0", 6); return; }
  File f = SD.open(path, "r");
  if (!f) { phone::logNotify((const uint8_t*)"SIZE=0", 6); return; }
  AXfer* x = axNew(AX_FILT, path);
  if (!x) { f.close(); phone::logNotify((const uint8_t*)"SIZE=0", 6); return; }
  x->f = f;
  x->end = f.size();
  x->rd.reset(x->end);
  x->cut = c;
  strncpy(g_streamingPath, path, sizeof(g_streamingPath) - 1);
  g_streamingPath[sizeof(g_streamingPath) - 1] = 0;
}

// The scan-provenance meta line (same shape as writeSessionMeta) into a buffer, for exports that
// join several files and so drop each file's own meta line.
int sessionMetaLine(char* out, size_t cap) {
  int w = snprintf(out, cap, "{\"evt\":\"meta\",\"scanner_id\":\"%s\",\"scanner_name\":\"%s\",\"fw\":\"%s\",\"db_gen\":%lu}\n",
                   scannerIdHex(), scannerName(), FW_VERSION, (unsigned long)DB_GEN);
  return (w > 0 && (size_t)w < cap) ? w : 0;
}

// Time-window export of ALL session files ("T:<mode>[:<minutes>]:*"): one joined NDJSON stream of every row in the
// window across every /logs/*.jsonl (fg + bg, New Session, earlier boots), dated and filtered on the device
// (logfilter::MultiExport). Two passes like the single-file export, each file read up to its size at the request.
static void streamMultiOverBle(int mode, int minutes) {
  if (!g_sdOk) { phone::logNotify((const uint8_t*)"SIZE=0", 6); return; }
  const char* boot[THIS_BOOT_MAX];
  int nb = thisBootFiles(boot, THIS_BOOT_MAX);
  auto* mx = new (std::nothrow) logfilter::MultiExport(mode, minutes < 1 ? 1 : (uint32_t)minutes, epochLocal(), millis(), boot, nb);
  AXfer* x = mx ? axNew(AX_MULTI, "all logs") : nullptr;
  if (!x) { delete mx; phone::logNotify((const uint8_t*)"SIZE=0", 6); Serial.println("[CYD] BLE multi export: out of memory"); return; }
  x->mx = mx;
  x->preparing = mx->beginStart();                   // false = no /logs or no memory: count() = 0, the export sends SIZE=0
  if (!x->preparing) Serial.println("[CYD] BLE multi export: no /logs folder, or out of memory");
}

// "L": the current session = the stream matching the current screen.
void transferLog() { streamFileOverBle(activeStream().path); }

// "T:<mode>[:<minutes>][:<path>]": mode 0 = whole file ("since boot"), 1 = past 24 h, 2 = past
// <minutes>. Path optional (restricted to /logs/); default = the current session; "*" = every log
// file (the window spans all sessions -- see streamMultiOverBle).
void transferFiltered(int mode, int minutes, const char* pathIn) {
  char path[48];
  if (pathIn && pathIn[0] == '*') { streamMultiOverBle(mode, minutes); return; }
  if (pathIn && pathIn[0]) {
    if (strncmp(pathIn, "/logs/", 6) != 0 || strstr(pathIn, "..")) {
      phone::logNotify((const uint8_t*)"SIZE=0", 6);
      Serial.printf("[CYD] BLE export: rejected path %s\n", pathIn);
      return;
    }
    snprintf(path, sizeof(path), "%s", pathIn);
  } else {
    snprintf(path, sizeof(path), "%s", activeStream().path);
  }
  if (mode != 1 && mode != 2) { streamFileOverBle(path); return; }
  logfilter::Cutoff c = logfilter::make(mode, minutes < 1 ? 1 : (uint32_t)minutes, epochLocal(), millis());
  c.epochOnly = !strncasecmp(path, "/logs/fleet-", 12);   // a fleet file: members' lines, window by epoch only
  streamFilteredOverBle(path, c);
}

// The file's own random id from line 1's meta ("file_id":"<8 hex>", fw >= 0.25.0). false / "" when the first line has none.
// Reads the head of the file (any position; leaves it undefined), so callers seek afterwards.
static bool readFileId(File& f, char out[9]) {
  out[0] = 0;
  char b[512];
  if (!f.seek(0)) return false;
  int r = f.read((uint8_t*)b, sizeof(b) - 1);
  if (r <= 0) return false;
  b[r] = 0;
  return logfilter::MultiExport::fileIdOfHead(b, out);
}

// CRC-32 (IEEE, reflected, bitwise: 64 bytes at most) of the bytes [max(0, off-64), off) of f -- the tail request's proof
// that the phone's cached prefix and this file agree right before the join point. Same value as zlib crc32 / the web app's.
static bool prefixCrc(File& f, uint32_t off, uint32_t* out) {
  const uint32_t from = off > 64 ? off - 64 : 0;
  uint8_t b[64];
  const uint32_t n = off - from;
  if (n && (!f.seek(from) || f.read(b, n) != (int)n)) return false;
  uint32_t c = 0xFFFFFFFFu;
  for (uint32_t i = 0; i < n; i++) {
    c ^= b[i];
    for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
  }
  *out = ~c;
  return true;
}

// "F:<path>@<offset>:<file_id>:<crc>" -- stream only the bytes [offset, size) of an append-only log the phone already holds
// the first <offset> bytes of. <crc> = 8 lowercase hex, CRC-32 of the 64 bytes before <offset> (fewer if offset < 64; 00000000 for
// offset 0): a file replaced under the same line 1 (SD explorer upload) fails it. Answers with ONE header, never confusable
// with a full send:
//   "TAIL=<n>@<offset>" then exactly <n> raw bytes (n may be 0 = nothing new), or
//   "TAILERR=path|id|off"  (unsafe/missing path | line 1 has a different file_id, or none, or the prefix CRC differs |
//   offset beyond the end = the file was replaced) -> the phone falls back to a full "F:<path>"; or
//   "SIZE=0" when the request does not even parse (an older phone's 3-field form).
// No newline padding on a short send (unlike the exports): the phone appends the tail to its cached copy only if it got
// exactly <n> bytes, so a short send just times out there and the cache stays untouched.
static void tailRefuse(const char* why) {
  char h[16];
  int n = snprintf(h, sizeof(h), "TAILERR=%s", why);
  phone::logNotify((const uint8_t*)h, n);
}
// "<path>@<offset>:<file_id>:<crc>" -> its parts (p gets the path). False when it doesn't parse.
static bool parseTailReq(const char* req, char* p, size_t cap, uint32_t* offOut, char id[9], uint32_t* crcOut) {
  strncpy(p, req, cap - 1);
  p[cap - 1] = 0;
  char* c2 = strrchr(p, ':');                        // ":<crc>"
  char* c1 = nullptr;                                // ":<file_id>"
  char* at = nullptr;
  if (c2) { *c2 = 0; c1 = strrchr(p, ':'); }
  if (c1) { *c1 = 0; at = strrchr(p, '@'); }
  id[0] = 0;
  uint32_t off = 0, wantCrc = 0;
  bool ok = c2 && c1 && at && strlen(c1 + 1) == 8 && strlen(c2 + 1) == 8;
  if (ok) {
    for (int i = 0; i < 8; i++) {
      char c = c1[1 + i], d = c2[1 + i];
      if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')) || !((d >= '0' && d <= '9') || (d >= 'a' && d <= 'f'))) { ok = false; break; }
      id[i] = c;
      wantCrc = (wantCrc << 4) | (uint32_t)(d <= '9' ? d - '0' : d - 'a' + 10);
    }
    id[8] = 0;
  }
  if (ok) {
    *at = 0;
    const char* d = at + 1;
    if (!*d || strlen(d) > 9) ok = false;            // <= 9 digits: files stay far below 1 GB (512 MB log cap)
    else for (; *d; d++) { if (*d < '0' || *d > '9') { ok = false; break; } off = off * 10 + (uint32_t)(*d - '0'); }
  }
  *offOut = off; *crcOut = wantCrc;
  return ok;
}
// The phone holds the first `off` bytes of `p` (line 1's file_id `id`, CRC of the 64 bytes before `off`)? Returns
// nullptr and leaves `f` open with *sz = its size, or the TAILERR reason ("path" / "id" / "off") with `f` closed.
static const char* checkTail(const char* p, uint32_t off, const char* id, uint32_t wantCrc, File& f, uint32_t* sz) {
  if (!files::safePath(p) || files::isDir(p) || !g_sdOk || !SD.exists(p)) return "path";
  f = SD.open(p, "r");
  if (!f) return "path";
  *sz = f.size();
  char cur[9];
  if (!readFileId(f, cur) || strcmp(cur, id) != 0) { f.close(); return "id"; }
  if (off > *sz) { f.close(); return "off"; }
  uint32_t haveCrc = 0;
  if (!prefixCrc(f, off, &haveCrc) || haveCrc != wantCrc) { f.close(); return "id"; }
  return nullptr;
}

static void transferTail(const char* req) {
  char p[100], id[9];
  uint32_t off = 0, wantCrc = 0;
  if (!parseTailReq(req, p, sizeof(p), &off, id, &wantCrc)) {   // e.g. an older phone's 3-field form: plain empty reply
    phone::logNotify((const uint8_t*)"SIZE=0", 6);
    Serial.printf("[CYD] BLE tail: malformed request %s\n", req);
    return;
  }
  File f;
  uint32_t sz = 0;
  if (const char* why = checkTail(p, off, id, wantCrc, f, &sz)) {
    tailRefuse(why);
    Serial.printf("[CYD] BLE tail: refused (%s) %s\n", why, p);
    return;
  }
  const uint32_t n = sz - off;
  char hdr[32];
  snprintf(hdr, sizeof(hdr), "TAIL=%u@%u", (unsigned)n, (unsigned)off);
  axStartRaw(f, p, off, sz, hdr);
}

// Download a file the phone requested ("F:<path>"): any file on the card (the web file explorer),
// gated by files::safePath (absolute, no traversal or FAT-illegal characters). A folder sends SIZE=0.
// "F:<path>@<offset>:<file_id>" is the tail form (transferTail); safePath forbids ':' so it can't be a plain path.
void transferFile(const char* path) {
  if (strchr(path, ':')) { transferTail(path); return; }
  if (!files::safePath(path) || files::isDir(path)) {
    phone::logNotify((const uint8_t*)"SIZE=0", 6);
    Serial.printf("[CYD] BLE dl: rejected path %s\n", path);
    return;
  }
  streamFileOverBle(path);
}

// --- Live-log push (fw 0.44.0, docs/phone-analysis.md phase 2) ---
// "J:<path>@<off>:<file_id>:<crc>[|<path>@<off>:<file_id>:<crc>]" (at most 2): the phone holds the first <off> bytes of
// each file, checked exactly like a tail request. From then on every byte appended to them is pushed as single LOGDATA
// notifies, only while no BLE transfer runs (never inside another reply):
//   "LL=<file_id>:<offset>:" + raw bytes
// Answer: "LLOK=<n>", or "LLERR=parse|path|id|off|many|none" with nothing subscribed. A bare "J" stops. The bytes are read
// from the card each time, never queued in RAM, so a busy link or a full notify buffer just delays them: the push
// resumes from the last offset sent. A file renamed on time sync is followed by its file_id through the live streams.
// Subscriptions end with the authenticated session (authEpoch); a new J replaces them all.
// Pacing: up to LIVE_BUDGET_MS of frames per call, LIVE_FRAME_MS apart (fw 0.45.1; like xferService), from the fullest
// file (or one that has waited LIVE_TURN_MS: the smaller file starved, fw 0.45.2), at least LIVE_GAP_MS between calls; a refused notify ends the call, leaving room for DETS / STATUS. Each file's
// size is looked up at most every LIVE_CHECK_MS; the card is only searched (rename) when the file can't be opened, and
// a file that stays missing for LIVE_MISS_MAX checks is dropped (the phone notices the silence and re-subscribes).
struct LiveSub { char path[48]; char fid[9]; uint32_t off, size, checkMs, servedMs; uint8_t miss; bool dirty; uint32_t raOff, raLen; };
uint32_t g_loopMs[LP_N];
static LiveSub g_live[2];
static int g_liveN = 0, g_liveNext = 0;
static uint32_t g_liveEpoch = 0, g_liveSendMs = 0;
// LIVE_CHECK_MS: a size check is a file open (~30-40 ms in a long /logs folder); 250 ms cost ~1/3 of the loop with
// two files (2026-11-26). 2 s adds at most 2 s to a push the phone posts every ~20 s.
static constexpr uint32_t LIVE_GAP_MS = 30, LIVE_CHECK_MS = 2000;
// fw 0.47.6: a file written since its last check (openAppend) is checked after LIVE_DIRTY_MS, so a new line goes out
// within a pass or two; the 2 s poll stays as the fallback (a rename, a write that bypassed openAppend). The check's
// open is kept for the push that follows, so new bytes cost one open, as before.
static constexpr uint32_t LIVE_DIRTY_MS = 500;   // bounds the opens on a fleet file that grows many times a second
// fw 0.47.6: with more than LIVE_BACKLOG bytes waiting, calls may come LIVE_GAP_BUSY_MS apart and send for
// LIVE_BUDGET_BUSY_MS (the 2026-11-26 drive had up to 16 KB waiting at ~3 KB/s while the loop gave the push ~1/4).
static constexpr uint32_t LIVE_BACKLOG = 4096, LIVE_GAP_BUSY_MS = 10, LIVE_BUDGET_BUSY_MS = 120;
static bool g_liveBusy = false;     // bytes beyond LIVE_BACKLOG were waiting after the last call
#if CONFIG_IDF_TARGET_ESP32S3
static constexpr uint32_t LIVE_RA = 4096;   // read-ahead per subscribed file (heap, made on the first push)
#else
static constexpr uint32_t LIVE_RA = 2048;   // the CYD's heap is tight beside the phone link
#endif
static uint8_t* g_liveRa[2] = { nullptr, nullptr };
static bool g_liveOld = false;       // serial `live ra off`: the 0.47.2 behaviour (no read-ahead, 250 ms size checks), bench A/B
static uint8_t* liveRaBuf(int i) {   // nullptr when the heap can't spare it: the push then reads frame by frame
  if (i < 0 || i >= 2 || g_liveOld) return nullptr;
  if (!g_liveRa[i]) g_liveRa[i] = (uint8_t*)malloc(LIVE_RA);
  return g_liveRa[i];
}
static constexpr uint32_t LIVE_BUDGET_MS = 60, LIVE_FRAME_MS = 8;   // per call / between frames (as xferService)
static constexpr uint32_t LIVE_TURN_MS = 1000, LIVE_STAT_MS = 10000;
static constexpr uint8_t LIVE_MISS_MAX = 40;   // ~10 s
static struct { uint32_t bytes, frames, refused, calls, maxGap, lastCall, t0; } g_lst;   // since the last stats frame
// Bench profile of the push (serial): where a call's time goes, since the last stats frame. Serial only.
static struct { uint32_t open, read, notify, sleep, size, sends, maxCall; } g_lprof;
static uint32_t g_liveHoldDbg = 0;   // serial `live hold <s>`: no push until then (builds a backlog on the bench)

static void liveReply(const char* s) { phone::logNotify((const uint8_t*)s, strlen(s)); }

static void liveNoteAppend(const char* path) {
  for (int i = 0; i < g_liveN; i++) if (!strcmp(g_live[i].path, path)) g_live[i].dirty = true;
}

void liveSubscribe(const char* arg) {
  g_liveN = 0;
  if (!arg || !arg[0]) { Serial.println("[CYD] live log: stopped"); return; }
  if (phone::logChunkMax() < 64) { liveReply("LLERR=mtu"); Serial.println("[CYD] live log: refused (MTU too small)"); return; }
  char buf[210];
  strncpy(buf, arg, sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = 0;
  LiveSub tmp[2];
  int n = 0;
  const char* why = nullptr;
  char* save = nullptr;
  for (char* tok = strtok_r(buf, "|", &save); tok; tok = strtok_r(nullptr, "|", &save)) {
    if (n >= 2) { why = "many"; break; }
    char p[100], id[9];
    uint32_t off = 0, crc = 0;
    if (!parseTailReq(tok, p, sizeof(p), &off, id, &crc) || strlen(p) >= sizeof(tmp[0].path)) { why = "parse"; break; }
    File f;
    uint32_t sz = 0;
    if ((why = checkTail(p, off, id, crc, f, &sz))) break;
    f.close();
    strcpy(tmp[n].path, p);
    strcpy(tmp[n].fid, id);
    tmp[n].off = off;
    tmp[n].size = sz;
    tmp[n].checkMs = millis();
    tmp[n].miss = 0;
    tmp[n].dirty = false;
    tmp[n].servedMs = millis();
    tmp[n].raOff = tmp[n].raLen = 0;
    n++;
  }
  char h[24];
  if (why || !n) {
    snprintf(h, sizeof(h), "LLERR=%s", why ? why : "none");
    liveReply(h);
    Serial.printf("[CYD] live log: refused (%s)\n", why ? why : "none");
    return;
  }
  memcpy(g_live, tmp, sizeof(tmp));
  g_liveN = n;
  g_liveNext = 0;
  g_liveEpoch = phone::authEpoch();
  g_liveSendMs = 0;
  memset(&g_lst, 0, sizeof(g_lst));
  memset(g_loopMs, 0, sizeof(g_loopMs));
  g_lst.t0 = g_lst.lastCall = millis();
  snprintf(h, sizeof(h), "LLOK=%d", n);
  liveReply(h);
  for (int i = 0; i < n; i++) Serial.printf("[CYD] live log: %s from %u\n", g_live[i].path, (unsigned)g_live[i].off);
}

// Open a subscribed file; a time-sync rename is followed by file_id through the live streams (only searched when the
// old name fails to open).
static File liveOpen(LiveSub& s) {
  File f = SD.open(s.path, "r");
  if (f) return f;
  LogStream* sts[3] = { &g_fg, &g_bg, &g_fleetLog };
  for (LogStream* st : sts)
    if (st->path[0] && !strcmp(st->fileId, s.fid) && strlen(st->path) < sizeof(s.path) && strcmp(st->path, s.path)) {
      strcpy(s.path, st->path);
      return SD.open(s.path, "r");
    }
  return File();
}

// Push statistics, every LIVE_STAT_MS: "LL=~ms,bytes,frames,refused,calls,maxgap;<fid>,<sent to>,<size>[;...]". An app that
// doesn't know it ignores it (not a file_id). Sizes are read fresh: LiveSub.size is stale while bytes wait.
static void liveStats(uint32_t now) {
  if (now - g_lst.t0 < LIVE_STAT_MS) return;
  char m[230];
  int n = snprintf(m, sizeof(m), "LL=~%u,%u,%u,%u,%u,%u", (unsigned)(now - g_lst.t0), (unsigned)g_lst.bytes, (unsigned)g_lst.frames,
                   (unsigned)g_lst.refused, (unsigned)g_lst.calls, (unsigned)g_lst.maxGap);
  for (int i = 0; i < g_liveN && n > 0 && n < (int)sizeof(m); i++) {
    File f = liveOpen(g_live[i]);
    const uint32_t sz = f ? (uint32_t)f.size() : g_live[i].size;
    if (f) f.close();
    n += snprintf(m + n, sizeof(m) - n, ";%s,%u,%u", g_live[i].fid, (unsigned)g_live[i].off, (unsigned)sz);
  }
  if (n > 0 && n < (int)sizeof(m))   // loop time (ms): C5 wait (with pushes inside it), processing, logging, phone, fleet, push
    n += snprintf(m + n, sizeof(m) - n, ";T,%u,%u,%u,%u,%u,%u", (unsigned)g_loopMs[LP_SCAN], (unsigned)g_loopMs[LP_PROC],
                  (unsigned)g_loopMs[LP_LOG], (unsigned)g_loopMs[LP_PHONE], (unsigned)g_loopMs[LP_FLEET], (unsigned)g_loopMs[LP_LIVE]);
  // A window is never repeated: a refused stats frame stays counted and goes out with the next, longer window.
  if (n > 0 && n < (int)sizeof(m) && n <= (int)phone::logChunkMax() && !phone::logNotify((const uint8_t*)m, (size_t)n)) {
    g_lst.refused++;
    return;
  }
  Serial.printf("[CYD] live log stats %s\n", m + 4);
  Serial.printf("[CYD] live prof open=%u read=%u notify=%u sleep=%u size=%u sends=%u maxCall=%u (ms)\n", (unsigned)g_lprof.open,
                (unsigned)g_lprof.read, (unsigned)g_lprof.notify, (unsigned)g_lprof.sleep, (unsigned)g_lprof.size, (unsigned)g_lprof.sends,
                (unsigned)g_lprof.maxCall);
  memset(&g_lprof, 0, sizeof(g_lprof));
  memset(g_loopMs, 0, sizeof(g_loopMs));
  g_lst.bytes = g_lst.frames = g_lst.refused = g_lst.calls = g_lst.maxGap = 0;
  g_lst.t0 = now;
}

void liveService() {
  if (!g_liveN || xferBusy() || !g_sdOk) return;
  if (!phone::peerAlive(g_liveEpoch)) { g_liveN = 0; return; }   // the phone that subscribed is gone
  const uint32_t now = millis();
  if ((int32_t)(g_liveHoldUntil - now) > 0) return;               // a short raw send: the phone still expects file bytes
  if (now - g_liveSendMs < (g_liveBusy ? LIVE_GAP_BUSY_MS : LIVE_GAP_MS)) return;
  if (g_liveHoldDbg && (int32_t)(g_liveHoldDbg - now) > 0) return;
  g_liveHoldDbg = 0;
  g_lst.calls++;
  if (now - g_lst.lastCall > g_lst.maxGap) g_lst.maxGap = now - g_lst.lastCall;
  g_lst.lastCall = now;
  liveStats(now);
  // Refresh the sizes that are due (open + size; a FAT read handle doesn't see later appends). A handle that shows new
  // bytes is kept for the push below (one open per new data, fw 0.47.6).
  File held[2];
  for (int i = 0; i < g_liveN; i++) {
    LiveSub& s = g_live[i];
    if (s.off < s.size) continue;
    const bool due = g_liveOld ? now - s.checkMs >= 250u
                               : (now - s.checkMs >= LIVE_CHECK_MS || (s.dirty && now - s.checkMs >= LIVE_DIRTY_MS));
    if (!due) continue;
    s.checkMs = now;
    s.dirty = false;
    File f = liveOpen(s);
    if (!f) {
      if (++s.miss >= LIVE_MISS_MAX) {                            // gone for good: drop it
        Serial.printf("[CYD] live log: %s gone, dropped\n", s.path);
        for (int k = i; k + 1 < g_liveN; k++) g_live[k] = g_live[k + 1];
        g_liveN--; i--;
        for (int k = 0; k < g_liveN; k++) g_live[k].raLen = 0;   // the read-ahead buffers belong to slots, not files
      }
      continue;
    }
    s.miss = 0;
    s.size = f.size();
    if (s.off < s.size && i < 2 && !g_liveOld) held[i] = f;
    else f.close();
  }
  g_lprof.size += millis() - now;
  // The file with the most bytes waiting (a busy drive's fleet file grows several times faster than the own file), as
  // many frames as fit in the budget from ONE open: one frame per pass fell minutes behind (2026-11-24 drive).
  int best = -1;
  for (int k = 0; k < g_liveN; k++) {
    const int i = (g_liveNext + k) % g_liveN;
    if (g_live[i].off < g_live[i].size && (best < 0 || g_live[i].size - g_live[i].off > g_live[best].size - g_live[best].off)) best = i;
  }
  uint32_t waiting = 0;
  for (int i = 0; i < g_liveN; i++) waiting += g_live[i].size - g_live[i].off;
  g_liveBusy = waiting > LIVE_BACKLOG;
  const uint32_t budget = g_liveBusy ? LIVE_BUDGET_BUSY_MS : LIVE_BUDGET_MS;
  if (best < 0) { for (File& h : held) if (h) h.close(); return; }
  for (int i = 0; i < g_liveN; i++)   // a file whose bytes have waited too long goes first, however few
    if (g_live[i].off < g_live[i].size && now - g_live[i].servedMs >= LIVE_TURN_MS && now - g_live[i].servedMs > now - g_live[best].servedMs) best = i;
  g_liveNext = (best + 1) % g_liveN;                              // ties alternate
  LiveSub& s = g_live[best];
  const uint32_t t0 = millis();                                   // the frame budget starts here (size checks excluded)
  uint32_t tp = t0;
  // Read-ahead (fw 0.47.3): one open of a file in a long /logs folder took ~30-40 ms on the 2026-11-26 drive, most of
  // the 60 ms budget, so the push managed ~2 frames per call (~2.8 KB/s). The bytes are read LIVE_RA at a time into
  // RAM and sent from there over the following calls; a log file is append-only, so buffered bytes never go stale.
  uint8_t* ra = liveRaBuf(best);
  const uint32_t raCap = ra ? LIVE_RA : 0;
  File f;
  bool opened = false;
  uint8_t buf[512];
  for (;;) {
    size_t chunk = phone::logChunkMax();
    if (chunk > sizeof(buf)) chunk = sizeof(buf);
    int hn = snprintf((char*)buf, 40, "LL=%s:%u:", s.fid, (unsigned)s.off);
    if (hn <= 0 || (size_t)hn + 16 > chunk) break;
    size_t want = chunk - (size_t)hn;
    if (want > s.size - s.off) want = s.size - s.off;
    int got = 0;
    if (!(s.raLen && s.off >= s.raOff && s.off < s.raOff + s.raLen) && !opened) {   // not buffered: open (once per call) at s.off
      tp = millis();
      if (held[best]) { f = held[best]; held[best] = File(); }   // the size check's open (fw 0.47.6)
      else f = liveOpen(s);
      opened = true;
      if (!f) break;
      if (!f.seek(s.off)) { f.close(); s.size = s.off; break; }  // re-check the size next time
      s.raLen = 0;
      g_lprof.open += millis() - tp;
      if (ra) {
        uint32_t n = s.size - s.off;
        if (n > raCap) n = raCap;
        tp = millis();
        const int r = f.read(ra, n);
        g_lprof.read += millis() - tp;
        if (r <= 0) { f.close(); s.size = s.off; break; }
        s.raOff = s.off;
        s.raLen = (uint32_t)r;
        f.close();                                                // everything this call can send is in RAM now
      }
    }
    if (s.raLen && s.off >= s.raOff && s.off < s.raOff + s.raLen) {
      const uint32_t have = s.raOff + s.raLen - s.off;
      if (want > have) want = have;
      memcpy(buf + hn, ra + (s.off - s.raOff), want);
      got = (int)want;
    } else if (f) {                                               // no read-ahead buffer (allocation failed): read per frame
      tp = millis();
      got = f.read(buf + hn, want);
      g_lprof.read += millis() - tp;
    } else {
      break;                                                      // the next frame needs a second open: leave it to the next call
    }
    if (got <= 0) { s.size = s.off; s.raLen = 0; break; }
    g_liveSendMs = millis();
    tp = g_liveSendMs;
    const bool sent = phone::logNotify(buf, (size_t)hn + (size_t)got);
    g_lprof.notify += millis() - tp;
    g_lprof.sends++;
    if (!sent) { g_lst.refused++; break; }   // notify buffer full: the same bytes next pass
    s.off += (uint32_t)got;
    s.servedMs = millis();
    g_lst.bytes += (uint32_t)got;
    g_lst.frames++;
    if (s.off >= s.size || millis() - t0 >= budget) break;
    tp = millis();
    delay(LIVE_FRAME_MS);
    g_lprof.sleep += millis() - tp;
  }
  if (f) f.close();
  for (File& h : held) if (h) h.close();
  waiting = 0;                                                    // what is left decides the next call's pacing
  for (int i = 0; i < g_liveN; i++) waiting += g_live[i].size - g_live[i].off;
  g_liveBusy = waiting > LIVE_BACKLOG;
  g_loopMs[LP_LIVE] += millis() - now;
  if (millis() - now > g_lprof.maxCall) g_lprof.maxCall = millis() - now;
}

// Bench console: `live` (state), `live hold <s>` (pause <= 50 s to build a backlog), `live rewind <bytes>` (re-send the
// last bytes of every file: the phone drops what it already has, so this replays a backlog), `live ra on|off` (A/B).
void liveDebug(const char* a) {
  if (!strncmp(a, "hold ", 5)) { const int sec = atoi(a + 5); g_liveHoldDbg = millis() + (uint32_t)(sec > 0 && sec <= 50 ? sec : 30) * 1000u; }
  if (!strncmp(a, "rewind ", 7)) {
    const uint32_t b = (uint32_t)strtoul(a + 7, nullptr, 10);
    for (int i = 0; i < g_liveN; i++) { g_live[i].off = g_live[i].off > b ? g_live[i].off - b : 0; g_live[i].raLen = 0; }
  }
  if (!strcmp(a, "ra off")) g_liveOld = true;
  if (!strcmp(a, "ra on"))  g_liveOld = false;
  if (g_liveOld) for (int i = 0; i < g_liveN; i++) g_live[i].raLen = 0;
  Serial.printf("[live] read-ahead %s%s;", g_liveOld ? "OFF (0.47.2 behaviour)" : "on", g_liveRa[0] || g_liveRa[1] ? "" : " (no buffer yet)");
  Serial.printf("[live] %d file(s)", g_liveN);
  for (int i = 0; i < g_liveN; i++) Serial.printf("  %s sent %u of %u", g_live[i].fid, (unsigned)g_live[i].off, (unsigned)g_live[i].size);
  Serial.printf("%s\n", g_liveHoldDbg ? "  (held)" : "");
}


// Delete a session file the phone selected ("D:<path>"). Restricted to /logs/ (no
// traversal) and refuses the live session being written. Pushes the refreshed list back.
static int wipeAllLogs();       // fwd decl ("D:*" bulk delete)
void deleteSession(const char* path) {
  if (strcmp(path, "*") == 0 || strcmp(path, "/logs/*") == 0) {  // "D:*" = wipe all sessions
    if (wipeAllLogs() > 0) logPhoneCfg("delete", "/logs/*");
    sendSessionList();
    return;
  }
  // Same guards as the file explorer: a /logs/ file only, safePath (no aliases / traversal), and the
  // case-insensitive logPathProtected (live fg/bg, Explore-held, streaming, in-progress upload).
  if (strncasecmp(path, "/logs/", 6) != 0 || !files::safePath(path)) {
    Serial.printf("[CYD] delete rejected (bad path) %s\n", path);
  } else if (logPathProtected(path)) {
    Serial.println("[CYD] delete refused: live session / open / downloading");
  } else if (SD.exists(path) && SD.remove(path)) {
    Serial.printf("[CYD] deleted %s\n", path);
    logPhoneCfg("delete", path);   // only a delete that really happened is audited
  } else {
    Serial.printf("[CYD] delete failed %s\n", path);
  }
  sendSessionList();  // refresh the phone's picker either way
}

static String logBase(const String& nm) {  // dir entry -> bare basename (core may add a path)
  int slash = nm.lastIndexOf('/');
  return slash >= 0 ? nm.substring(slash + 1) : nm;
}

// Bulk-delete every /logs/ session except the live one and any file the Scan Viewer holds
// open (same guards as deleteSession). Two-pass per batch (collect names, then remove) since
// deleting while iterating a directory is unsafe; re-scans until a pass finds nothing left to
// delete, bounded so a huge card can't spin forever.
static int wipeAllLogs() {
  XferScope xs;                                  // up to 64 directory scans: keep the fleet serviced
  int removed = 0;
  for (int pass = 0; pass < 64; pass++) {       // up to 64 * 24 files
    File dir = SD.open("/logs");
    if (!dir) break;
    char victims[24][48];
    int nv = 0;
    for (File e = dir.openNextFile(); e && nv < 24; e = dir.openNextFile()) {
      xferKeepAlive();
      if (!e.isDirectory()) {
        char full[48];
        snprintf(full, sizeof(full), "/logs/%s", logBase(e.name()).c_str());
        if (strcmp(full, g_fg.path) != 0 && strcmp(full, g_bg.path) != 0 && strcmp(full, g_fleetLog.path) != 0 &&
            !hostui::exploreHolds(full))
          snprintf(victims[nv++], sizeof(victims[0]), "%s", full);
      }
      e.close();
    }
    dir.close();
    if (nv == 0) break;                          // only the live/held file(s) remain
    for (int i = 0; i < nv; i++)
      if (SD.remove(victims[i])) { removed++; Serial.printf("[CYD] wiped %s\n", victims[i]); }
  }
  Serial.printf("[CYD] wipe all logs: %d file(s) removed (live session kept)\n", removed);
  return removed;
}

// --- 512 MB /logs/ cap with oldest-first auto-rotation. Sums every /logs/ file and, while over the
// cap, deletes the OLDEST (by filesystem last-write time), never touching the live fg/bg files, a
// file the Explore viewer holds open, or one being streamed. Run only at low frequency (boot, each
// session rotation, a ~10 min loop() timer) -- never per scan cycle. Bounded per call. ---
static constexpr uint64_t LOG_CAP_BYTES = 512ULL * 1024 * 1024;
// Case-insensitive: FAT resolves "/LOGS/SESS-00007.JSONL" to the same file, and the web file explorer
// can send any spelling (files::safePath already rejects the trailing-dot/space aliases).
bool logPathProtected(const char* full) {
  return strcasecmp(full, g_fg.path) == 0 || strcasecmp(full, g_bg.path) == 0 ||
         (g_fleetLog.path[0] && strcasecmp(full, g_fleetLog.path) == 0) || hostui::exploreHolds(full) ||
         (g_streamingPath[0] && strcasecmp(full, g_streamingPath) == 0) || files::uploadHolds(full);
}
// A full scan opens every file in /logs (the SD library stats each entry): ~3.5 s for ~150 files on the
// 2026-11-26 drive, a loop stall every 10 min that also held up scanning and the live push. So (fw 0.47.4) the
// periodic and rotation checks skip the scan while the last measured total plus a generous allowance for growth
// since then (LOG_CAP_GROW_BPS: drives log ~4-5 KB/s, + LOG_CAP_SLACK for file uploads) stays under the cap.
// Boot always scans.
static constexpr uint64_t LOG_CAP_GROW_BPS = 16 * 1024, LOG_CAP_SLACK = 48ULL * 1024 * 1024;
static bool     s_capKnown = false;
static uint64_t s_capTotal = 0;
static uint32_t s_capAt = 0;
static bool logCapDue() {
  if (!s_capKnown) return true;
  const uint64_t est = s_capTotal + (uint64_t)((millis() - s_capAt) / 1000u) * LOG_CAP_GROW_BPS + LOG_CAP_SLACK;
  return est >= LOG_CAP_BYTES;
}
void enforceLogCap(bool always) {
  if (!g_sdOk) return;
  if (!always && !logCapDue()) return;
  if (g_ax) { g_capPending = true; return; }   // after the transfer (axFinish)
  XferScope xs;                                  // up to 64 full directory scans on a full card
  const uint32_t t0 = millis();
  int removed = 0, files = 0;
  uint64_t last = 0;
  bool complete = false;
  for (int pass = 0; pass < 64; pass++) {
    File dir = SD.open("/logs");
    if (!dir) return;
    uint64_t total = 0;
    time_t oldT = 0;
    char oldest[48] = "";
    for (File e = dir.openNextFile(); e; e = dir.openNextFile()) {
      xferKeepAlive();
      if (!e.isDirectory()) {
        total += (uint64_t)e.size();
        files++;
        char full[48];
        snprintf(full, sizeof(full), "/logs/%s", logBase(e.name()).c_str());
        // Eviction order = oldest filesystem last-write time. NOTE: before the phone syncs the clock
        // the RTC sits at the FAT epoch (2016-ish), so files written this pre-sync boot carry
        // near-identical timestamps and their relative eviction order is arbitrary. That's benign:
        // the cap still trims deterministically down to size, and real wall-clock times (hence a
        // meaningful oldest-first order) apply to every file written after sync.
        time_t t = e.getLastWrite();
        if (!logPathProtected(full) && (!oldest[0] || t < oldT)) { oldT = t; memcpy(oldest, full, sizeof(oldest)); }
      }
      e.close();
    }
    dir.close();
    last = total;
    if (total <= LOG_CAP_BYTES || !oldest[0]) { complete = true; break; }
    if (!SD.remove(oldest)) break;
    removed++;
    files = 0;
    Serial.printf("[CYD] log cap: removed oldest %s (was %llu MB total)\n", oldest, (unsigned long long)(total >> 20));
  }
  if (removed) Serial.printf("[CYD] log cap: %d file(s) removed\n", removed);
  s_capKnown = complete;                         // an unfinished trim (remove failed / 64 passes) scans again next time
  s_capTotal = last;
  s_capAt = millis();
  Serial.printf("[CYD] log cap: %d file(s), %llu MB, scan %lu ms\n", files, (unsigned long long)(last >> 20), (unsigned long)(millis() - t0));
}

// Send the list of session logs to the phone: a "SESS=<n>" header then <n> bytes of
// "<path>\t<size>\t<flag>\t<firstEpoch>\t<lastEpoch>\t<file_id>\n" lines (the epochs = the file's dated span,
// 0 = unknown; <file_id> = line 1's "file_id" (fw 0.26.0), empty for older files; older web apps read only the
// leading fields and ignore the rest). <flag> marks the newest file: "current" while a scan
// is running (its file is being written), else "latest"; blank for all other rows. The web
// app parses it into a picker and labels/floats the flagged row.
void sendSessionList() {
  XferScope xs;
  const uint32_t ep = phone::authEpoch();   // the requesting phone: a new peer must never get this reply
  bool alive = true;
  // The newest file is the current session when its file exists this boot; otherwise the
  // most recently written prior file (by FS timestamp).
  const LogStream& cs = activeStream();   // the stream "current"/"L" refers to right now
  String curBase = logBase(String(cs.path));
  String newestBase;
  if (cs.started) {
    newestBase = curBase;
  } else {
    time_t newestT = -1;
    File d = SD.open("/logs");
    if (d) {
      for (File e = d.openNextFile(); e && (alive = xferAlive(ep)); e = d.openNextFile()) {
        if (!e.isDirectory()) {
          time_t t = e.getLastWrite();
          if (t >= newestT) { newestT = t; newestBase = logBase(String(e.name())); }
        }
        e.close();
      }
      d.close();
    }
  }
  const char* flagWord = (cs.started && g_scanActive) ? "current" : "latest";

  String list;
  list.reserve(4096);
  File dir = SD.open("/logs");
  if (dir) {
    for (File e = dir.openNextFile(); e && alive && (alive = xferAlive(ep)); e = dir.openNextFile()) {
      if (e.isDirectory()) continue;
      String base = logBase(String(e.name()));
      const char* flag = (newestBase.length() && base == newestBase) ? flagWord : "";
      uint32_t first = 0, last = 0;  // dated span (local epoch; 0 = unknown) -> the phone groups a scan's parts
      char fid[9] = "";
      if (base.endsWith(".jsonl")) logfilter::MultiExport::fileSpan(e, first, last, fid);   // file_id from the same head read
      list += "/logs/" + base + "\t" + String((uint32_t)e.size()) + "\t" + flag + "\t" + String(first) +
              "\t" + String(last) + "\t" + fid + "\n";
    }
    dir.close();
  }
  if (!alive) { Serial.println("[CYD] session list: phone left"); return; }
  char hdr[24];
  int hn = snprintf(hdr, sizeof(hdr), "SESS=%u", (unsigned)list.length());
  phone::logNotify((const uint8_t*)hdr, hn);
  delay(30);
  const char* p = list.c_str();
  size_t rem = list.length();
  while (rem && phone::transferAlive(ep)) {
    size_t n = rem > 180 ? 180 : rem;
    phone::logNotify((const uint8_t*)p, n);
    p += n; rem -= n;
    delay(15);
  }
  Serial.printf("[CYD] session list sent (%u bytes)\n", (unsigned)list.length());
}

// Send the active whitelist rules to the phone, same framing as the session list: a
// "WL=<bytes>" header then <bytes> bytes of "<csv rule line>\n" lines (line order = the
// index "E:<n>" removes).
void sendWhitelist() {
  String list;
  whitelist::listAll(list);
  char hdr[24];
  int hn = snprintf(hdr, sizeof(hdr), "WL=%u", (unsigned)list.length());
  phone::logNotify((const uint8_t*)hdr, hn);
  delay(30);
  const char* p = list.c_str();
  size_t rem = list.length();
  while (rem) {
    size_t n = rem > 180 ? 180 : rem;
    phone::logNotify((const uint8_t*)p, n);
    p += n; rem -= n;
    delay(15);
  }
  Serial.printf("[CYD] whitelist sent (%d rules, %u bytes)\n", whitelist::count(), (unsigned)list.length());
}

// Session basename: the stream's path without the "/logs/" dir and ".jsonl" extension.
void sessBase(const LogStream& st, char* out, size_t cap) {
  const char* b = strrchr(st.path, '/');
  b = b ? b + 1 : st.path;
  strncpy(out, b, cap - 1); out[cap - 1] = 0;
  char* dot = strrchr(out, '.');
  if (dot) *dot = 0;
}

// P6 item 3 -- {"epoch","ms",["lat","lon",...],"evt":"devpos","scanner":"<12hex>","dlat","dlon","sats":N,"used":0|1}
// While in a fleet, a unit with a LIVE fix of its own (onboard GPS) logs it every DEVPOS_MS or after DEVPOS_M of
// movement: lat/lon = the position its rows are stamped with (the fleet position on a client), dlat/dlon = its own fix,
// used = 1 when that own fix IS the fleet position (leader: its rows use its GPS; client: the leader picked its GPS).
void logDevPos() {
  static constexpr uint32_t DEVPOS_MS = 30000, ONB_LIVE_MS = 10000;
  static constexpr float    DEVPOS_M = 25.0f;
  static uint32_t lastMs = 0;
  static float    lastLat = 0, lastLon = 0;
  char fid[17], fld[13];
  if (!fleet::fleetIdent(fid, fld) || !g_onbValid || !g_onbAtMs || millis() - g_onbAtMs >= ONB_LIVE_MS) return;
  if (!isfinite(g_onbLat) || !isfinite(g_onbLon)) return;
  const uint32_t now = millis();
  if (lastMs) {
    const float k = 111320.0f, dy = (g_onbLat - lastLat) * k;
    const float dx = (g_onbLon - lastLon) * k * cosf(g_onbLat * (float)M_PI / 180.0f);
    if (now - lastMs < DEVPOS_MS && dx * dx + dy * dy < DEVPOS_M * DEVPOS_M) return;
  }
  LogStream& st = activeStream();
  if (bgCtx() && !st.path[0]) openBgSession();
  if (!g_sdOk || !ensureLogFile(st)) return;
  File f = openAppend(st.path);
  if (!f) return;
  const bool used = fleet::role() == fleet::ROLE_LEADER ? posSnapshot().from == 2 : fleet::gpsIsFleetPosition();
  char ln[LOG_LINE];
  int n = 0;
  lnAppend(ln, n, "{\"epoch\":%lu,\"ms\":%lu", (unsigned long)epochLocal(), (unsigned long)now);
  appendPos(ln, n);
  lnAppend(ln, n, ",\"evt\":\"devpos\",\"scanner\":\"%s\",\"dlat\":%.6f,\"dlon\":%.6f,\"sats\":%u,\"used\":%d}\n",
           scannerIdHex(), g_onbLat, g_onbLon, (unsigned)g_onbSats, used ? 1 : 0);
  if (n <= (int)LOG_LINE) f.write((const uint8_t*)ln, n);
  f.close();
  lastMs = now; lastLat = g_onbLat; lastLon = g_onbLon;
}

// ---- P6 item 6 (docs/fleet-mode.md §22): fleet store-and-forward -------------------------------------------------
// CLIENT side: which of this unit's own log files to forward, and a raw reader for it (the packing/ack logic lives in
// fleet_client.cpp; this file only knows the streams and the SD card).
int logFwdList(FwdFile* out, int cap) {
  int n = 0;
  auto add = [&](const char* id, const char* path, bool live) {
    if (n >= cap || !id[0] || !path[0]) return;
    for (int i = 0; i < n; i++) if (!strcmp(out[i].id, id)) return;
    memcpy(out[n].id, id, 9);
    snprintf(out[n].path, sizeof(out[n].path), "%s", path);
    out[n++].live = live;
  };
  LogStream& act = activeStream();
  LogStream& oth = (&act == &g_fg) ? g_bg : g_fg;
  if (act.started) add(act.fileId, act.path, true);
  if (oth.started) add(oth.fileId, oth.path, true);
  const int have = g_bootFileN < BOOT_FILES ? g_bootFileN : BOOT_FILES;
  for (int i = 0; i < have; i++) {                                   // newest rotated file first
    const BootFile& bf = g_bootFiles[(g_bootFileN - 1 - i + BOOT_FILES * 2) % BOOT_FILES];
    add(bf.fileId, bf.path, false);
  }
  return n;
}

int logFwdRead(const char* path, uint32_t off, uint8_t* buf, size_t cap, uint32_t* size) {
  if (!g_sdOk) return 0;
  File f = SD.open(path, "r");
  if (!f) return 0;
  const uint32_t sz = (uint32_t)f.size();
  if (size) *size = sz;
  int n = 0;
  if (off < sz && f.seek(off)) n = f.read(buf, cap);
  f.close();
  return n > 0 ? n : 0;
}

// Does `path`'s first line (its meta line) carry file_id `id`? *size = the file size.
static bool headHasId(const char* path, const char* id, uint32_t* size) {
  File f = SD.open(path, "r");
  if (!f) return false;
  if (size) *size = (uint32_t)f.size();
  char b[384];
  const int n = f.read((uint8_t*)b, sizeof(b) - 1);
  f.close();
  if (n < 20) return false;
  b[n] = 0;
  char* nl = strchr(b, '\n');
  if (!nl) return false;                                             // no complete first line in the buffer: don't trust it
  *nl = 0;
  char key[28];
  snprintf(key, sizeof(key), "\"file_id\":\"%s\"", id);
  return !strncmp(b, "{\"evt\":\"meta\"", 13) && strstr(b, key);
}

int logFwdFind(char* path, size_t cap, const char* id, uint32_t minSize, uint32_t* size) {
  if (!g_sdOk) return -1;
  if (path[0] && headHasId(path, id, size)) return 1;
  // Only an undated boot-counter name (/logs/sess-NNNNN or /logs/bg-NNNNN) is explained by a later sync rename.
  const char* bn = !strncmp(path, "/logs/bg-", 9) ? path + 9 : !strncmp(path, "/logs/sess-", 11) ? path + 11 : nullptr;
  if (!bn || !isdigit((unsigned char)*bn)) return 0;
  while (isdigit((unsigned char)*bn)) bn++;
  if (strcasecmp(bn, ".jsonl")) return 0;                            // already date-named (or foreign): nothing renamed it
  const bool bg = !strncmp(path, "/logs/bg-", 9);                    // a rename keeps the stream kind (fg date name vs bg-)
  File dir = SD.open("/logs");
  if (!dir) return 0;
  int seen = 0, opens = 0, found = 0;
  for (File e = dir.openNextFile(); e && seen < 150 && opens < 40 && !found; e = dir.openNextFile()) {
    seen++;
    char full[48];
    const bool isDir = e.isDirectory();
    const uint32_t sz = (uint32_t)e.size();
    snprintf(full, sizeof(full), "/logs/%s", logBase(e.name()).c_str());
    e.close();
    const size_t l = strlen(full);
    if (isDir || sz < minSize || sz == 0 || l < 7 || strcasecmp(full + l - 6, ".jsonl") ||
        !strncasecmp(full, "/logs/fleet-", 12) || (!strncasecmp(full, "/logs/bg-", 9)) != bg) continue;
    opens++;
    if (headHasId(full, id, size)) { snprintf(path, cap, "%s", full); found = 1; }
  }
  dir.close();
  return found;
}

// LEADER side. The fleet file is created on the first forwarded line (after a leader boot or a New Session), named by
// its own NVS counter, and renamed + anchored on time sync like fg/bg (renameStreamOnSync). Counter names never repeat,
// but a wiped NVS could reuse one: skip any that exist (FILE_WRITE would truncate it).
// g_fleetGen numbers the fleet files of this boot; g_fleetOld keeps the paths of the last FLEET_OLD_N ones (indexed
// gen % FLEET_OLD_N) so a member's anchors can still be copied from a file it last wrote to a few rotations ago.
static constexpr int FLEET_OLD_N = 4;
static uint32_t g_fleetGen = 0;
static char (*g_fleetOld)[48] = nullptr;   // heap, made by the first rotation (normal mode never allocates it)

static void fleetLogBegin() {
  g_fleetGen++;
  Preferences p; p.begin("cydscan", false);
  uint32_t n = p.getULong("fltfcnt", 0);
  do { n++; snprintf(g_fleetLog.path, sizeof(g_fleetLog.path), "/logs/fleet-%05lu.jsonl", (unsigned long)n); }
  while (SD.exists(g_fleetLog.path) && n < 99999);
  p.putULong("fltfcnt", n);
  p.end();
  g_fleetLog.named = false; g_fleetLog.started = false; g_fleetLog.fileId[0] = 0;
  g_fleetLog.uniqCount = g_fleetLog.rowCount = 0;
  Serial.printf("[CYD] fleet log (created on first forwarded line): %s\n", g_fleetLog.path);
  renameStreamOnSync(g_fleetLog, "fleet-");   // clock already known: be born date-named
}

const char* fleetLogPath() { return g_fleetLog.path; }

// New Session on the leader. The member state (per origin file nextRow) is untouched, so clients carry on with no
// resends and no duplicates; their anchors follow lazily (fleetLogStore -> copyAnchors). The closed file goes in
// g_fleetOld, NOT the boot-file ring: it needs no timesync anchoring (members' own clocks) and must not push pre-sync
// fg/bg files out of it.
void fleetLogRotate() {
  if (!g_fleetLog.path[0] || !g_fleetLog.started) return;   // nothing written yet: the pending file is still fresh
  if (!g_fleetOld) g_fleetOld = (char (*)[48])calloc(FLEET_OLD_N, 48);
  if (g_fleetOld) snprintf(g_fleetOld[g_fleetGen % FLEET_OLD_N], 48, "%s", g_fleetLog.path);
  Serial.printf("[CYD] fleet log closed: %s (%lu lines)\n", g_fleetLog.path, (unsigned long)g_fleetLog.rowCount);
  g_fleetLog.path[0] = 0;          // the next forwarded line opens a new one
}

// The fleet files closed this boot that are still in the window, for thisBootFiles(). Generation g_fleetGen itself is
// the live file while g_fleetLog.path is set; after a rotation and before the next forwarded line it is the file just
// closed (its slot already holds it).
static int fleetOldFiles(const char** out, int cap) {
  int n = 0;
  if (!g_fleetOld) return 0;
  for (uint32_t d = 0; d < FLEET_OLD_N && d < g_fleetGen && n < cap; d++) {
    if (d == 0 && g_fleetLog.path[0]) continue;   // live (listed by thisBootFiles); its slot holds an older file
    const char* p = g_fleetOld[(g_fleetGen - d) % FLEET_OLD_N];
    if (p[0]) out[n++] = p;
  }
  return n;
}

// Anchor kinds a member file carries (FleetAnchors slots): 0 meta, 1 first timesync, 2 latest fleet evt with a fleet_id
// (the same test as the client's lineHasFleetEvt). The member's text is matched as sent: quotes inside JSON string values
// are escaped, so these can't match inside a value.
static bool lineHas(const char* ln, size_t ll, const char* pat) {
  const size_t pl = strlen(pat);
  for (size_t i = 0; i + pl <= ll; i++) if (ln[i] == pat[0] && !memcmp(ln + i, pat, pl)) return true;
  return false;
}
static int anchorKind(const char* ln, size_t ll) {
  if (ll >= 14 && !memcmp(ln, "{\"evt\":\"meta\"", 13)) return 0;
  if (lineHas(ln, ll, "\"evt\":\"timesync\"")) return 1;
  if (lineHas(ln, ll, "\"evt\":\"fleet\"") && lineHas(ln, ll, "\"fleet_id\":")) return 2;
  return -1;
}

// Copy a member file's anchors from the fleet file of generation an->gen into the current one (`f`, open for append),
// then point `an` at the copies. Each line is read whole and must be exactly one line starting with THIS member file's
// own prefix ({"scanner":"<sid>","ofile":"<id>","orow":) -- the closed file is no longer protected, so a phone could have
// replaced it. A source that is gone or no longer matches drops that anchor. Returns false only when a WRITE failed:
// `an` is left as it was, so the caller stores nothing and the client's resend retries the copy.
// `at` = the append position (the caller's f.size() taken BEFORE any write); advanced past each copied line.
// Never f.size() after a write: Arduino's size() then stats the file on disk, which leaves out stdio-buffered bytes, so
// every anchor after the first got a stale offset and the next rotation's copy dropped it (fw 0.37.1).
static bool copyAnchors(File& f, uint32_t& at, FleetAnchors* an, const char* sidHex, const char* ofile) {
  const char* old = (g_fleetOld && an->gen + FLEET_OLD_N > g_fleetGen) ? g_fleetOld[an->gen % FLEET_OLD_N] : "";
  File src = (old[0] && SD.exists(old)) ? SD.open(old, FILE_READ) : File();
  char pre[64];
  const int pn = snprintf(pre, sizeof(pre), "{\"scanner\":\"%s\",\"ofile\":\"%s\",\"orow\":", sidHex, ofile);
  FleetAnchors nu = {};
  nu.gen = g_fleetGen;
  bool ok = true;
  for (int k = 0; src && ok && k < 3; k++) {
    const size_t len = an->len[k];
    if (!len || len <= (size_t)pn || !src.seek(an->off[k])) continue;
    uint8_t* buf = (uint8_t*)malloc(len);
    if (!buf) continue;
    const bool line = src.read(buf, len) == len && !memcmp(buf, pre, pn) && buf[len - 1] == '\n' &&
                      !memchr(buf, '\n', len - 1);
    if (line) {
      const size_t w = f.write(buf, len);
      if (w == len) { nu.off[k] = at; nu.len[k] = (uint16_t)len; at += len; }
      else { if (w) { f.write((const uint8_t*)"\n", 1); at += w + 1; } ok = false; }   // torn: end the line, retry on the resend
    }
    free(buf);
  }
  if (src) src.close();
  if (ok) *an = nu;
  return ok;
}

// `lines` = `len` bytes of complete '\n'-terminated lines (the leader validated them). Each stored line is the member's
// text with {"scanner":"<sid>","ofile":"<id>","orow":N, in place of its opening brace.
bool fleetLogStore(const char* sidHex, const char* ofile, uint32_t firstRow, bool anchor, const char* lines, size_t len,
                   uint32_t* nextRow, uint32_t* stored, FleetAnchors* an) {
  if (g_xferDepth || !g_sdOk) return false;   // a transfer is counting/sending file sizes: the client resends later
  if (!g_fleetLog.path[0]) fleetLogBegin();
  if (!ensureLogFile(g_fleetLog)) return false;
  File f = openAppend(g_fleetLog.path);
  if (!f) return false;
  uint32_t pos = f.size();                     // before any write (see copyAnchors): tracked by hand from here on
  if (an && an->gen != g_fleetGen) {           // first store for this origin file in this fleet file
    if (!an->gen) { *an = FleetAnchors{}; an->gen = g_fleetGen; }
    else if (!copyAnchors(f, pos, an, sidHex, ofile)) { f.close(); return false; }   // bring its anchors along
  }
  bool ok = true;
  uint32_t row = firstRow;
  for (size_t off = 0; off < len; row++) {
    const char* ln = lines + off;
    const char* nl = (const char*)memchr(ln, '\n', len - off);
    if (!nl) { ok = false; break; }
    const size_t ll = (size_t)(nl - ln) + 1;
    off += ll;
    if (row < *nextRow) continue;   // already stored this boot (a resent frame, or an anchor re-sent on a rejoin)
    char pre[64];
    const int pn = snprintf(pre, sizeof(pre), "{\"scanner\":\"%s\",\"ofile\":\"%s\",\"orow\":%lu,", sidHex, ofile, (unsigned long)row);
    if (pn <= 0 || pn >= (int)sizeof(pre) || f.write((const uint8_t*)pre, pn) != (size_t)pn ||
        f.write((const uint8_t*)ln + 1, ll - 1) != ll - 1) {
      f.write((const uint8_t*)"\n", 1);        // end a torn line so the next append starts clean
      ok = false;
      break;
    }
    const size_t stLen = (size_t)pn + ll - 1;
    if (an && stLen <= 0xFFFF) {
      const int k = anchorKind(ln, ll);
      if (k == 2 || (k >= 0 && !an->len[k])) { an->off[k] = pos; an->len[k] = (uint16_t)stLen; }
    }
    pos += stLen;
    if (!anchor) *nextRow = row + 1;
    (*stored)++;
    g_fleetLog.rowCount++;
  }
  f.close();
  return ok;
}
