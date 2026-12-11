/*
    Meshtastic Wio Terminal dashboard

    Shows a Meshtastic radio's telemetry on a Seeed Wio Terminal's screen, on four
    pages:
      Radio        the connected radio's battery, voltage, channel use, airtime,
                   online node count and packet counts
      Nodes        every node with its battery, channel use, airtime and when it
                   was last heard, newest first
      Environment  temperature, humidity, dew point and pressure from nodes with
                   sensors, as a weather station view for the best-equipped node
      Air quality  PM2.5, PM10, CO2, VOC and formaldehyde from nodes with sensors,
                   plus the EPA Air Quality Index for nodes that report often enough

    Dew point is computed here from temperature and humidity, not reported: no
    Meshtastic sensor sends it. The AQI is EPA's NowCast, which wants twelve hourly
    particulate averages: the sketch builds them as readings arrive and rebuilds them
    from the flash log at boot, so a node reporting every couple of minutes earns an
    index again within minutes of a reflash rather than half a day. Note VOC is
    Sensirion's index, where 100 is that node's own 24 hour baseline rather than a
    fixed scale, so it says whether one node's air changed, not how two compare.

    The 5-way switch changes page (left/right), scrolls (up/down), and pressed in
    shows the detail view on the Environment and Air quality pages. The three top
    buttons jump to a page: left is Radio, middle is Nodes, right is Environment.
    Air quality is reached with the 5-way switch.

    Wiring, from the Wio's 40-pin header to the radio:
      pin 8  (TX)   to the radio's serial module RX pin
      pin 10 (RX)   to the radio's serial module TX pin
      pin 6  (GND)  to GND
    Both sides are 3.3 V. Power each board from its own USB.
    The header has no pin 1 mark. With the Wio's back facing you and the top
    buttons up, pins 1 and 2 are at the right-hand end and the even pins are on
    the row nearer the top edge, so pins 6, 8 and 10 are the 3rd, 4th and 5th
    from the right on that row.

    On the radio, turn on the serial module in PROTO mode at 19200 baud on the pins
    you wired, for example on a RAK4631 on a RAK19007 base board:
      meshtastic --set serial.enabled true --set serial.mode PROTO \
        --set serial.baud BAUD_19200 --set serial.rxd 15 --set serial.txd 16
    Pin numbers for other radios, and wiring diagrams, are on the serial module page:
    https://meshtastic.org/docs/configuration/module/serial/

    Readings are logged to the Wio's 4 MB QSPI flash as /telemetry.csv, so the trend
    survives a reboot or a reflash: the QSPI is a separate chip from the one the sketch
    is flashed to. Type "dump", "stats" or "aqi" on the USB serial port to read the log back.
    The flash has to carry a FAT filesystem already; if it doesn't, logging stays off and
    the dashboard still runs. Adafruit's SdFat_format example lays one down.

    Needs the Seeed SAMD boards package (board: Seeeduino Wio Terminal), which
    includes the screen library, plus the Adafruit SPIFlash and SdFat - Adafruit Fork
    libraries for the log. On any other board this sketch builds a stub that
    prints a note on the USB serial port.

    Created November 2026
    By Garth Vander Houwen
*/

#if defined(WIO_TERMINAL)

#include <TFT_eSPI.h>
#include <Meshtastic.h>
#include <meshtastic/telemetry.pb.h>
#include "powered_logo.h"
#include "weather_icons.h"
#include "aqi.h"
#include <SdFat.h>
#include <Adafruit_SPIFlash.h>

// ---- Settings ------------------------------------------------------------------

// Must match the radio's serial.baud setting.
static constexpr uint32_t kRadioBaud = 19200;
static constexpr bool kFahrenheit = true;
// Ask the radio for its full node list this often; telemetry packets update it in between.
static constexpr uint32_t kNodeReportIntervalMs = 10UL * 60 * 1000;
// Until the first node list arrives, ask again this often.
static constexpr uint32_t kNodeReportRetryMs = 30UL * 1000;
static constexpr size_t kMaxNodes = 120;
// Flash log. Appending moves the write head forward instead of hammering one sector, but
// each sync rewrites the directory entry and the FAT, so syncs are spaced out: a power cut
// or a reflash loses at most this much.
static constexpr uint32_t kLogSyncMs = 5UL * 60 * 1000;
// Rotation keeps the previous file whole while the new one fills, so both generations have
// to fit the 4 MB chip at once. Any larger and the filesystem fills before rotation can free
// anything, writes start failing, and logging never recovers.
static constexpr uint32_t kLogMaxBytes = 1536UL * 1024;
static constexpr uint32_t kHistScanBytes = 64UL * 1024;      // tail read to rebuild the trend
// The NowCast wants 12 hours. At a couple of minutes per reading from a handful of nodes that
// is a few thousand lines, so its rebuild reads a longer tail than the sparkline's.
static constexpr uint32_t kAqiScanBytes = 256UL * 1024;
static const char kLogPath[] = "/telemetry.csv";
static const char kLogPrevPath[] = "/telemetry.1.csv";
static const char kLogHeader[] = "epoch,node,name,tempC,rh,hpa,iaq,voc,pm25,pm10,co2,hcho";

// ---- Data ----------------------------------------------------------------------

struct NodeRow {
  uint32_t num;
  char shortName[8];
  char longName[40];
  uint32_t lastHeard;   // epoch seconds, 0 = unknown
  int battery;          // percent, >100 = external power, -1 = unknown
  float voltage;        // NAN = unknown
  float chUtil;
  float airUtil;
  bool hasEnv;
  float temperature;    // Celsius, NAN = not reported
  float humidity;
  float pressure;       // hPa
  float iaq;            // BME680 index, 0 clean to 500; NAN = not reported
  uint32_t envTime;     // epoch seconds of the last environment reading
  bool hasAq;
  float pm25;           // ug/m3, NAN = not reported
  float pm100;          // ug/m3 (PM10; the proto calls it pm100_standard)
  float co2;            // ppm
  float voc;            // Sensirion VOC Index, 1-500, 100 = that node's own baseline
  float hcho;           // formaldehyde, ppb
  uint32_t aqTime;      // epoch seconds of the last air quality reading
};

// Declared up here with the other types: the .ino preprocessor inserts its generated
// prototypes before the first function, so anything naming this in a signature needs it first.
enum RowFilter { FilterAll, FilterEnv, FilterAq };

struct LocalStats {
  bool valid = false;
  float chUtil = NAN;
  float airUtil = NAN;
  uint32_t packetsTx = 0;
  uint32_t packetsRx = 0;
  uint32_t packetsRxBad = 0;
  uint16_t online = 0;
  uint16_t total = 0;
  uint32_t uptime = 0;
  int32_t noiseFloor = 0;
};

static NodeRow nodes[kMaxNodes];
static size_t nodeCount = 0;
static LocalStats localStats;

// Hourly PM history per reporting node, rebuilt from the log at boot. Both pollutants, because
// the AQI is the worst sub-index and a dust event shows up in PM10 long before PM2.5.
static aqi::NowCastSet pm25History;
static aqi::NowCastSet pm10History;

// The Wio has no clock. Track the radio's time from the epoch values it sends and
// count forward with millis() in between.
static uint32_t clockEpoch = 0;
static uint32_t clockMillis = 0;

static bool syncing = false;
static bool haveNodeReport = false;
static uint32_t lastReportRequest = 0;
static uint32_t lastReportDone = 0;
static uint32_t lastReportProgress = 0;  // millis() of the last node report frame, for spotting a stalled report
static uint32_t lastRadioActivity = 0;  // millis() of the last frame handled, 0 = never
static bool dirty = true;

static uint32_t nowEpoch() {
  if (clockEpoch == 0) return 0;
  return clockEpoch + (millis() - clockMillis) / 1000;
}

// Only ever moves forward, so one stale timestamp can't drag the clock back.
static void noteTime(uint32_t epoch) {
  if (epoch < 1700000000UL) return;   // unset or nonsense
  if (epoch > nowEpoch()) {
    clockEpoch = epoch;
    clockMillis = millis();
  }
}

// ---- Flash log -----------------------------------------------------------------

static Adafruit_FlashTransport_QSPI flashTransport;
static Adafruit_SPIFlash qspi(&flashTransport);
static FatFileSystem fatfs;
static File logFile;
static bool logReady = false;
static bool logDirty = false;
static uint32_t logSyncedMs = 0;
static uint32_t logRecords = 0;

extern "C" char *sbrk(int i);
static int freeRam() {
  char top;
  return &top - reinterpret_cast<char *>(sbrk(0));
}

static bool spriteOk = false;
static uint32_t drawCount = 0;

static bool logOpen() {
  logFile = fatfs.open(kLogPath, FILE_WRITE);
  if (!logFile) return false;
  if (logFile.size() == 0) logFile.println(kLogHeader);
  return true;
}

static void logBegin() {
  if (!qspi.begin()) {
    Serial.println("QSPI flash not found; telemetry logging off.");
    return;
  }
  // Deliberately no auto-format: the chip may hold something else, and wiping it is the
  // operator's call. Adafruit's SdFat_format example lays down a filesystem.
  if (!fatfs.begin(&qspi)) {
    Serial.println("QSPI flash has no filesystem; telemetry logging off.");
    return;
  }
  if (!logOpen()) {
    Serial.println("Could not open the log; telemetry logging off.");
    return;
  }
  logReady = true;
  logSyncedMs = millis();
  Serial.print("Logging to ");
  Serial.print(kLogPath);
  Serial.print(", ");
  Serial.print(logFile.size());
  Serial.println(" bytes so far. Type dump or stats.");
}

static void logRotate() {
  logFile.close();
  fatfs.remove(kLogPrevPath);
  fatfs.rename(kLogPath, kLogPrevPath);
  logReady = logOpen();
}

// One line per reading. Blank columns for whatever this sensor doesn't report, so the
// column count never changes and a reader can split on commas alone.
static void logAppend(const NodeRow &row, bool env) {
  if (!logReady) return;
  uint32_t t = nowEpoch();
  if (t == 0) return;  // no clock yet, and a row with no time is no use to a reader

  char name[sizeof(row.shortName)];
  strncpy(name, row.shortName, sizeof(name));
  name[sizeof(name) - 1] = '\0';
  for (char *c = name; *c; c++)
    if (*c == ',' || *c == '"' || (uint8_t)*c < 0x20) *c = '_';

  const float envVals[4] = {row.temperature, row.humidity, row.pressure, row.iaq};
  const float aqVals[5] = {row.voc, row.pm25, row.pm100, row.co2, row.hcho};
  logFile.print(t);
  logFile.print(',');
  logFile.print(row.num);
  logFile.print(',');
  logFile.print(name);
  for (int i = 0; i < 4; i++) {
    logFile.print(',');
    if (env && !isnan(envVals[i])) logFile.print(envVals[i], 2);
  }
  for (int i = 0; i < 5; i++) {
    logFile.print(',');
    if (!env && !isnan(aqVals[i])) logFile.print(aqVals[i], 2);
  }
  logFile.println();
  // A full filesystem fails every write from here on, so say so once rather than keep
  // counting records that never reached the flash.
  if (logFile.getWriteError()) {
    logFile.clearWriteError();
    logFile.close();
    logReady = false;
    Serial.println("Log write failed; telemetry logging off.");
    return;
  }
  logRecords++;
  logDirty = true;
  if (logFile.size() >= kLogMaxBytes) logRotate();
}

// Each sync rewrites the directory entry and the FAT, so they are spaced out. Driven from
// loop() rather than from the write: a reading that lands and is then followed by silence
// must still reach the flash inside the window, not wait for the next reading.
static void logSyncDue() {
  if (!logReady || !logDirty) return;
  const uint32_t now = millis();
  if (now - logSyncedMs < kLogSyncMs) return;
  logFile.sync();
  logSyncedMs = now;
  logDirty = false;
}

// strtok collapses repeated delimiters, which would shift every column on a row with
// blanks, so pick fields out by counting commas.
static bool csvField(const char *line, int index, char *out, size_t cap) {
  const char *p = line;
  for (int f = 0; f < index; f++) {
    p = strchr(p, ',');
    if (!p) return false;
    p++;
  }
  const char *e = strchr(p, ',');
  size_t len = e ? (size_t)(e - p) : strlen(p);
  if (len >= cap) len = cap - 1;
  memcpy(out, p, len);
  out[len] = '\0';
  return true;
}

// Walk the tail of the log oldest line first, crossing into the retained generation when the
// active file is shorter than the window. Rotation leaves the active file holding only its
// header, so without this a reboot just after one restores nothing at all.
static void logScanTail(uint32_t tailBytes, void (*fn)(const char *line)) {
  if (!logReady) return;
  logFile.sync();
  const uint32_t active = logFile.size();
  const char *paths[2] = {kLogPrevPath, kLogPath};
  uint32_t budget[2];
  budget[1] = active < tailBytes ? active : tailBytes;
  budget[0] = tailBytes - budget[1];
  for (int i = 0; i < 2; i++) {
    if (budget[i] == 0) continue;
    File f = fatfs.open(paths[i], FILE_READ);
    if (!f) continue;
    const uint32_t size = f.size();
    const uint32_t from = size > budget[i] ? size - budget[i] : 0;
    f.seek(from);
    bool partial = from > 0;  // seeking lands mid-line unless we started at the top
    char line[192];
    size_t n = 0;
    while (f.available()) {
      int c = f.read();
      if (c != '\n') {
        if (n < sizeof(line) - 1) line[n++] = (char)c;
        continue;
      }
      line[n] = '\0';
      n = 0;
      if (partial) {
        partial = false;
        continue;
      }
      if (strncmp(line, "epoch,", 6) != 0) fn(line);
    }
    f.close();
  }
}

// Refill the NowCast from the log, so an AQI is on screen at boot instead of two hours later.
// This is the whole reason the log is worth keeping: the radio can only tell us the present.
static uint32_t aqiLoaded = 0;

static void aqiLoadLine(const char *line) {
  char field[24];
  const bool has25 = csvField(line, 8, field, sizeof(field)) && field[0];
  const float pm25 = has25 ? atof(field) : NAN;
  const bool has10 = csvField(line, 9, field, sizeof(field)) && field[0];
  const float pm10 = has10 ? atof(field) : NAN;
  if (!has25 && !has10) return;
  if (!csvField(line, 1, field, sizeof(field))) return;
  const uint32_t node = strtoul(field, nullptr, 10);
  if (!csvField(line, 0, field, sizeof(field))) return;
  const uint32_t epoch = strtoul(field, nullptr, 10);
  if (has25) pm25History.add(node, epoch, pm25);
  if (has10) pm10History.add(node, epoch, pm10);
  aqiLoaded++;
}

static void aqiLoad() {
  aqiLoaded = 0;
  logScanTail(kAqiScanBytes, aqiLoadLine);
  Serial.print("aqi: ");
  Serial.print(aqiLoaded);
  Serial.println(" readings restored from the log");
}

static void aqiStats() {
  uint32_t now = nowEpoch();
  Serial.print("aqi: clock ");
  Serial.println(now ? "ok" : "not set yet");
  // Both sets, deduplicated: a node reporting PM10 alone earns an index and has no PM2.5 slot.
  const aqi::NowCastSet *sets[2] = {&pm25History, &pm10History};
  uint32_t seen[aqi::NowCastSet::kNodes * 2];
  uint8_t seenCount = 0;
  for (int s = 0; s < 2; s++) {
    for (uint8_t i = 0; i < aqi::NowCastSet::kNodes; i++) {
      uint32_t node;
      if (!sets[s]->nodeAt(i, node)) continue;
      bool dup = false;
      for (uint8_t j = 0; j < seenCount; j++)
        if (seen[j] == node) dup = true;
      if (!dup) seen[seenCount++] = node;
    }
  }
  for (uint8_t k = 0; k < seenCount; k++) {
    const uint32_t node = seen[k];
    const float c25 = pm25History.concentration(node, now);
    const float c10 = pm10History.concentration(node, now);
    const uint8_t h25 = pm25History.hoursHeld(node), h10 = pm10History.hoursHeld(node);
    Serial.print("  ");
    Serial.print(node, HEX);
    Serial.print(": ");
    Serial.print(h25 > h10 ? h25 : h10);
    Serial.print("/12 hours, ");
    const int16_t index = aqi::worst(aqi::fromPm25(c25), aqi::fromPm100(c10));
    if (index == aqi::kUnavailable) {
      Serial.println("not enough recent history");
    } else {
      Serial.print("PM2.5 ");
      Serial.print(c25, 1);
      Serial.print(", PM10 ");
      Serial.print(c10, 1);
      Serial.print(" -> AQI ");
      Serial.print(index);
      Serial.print(" ");
      Serial.println(aqi::bandLabel(aqi::band(index)));
    }
  }
}

static void logDump() {
  if (!logReady) {
    Serial.println("No log.");
    return;
  }
  logFile.sync();
  // Retained generation first: the restore reads both, so a hand check should see both.
  const char *paths[2] = {kLogPrevPath, kLogPath};
  int opened = 0;
  for (int i = 0; i < 2; i++) {
    File f = fatfs.open(paths[i], FILE_READ);
    if (!f) continue;
    opened++;
    while (f.available()) Serial.write(f.read());
    f.close();
  }
  if (!opened) Serial.println("Could not reopen the log.");
}

// Syncs are spaced out to spare the directory and FAT sectors, which leaves a window
// where the newest records are still buffered. Flush by hand before pulling the plug.
static void logFlush() {
  if (!logReady) {
    Serial.println("No log.");
    return;
  }
  logFile.sync();
  logSyncedMs = millis();
  logDirty = false;
  Serial.print("synced, ");
  Serial.print(logFile.size());
  Serial.println(" bytes");
}

static void logStats() {
  Serial.print("log: ");
  if (!logReady) {
    Serial.println("off");
    return;
  }
  Serial.print(logFile.size());
  Serial.print(" bytes, ");
  Serial.print(logRecords);
  Serial.print(" records this run, flash ");
  Serial.print(qspi.size() / 1024);
  Serial.println(" KB");
}

static void pollSerialCommand() {
  static char cmd[16];
  static uint8_t n = 0;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\r') continue;
    if (c != '\n') {
      if (n < sizeof(cmd) - 1) cmd[n++] = c;
      continue;
    }
    cmd[n] = '\0';
    n = 0;
    if (strcmp(cmd, "dump") == 0) logDump();
    else if (strcmp(cmd, "stats") == 0) logStats();
    else if (strcmp(cmd, "sync") == 0) logFlush();
    else if (strcmp(cmd, "screen") == 0) screenStats();
    else if (strcmp(cmd, "aqi") == 0) aqiStats();
    else if (cmd[0]) Serial.println("Commands: dump, stats, sync, screen, aqi");
  }
}

static void defaultNames(NodeRow &row) {
  snprintf(row.shortName, sizeof(row.shortName), "%04lx", (unsigned long)(row.num & 0xFFFF));
  snprintf(row.longName, sizeof(row.longName), "Meshtastic %04lx", (unsigned long)(row.num & 0xFFFF));
}

static NodeRow *findNode(uint32_t num) {
  for (size_t i = 0; i < nodeCount; i++) {
    if (nodes[i].num == num) return &nodes[i];
  }
  return nullptr;
}

static NodeRow *upsertNode(uint32_t num) {
  if (NodeRow *row = findNode(num)) return row;
  size_t slot = nodeCount;
  if (nodeCount < kMaxNodes) {
    nodeCount++;
  } else {
    // Full: reuse the node heard longest ago (never the connected radio).
    slot = 0;
    for (size_t i = 1; i < nodeCount; i++) {
      if (nodes[i].num == my_node_num) continue;
      if (nodes[slot].num == my_node_num || nodes[i].lastHeard < nodes[slot].lastHeard) slot = i;
    }
  }
  NodeRow &row = nodes[slot];
  row = NodeRow{};
  row.num = num;
  row.battery = -1;
  row.voltage = row.chUtil = row.airUtil = NAN;
  row.temperature = row.humidity = row.pressure = row.iaq = NAN;
  row.pm25 = row.pm100 = row.co2 = row.voc = row.hcho = NAN;
  defaultNames(row);
  return &row;
}

// The library's name buffers aren't always NUL-terminated, so copy with a bound.
static void copyName(char *dest, size_t destSize, const char *src, size_t srcSize) {
  size_t len = strnlen(src, srcSize);
  if (len == 0) return;
  if (len >= destSize) len = destSize - 1;
  memcpy(dest, src, len);
  dest[len] = '\0';
}

static void touch(NodeRow *row) {
  uint32_t now = nowEpoch();
  if (now) row->lastHeard = now;
}

static void markActivity() {
  lastRadioActivity = millis();
  if (lastRadioActivity == 0) lastRadioActivity = 1;
  dirty = true;
}

// ---- Radio callbacks -------------------------------------------------------------

static void onNodeReport(mt_node_t *node, mt_nr_progress_t progress) {
  markActivity();
  lastReportProgress = millis();
  if (node == nullptr) {
    syncing = false;
    if (progress == MT_NR_DONE) {
      haveNodeReport = true;
      lastReportDone = millis();
    }
    return;
  }
  NodeRow *row = upsertNode(node->node_num);
  if (node->has_user) {
    copyName(row->shortName, sizeof(row->shortName), node->short_name, sizeof(node->short_name));
    copyName(row->longName, sizeof(row->longName), node->long_name, sizeof(node->long_name));
  }
  if (node->last_heard_from) {
    row->lastHeard = node->last_heard_from;
    noteTime(node->last_heard_from);
  }
  // The library reports missing device metrics as a NAN voltage.
  if (!isnan(node->voltage)) {
    row->battery = node->battery_level;
    row->voltage = node->voltage;
    row->chUtil = node->channel_utilization;
    row->airUtil = node->air_util_tx;
  }
}

static void applyTelemetry(NodeRow *row, const meshtastic_Telemetry &telemetry) {
  switch (telemetry.which_variant) {
  case meshtastic_Telemetry_device_metrics_tag: {
    const meshtastic_DeviceMetrics &m = telemetry.variant.device_metrics;
    if (m.has_battery_level) row->battery = m.battery_level;
    if (m.has_voltage) row->voltage = m.voltage;
    if (m.has_channel_utilization) row->chUtil = m.channel_utilization;
    if (m.has_air_util_tx) row->airUtil = m.air_util_tx;
    break;
  }
  case meshtastic_Telemetry_environment_metrics_tag: {
    const meshtastic_EnvironmentMetrics &m = telemetry.variant.environment_metrics;
    if (!(m.has_temperature || m.has_relative_humidity || m.has_barometric_pressure || m.has_iaq)) break;
    row->hasEnv = true;
    row->temperature = m.has_temperature ? m.temperature : NAN;
    row->humidity = m.has_relative_humidity ? m.relative_humidity : NAN;
    row->pressure = m.has_barometric_pressure ? m.barometric_pressure : NAN;
    row->iaq = m.has_iaq ? (float)m.iaq : NAN;
    row->envTime = nowEpoch();
    histTrack(*row);
    logAppend(*row, true);
    break;
  }
  case meshtastic_Telemetry_air_quality_metrics_tag: {
    const meshtastic_AirQualityMetrics &m = telemetry.variant.air_quality_metrics;
    // Gate on exactly the set the page renders, so a sensor reporting only one of them is
    // never dropped: an SGP40 sends VOC alone, an SFA30 formaldehyde alone.
    if (!(m.has_pm25_standard || m.has_pm100_standard || m.has_co2 || m.has_pm_voc_idx ||
          m.has_form_formaldehyde))
      break;
    row->hasAq = true;
    row->pm25 = m.has_pm25_standard ? (float)m.pm25_standard : NAN;
    row->pm100 = m.has_pm100_standard ? (float)m.pm100_standard : NAN;
    row->co2 = m.has_co2 ? (float)m.co2 : NAN;
    row->voc = m.has_pm_voc_idx ? m.pm_voc_idx : NAN;
    row->hcho = m.has_form_formaldehyde ? m.form_formaldehyde : NAN;
    row->aqTime = nowEpoch();
    if (!isnan(row->pm25)) pm25History.add(row->num, row->aqTime, row->pm25);
    if (!isnan(row->pm100)) pm10History.add(row->num, row->aqTime, row->pm100);
    logAppend(*row, false);
    break;
  }
  case meshtastic_Telemetry_local_stats_tag:
    if (row->num != my_node_num) break;
    {
      const meshtastic_LocalStats &s = telemetry.variant.local_stats;
      localStats.valid = true;
      localStats.chUtil = s.channel_utilization;
      localStats.airUtil = s.air_util_tx;
      localStats.packetsTx = s.num_packets_tx;
      localStats.packetsRx = s.num_packets_rx;
      localStats.packetsRxBad = s.num_packets_rx_bad;
      localStats.online = s.num_online_nodes;
      localStats.total = s.num_total_nodes;
      localStats.uptime = s.uptime_seconds;
      localStats.noiseFloor = s.noise_floor;
    }
    break;
  default:
    break;
  }
}

static void onPacket(uint32_t from, uint32_t, uint8_t, meshtastic_PortNum port, meshtastic_Data_payload_t *payload) {
  markActivity();
  NodeRow *row = upsertNode(from);
  if (port == meshtastic_PortNum_TELEMETRY_APP) {
    meshtastic_Telemetry telemetry = meshtastic_Telemetry_init_zero;
    pb_istream_t stream = pb_istream_from_buffer(payload->bytes, payload->size);
    if (pb_decode(&stream, meshtastic_Telemetry_fields, &telemetry)) {
      // Only trust the connected radio's clock, not every sender's.
      if (from == my_node_num) noteTime(telemetry.time);
      applyTelemetry(row, telemetry);
    }
  } else if (port == meshtastic_PortNum_NODEINFO_APP) {
    meshtastic_User user = meshtastic_User_init_zero;
    pb_istream_t stream = pb_istream_from_buffer(payload->bytes, payload->size);
    if (pb_decode(&stream, meshtastic_User_fields, &user)) {
      copyName(row->shortName, sizeof(row->shortName), user.short_name, sizeof(user.short_name));
      copyName(row->longName, sizeof(row->longName), user.long_name, sizeof(user.long_name));
    }
  }
  touch(row);
}

static void onText(uint32_t from, uint32_t, uint8_t, const char *) {
  markActivity();
  touch(upsertNode(from));
}

// ---- Display -------------------------------------------------------------------

static TFT_eSPI tft;
static TFT_eSprite body(&tft);

static constexpr int kWidth = 320;
static constexpr int kHeaderHeight = 30;
static constexpr int kFooterHeight = 20;
static constexpr int kBodyHeight = 240 - kHeaderHeight - kFooterHeight;
static constexpr int kRowHeight = 22;
static constexpr int kVisibleRows = (kBodyHeight - kRowHeight) / kRowHeight;  // minus column header

static const uint16_t kGreen = tft.color565(0x67, 0xEA, 0x94);   // Meshtastic green
static const uint16_t kDim = tft.color565(0x8E, 0x8E, 0x93);
static const uint16_t kPanel = tft.color565(0x1C, 0x1C, 0x1E);
static const uint16_t kWarn = tft.color565(0xFF, 0xB0, 0x20);
static const uint16_t kBad = tft.color565(0xFF, 0x45, 0x3A);

enum Page { PageRadio, PageNodes, PageEnvironment, PageAirQuality, PageCount };
static Page page = PageRadio;
static bool envStationView = true; // Environment button toggles this while on that page
static bool aqStationView = true;  // 5-way press toggles either page's detail view
static int scroll = 0;

static uint16_t nodeColor(uint32_t num) {
  // Same color as the node's pin in the iOS app: the low 24 bits as RGB.
  return tft.color565((num >> 16) & 0xFF, (num >> 8) & 0xFF, num & 0xFF);
}

static String age(uint32_t epoch) {
  uint32_t now = nowEpoch();
  if (epoch == 0 || now == 0) return "-";
  if (epoch >= now) return "now";
  uint32_t s = now - epoch;
  if (s < 60) return "now";
  if (s < 3600) return String(s / 60) + "m";
  if (s < 86400) return String(s / 3600) + "h";
  return String(s / 86400) + "d";
}

static String fmt(float value, int decimals, const char *unit) {
  if (isnan(value)) return "-";
  return String(value, decimals) + unit;
}

static String batteryText(const NodeRow &row) {
  if (row.battery > 100) return "Pwr";
  if (row.battery < 0) return "-";
  return String(row.battery) + "%";
}

static uint16_t batteryColor(int battery) {
  if (battery < 0 || battery > 100) return TFT_WHITE;
  if (battery <= 15) return kBad;
  if (battery <= 35) return kWarn;
  return TFT_WHITE;
}

// The node a station view would show: ours if it reports environment metrics, otherwise the
// single node that does. More than one and a table serves better than a station.
static int envRichness(const NodeRow &r) {
  return (!isnan(r.temperature)) + (!isnan(r.humidity)) + (!isnan(r.pressure)) + (!isnan(r.iaq));
}

static NodeRow *stationNode() {
  NodeRow *mine = findNode(my_node_num);
  if (mine && mine->hasEnv)
    return mine;
  // Whichever node says the most: a BME680 reporting pressure and an index is a better
  // station than an SHTXX reporting two values. Ties go to the more recent reading.
  NodeRow *best = nullptr;
  int bestScore = -1;
  for (size_t i = 0; i < nodeCount; i++) {
    if (!nodes[i].hasEnv)
      continue;
    int score = envRichness(nodes[i]);
    if (score > bestScore || (score == bestScore && best && nodes[i].envTime > best->envTime)) {
      best = &nodes[i];
      bestScore = score;
    }
  }
  return best;
}

// Nodes newest first, connected radio on top.
static void sortedIndexes(size_t *out, size_t &count, RowFilter filter) {
  count = 0;
  for (size_t i = 0; i < nodeCount; i++) {
    if (filter == FilterEnv && !nodes[i].hasEnv) continue;
    if (filter == FilterAq && !nodes[i].hasAq) continue;
    out[count++] = i;
  }
  for (size_t i = 1; i < count; i++) {
    size_t key = out[i];
    size_t j = i;
    while (j > 0) {
      const NodeRow &a = nodes[out[j - 1]];
      const NodeRow &b = nodes[key];
      bool bFirst = (b.num == my_node_num && a.num != my_node_num) ||
        (a.num != my_node_num && b.lastHeard > a.lastHeard);
      if (!bFirst) break;
      out[j] = out[j - 1];
      j--;
    }
    out[j] = key;
  }
}

static void drawHeader() {
  tft.fillRect(0, 0, kWidth, kHeaderHeight, kPanel);
  tft.setTextFont(4);
  tft.setTextDatum(ML_DATUM);
  tft.setTextColor(kGreen, kPanel);
  static const char *const titles[] = {"Radio", "Nodes", "Environment", "Air Quality"};
  static_assert(sizeof(titles) / sizeof(titles[0]) == PageCount, "every Page needs a title");
  tft.drawString(titles[page], 8, kHeaderHeight / 2 + 1);

  // Status on the right: a dot plus a word.
  uint16_t dot;
  String status;
  if (lastRadioActivity == 0) {
    dot = kBad;
    status = "No radio";
  } else if (syncing) {
    dot = kWarn;
    status = "Syncing " + String(nodeCount);
  } else if (millis() - lastRadioActivity > 20UL * 60 * 1000) {
    dot = kWarn;
    status = "Quiet";
  } else {
    dot = kGreen;
    NodeRow *mine = findNode(my_node_num);
    status = mine ? String(mine->shortName) : "Live";
  }
  tft.setTextFont(2);
  tft.setTextDatum(MR_DATUM);
  tft.setTextColor(TFT_WHITE, kPanel);
  tft.drawString(status, kWidth - 8, kHeaderHeight / 2);
  int textWidth = tft.textWidth(status);
  tft.fillCircle(kWidth - 8 - textWidth - 10, kHeaderHeight / 2, 5, dot);
}

// The arrays are stored byte-swapped to suit the screen (see tools/make_logo_header.py).
static void drawBitmap(int x, int y, int w, int h, const uint16_t *pixels) {
  tft.pushImage(x, y, w, h, pixels);
}

static void drawSplash() {
  tft.fillScreen(TFT_BLACK);
  drawBitmap((kWidth - kPoweredSquareWidth) / 2, (240 - kPoweredSquareHeight) / 2,
    kPoweredSquareWidth, kPoweredSquareHeight, kPoweredSquare);
}

static void drawFooter() {
  int y = 240 - kFooterHeight;
  tft.fillRect(0, y, kWidth, kFooterHeight, TFT_BLACK);
  drawBitmap(6, y + (kFooterHeight - kPoweredBadgeHeight) / 2, kPoweredBadgeWidth, kPoweredBadgeHeight, kPoweredBadge);
  for (int i = 0; i < PageCount; i++) {
    int x = kWidth / 2 + (2 * i - (PageCount - 1)) * 8;
    if (i == page) tft.fillCircle(x, y + kFooterHeight / 2, 4, kGreen);
    else tft.drawCircle(x, y + kFooterHeight / 2, 4, kDim);
  }
}

static void drawBigReading(int x, int y, int w, int h, const char *label, const String &value, const char *unit,
                           uint16_t color, const String &note = String(), const uint8_t *icon = nullptr) {
  body.fillRoundRect(x, y, w, h, 8, kPanel);
  body.setTextDatum(TL_DATUM);
  body.setTextFont(2);
  body.setTextColor(kDim, kPanel);
  body.drawString(label, x + 10, y + 2);
  if (note.length()) {
    body.setTextDatum(TR_DATUM);
    body.drawString(note, x + w - 10, y + 2);
    body.setTextDatum(TL_DATUM);
  }
  // Under the label, never over it: font 2 is 16 tall and font 6 is 48, so h must be >= 68.
  body.setTextFont(6);
  body.setTextColor(color, kPanel);
  body.drawString(value, x + 10, y + 18);
  int right = x + 10 + body.textWidth(value);
  if (unit && *unit) {
    body.setTextFont(4);
    body.drawString(unit, right + 4, y + h - 30);
    right += 4 + body.textWidth(unit);
  }
  // The icon only earns its place if the text has not already taken it.
  if (icon && right < x + w - 44) body.drawBitmap(x + w - 44, y + h - 38, icon, 32, 32, kGreen);
}

static void drawTile(int x, int y, int w, int h, const char *label, const String &value, uint16_t color,
                     const uint8_t *icon = nullptr, int iconSize = 24) {
  body.fillRoundRect(x, y, w, h, 8, kPanel);
  body.setTextDatum(TL_DATUM);
  body.setTextFont(2);
  // The icon only earns its place if the label still fits beside it.
  const bool withIcon = icon && body.textWidth(label) <= w - 20 - iconSize - 8;
  if (withIcon) body.drawBitmap(x + w - iconSize - 8, y + 8, icon, iconSize, iconSize, color);
  body.setTextColor(kDim, kPanel);
  body.drawString(label, x + 10, y + 4);
  // The value sits on its own line below the label, bottom aligned. A short tile takes the
  // 16 tall font so the two lines still clear each other.
  const int labelBottom = y + 4 + 16;
  int top = y + h - 4 - 26;
  body.setTextFont(4);
  if (top < labelBottom) {
    body.setTextFont(2);
    top = y + h - 4 - 16;
  }
  if (body.textWidth(value) > w - 20 - (withIcon ? iconSize + 8 : 0)) body.setTextFont(2);
  body.setTextColor(color, kPanel);
  body.drawString(value, x + 10, top);
}

static String uptimeText(uint32_t seconds) {
  if (seconds == 0) return "-";
  if (seconds < 3600) return String(seconds / 60) + "m";
  if (seconds < 86400) return String(seconds / 3600) + "h " + String((seconds % 3600) / 60) + "m";
  return String(seconds / 86400) + "d " + String((seconds % 86400) / 3600) + "h";
}

static void drawRadioPage() {
  NodeRow *mine = findNode(my_node_num);
  if (mine == nullptr) {
    body.setTextDatum(MC_DATUM);
    body.setTextFont(2);
    body.setTextColor(kDim, TFT_BLACK);
    body.drawString(lastRadioActivity ? "Waiting for the radio's node list" : "Waiting for the radio", kWidth / 2, kBodyHeight / 2 - 10);
    body.drawString(String(kRadioBaud) + " baud, serial module in PROTO mode", kWidth / 2, kBodyHeight / 2 + 10);
    return;
  }
  float chUtil = localStats.valid ? localStats.chUtil : mine->chUtil;
  float airUtil = localStats.valid ? localStats.airUtil : mine->airUtil;

  // Three rows of tiles plus the status line below them have to fit in kBodyHeight (190).
  const int gap = 6, w = (kWidth - gap * 3) / 2, h = 52;
  int x1 = gap, x2 = gap * 2 + w;
  int y = 4;
  drawTile(x1, y, w, h, "Battery", batteryText(*mine), batteryColor(mine->battery));
  drawTile(x2, y, w, h, "Voltage", fmt(mine->voltage, 2, " V"), TFT_WHITE);
  y += h + gap;
  drawTile(x1, y, w, h, "Channel use", fmt(chUtil, 1, "%"), chUtil > 25 ? kWarn : TFT_WHITE);
  drawTile(x2, y, w, h, "Airtime TX", fmt(airUtil, 1, "%"), airUtil > 10 ? kWarn : TFT_WHITE);
  y += h + gap;
  String online = localStats.valid ? String(localStats.online) + " / " + String(localStats.total) : String(nodeCount);
  String packets = localStats.valid ? String(localStats.packetsRx) + " / " + String(localStats.packetsTx) : "-";
  drawTile(x1, y, w, h, localStats.valid ? "Nodes online" : "Nodes", online, TFT_WHITE);
  drawTile(x2, y, w, h, "Packets RX / TX", packets, TFT_WHITE);

  body.setTextFont(2);
  body.setTextDatum(TL_DATUM);
  body.setTextColor(kDim, TFT_BLACK);
  String line = String(mine->longName);
  if (localStats.valid) {
    line += "  up " + uptimeText(localStats.uptime);
    if (localStats.noiseFloor != 0) line += "  noise " + String(localStats.noiseFloor) + " dBm";
  }
  body.drawString(line, gap, y + h + 2);
}

static void drawColumnHeader(const char *const *labels, const int *xs, int count) {
  body.setTextFont(2);
  body.setTextColor(kDim, TFT_BLACK);
  for (int i = 0; i < count; i++) {
    body.setTextDatum(i == 0 ? TL_DATUM : TR_DATUM);
    body.drawString(labels[i], xs[i], 3);
  }
  body.drawFastHLine(0, kRowHeight - 1, kWidth, kPanel);
}

static void drawNameCell(const NodeRow &row, int y) {
  body.fillCircle(14, y + kRowHeight / 2, 7, nodeColor(row.num));
  body.drawCircle(14, y + kRowHeight / 2, 7, TFT_WHITE);
  body.setTextDatum(TL_DATUM);
  body.setTextColor(row.num == my_node_num ? kGreen : TFT_WHITE, TFT_BLACK);
  body.drawString(row.shortName, 28, y + 3);
}

static void drawEmpty(const char *line1, const char *line2) {
  body.setTextDatum(MC_DATUM);
  body.setTextFont(2);
  body.setTextColor(kDim, TFT_BLACK);
  body.drawString(line1, kWidth / 2, kBodyHeight / 2 - 10);
  body.drawString(line2, kWidth / 2, kBodyHeight / 2 + 10);
}

static void clampScroll(size_t count) {
  int maxScroll = max(0, (int)count - kVisibleRows);
  scroll = constrain(scroll, 0, maxScroll);
}

static void drawNodesPage() {
  static size_t order[kMaxNodes];
  size_t count;
  sortedIndexes(order, count, FilterAll);
  if (count == 0) {
    drawEmpty("No nodes yet", "They appear once the radio sends its node list");
    return;
  }
  clampScroll(count);
  const char *labels[] = {"Node", "Battery", "Ch use", "Air TX", "Heard"};
  const int xs[] = {8, 140, 200, 256, 312};
  drawColumnHeader(labels, xs, 5);
  for (int i = 0; i < kVisibleRows && scroll + i < (int)count; i++) {
    const NodeRow &row = nodes[order[scroll + i]];
    int y = kRowHeight * (i + 1);
    drawNameCell(row, y);
    body.setTextDatum(TR_DATUM);
    body.setTextColor(batteryColor(row.battery), TFT_BLACK);
    body.drawString(batteryText(row), xs[1], y + 3);
    body.setTextColor(TFT_WHITE, TFT_BLACK);
    body.drawString(fmt(row.chUtil, 1, "%"), xs[2], y + 3);
    body.drawString(fmt(row.airUtil, 1, "%"), xs[3], y + 3);
    body.setTextColor(kDim, TFT_BLACK);
    body.drawString(age(row.lastHeard), xs[4], y + 3);
  }
}

// One temperature history, for whichever node the station view is showing. Per-node would
// be 120 rings to draw one of them. Reset when the featured node changes.
static constexpr uint8_t kHistLen = 64;
static int16_t histTemp[kHistLen]; // tenths of a degree C
static uint8_t histCount = 0;
static uint32_t histNode = 0;
static uint32_t histLastTime = 0;

static void histAdd(int16_t v) {
  if (histCount < kHistLen) {
    histTemp[histCount++] = v;
  } else {
    memmove(histTemp, histTemp + 1, (kHistLen - 1) * sizeof(int16_t));
    histTemp[kHistLen - 1] = v;
  }
}

static void histLoadLine(const char *line) {
  char field[24];
  if (!csvField(line, 1, field, sizeof(field))) return;
  if (strtoul(field, nullptr, 10) != histNode) return;
  if (!csvField(line, 3, field, sizeof(field)) || field[0] == '\0') return;
  histAdd((int16_t)lroundf(atof(field) * 10.0f));
  if (csvField(line, 0, field, sizeof(field))) histLastTime = strtoul(field, nullptr, 10);
}

// Rebuild one node's trend from the log, so a reboot or a reflash doesn't start the
// sparkline from nothing. The tail holds far more than kHistLen samples.
static void histLoad(uint32_t node) {
  histCount = 0;
  histLastTime = 0;
  histNode = node;
  logScanTail(kHistScanBytes, histLoadLine);
}

// Called as readings arrive rather than as the view draws: leaving the page and coming back
// must not cost the readings that landed meanwhile, and only a reload could recover them.
static void histTrack(const NodeRow &row) {
  if (row.num != histNode || isnan(row.temperature) || row.envTime == histLastTime) return;
  histLastTime = row.envTime;
  histAdd((int16_t)lroundf(row.temperature * 10.0f));
}

static void histPush(const NodeRow &row) {
  if (row.num != histNode) histLoad(row.num);
  histTrack(row);
}

static void drawSparkline(int x, int y, int w, int h) {
  body.fillRoundRect(x, y, w, h, 6, kPanel);
  body.setTextFont(2);
  body.setTextColor(kDim, kPanel);
  if (histCount < 2) {
    body.setTextDatum(ML_DATUM);
    body.drawString("Temperature trend builds as readings arrive", x + 8, y + h / 2);
    return;
  }
  int16_t lo = histTemp[0], hi = histTemp[0];
  for (uint8_t i = 1; i < histCount; i++) {
    if (histTemp[i] < lo) lo = histTemp[i];
    if (histTemp[i] > hi) hi = histTemp[i];
  }
  int16_t span = hi - lo;
  if (span < 2) span = 2; // a flat trace sits mid-height rather than on an edge

  const int padX = 6, padY = 5;
  const int plotX = x + padX, plotW = w - padX * 2 - 34;
  const int plotY = y + padY, plotH = h - padY * 2;
  int prevX = plotX, prevY = 0;
  for (uint8_t i = 0; i < histCount; i++) {
    int px = plotX + (histCount == 1 ? 0 : (int32_t)i * (plotW - 1) / (histCount - 1));
    int py = plotY + plotH - 1 - (int32_t)(histTemp[i] - lo) * (plotH - 1) / span;
    if (i)
      body.drawLine(prevX, prevY, px, py, kGreen);
    prevX = px;
    prevY = py;
  }
  // Range, so the trace has a scale rather than being pure shape.
  float loD = kFahrenheit ? lo / 10.0f * 9 / 5 + 32 : lo / 10.0f;
  float hiD = kFahrenheit ? hi / 10.0f * 9 / 5 + 32 : hi / 10.0f;
  body.setTextDatum(TR_DATUM);
  body.drawString(String(hiD, 1), x + w - 6, y + 2);
  body.setTextDatum(BR_DATUM);
  body.drawString(String(loD, 1), x + w - 6, y + h - 2);
}

// Magnus-Tetens with the Sonntag 1990 coefficients, within about 0.4 C over -45..60 C.
// No Meshtastic sensor reports dew point, so it is derived from what they do report.
static float dewPointC(float tempC, float rh) {
  if (isnan(tempC) || isnan(rh) || rh <= 0.0f || rh > 100.0f) return NAN;
  const float b = 17.62f, c = 243.12f;
  float g = logf(rh / 100.0f) + (b * tempC) / (c + tempC);
  return (c * g) / (b - g);
}

// A barometer dial reading, not a forecast: the pressure bands a mechanical barometer
// prints as Fair / Change / Rain, with rain becoming snow below freezing.
static const uint8_t *conditionIcon(const NodeRow &row) {
  const bool freezing = !isnan(row.temperature) && row.temperature <= 0.0f;
  if (isnan(row.pressure)) return freezing ? kIconSnowflake32 : kIconThermometer32;
  if (row.pressure >= 1023.0f) return kIconSun32;
  if (row.pressure >= 1013.0f) return kIconCloudSun32;
  if (row.pressure >= 1000.0f) return kIconCloud32;
  if (row.pressure >= 990.0f) return freezing ? kIconSnow32 : kIconRain32;
  return kIconStorm32;
}

static void drawStationView(const NodeRow &row) {
  histPush(row);
  const int gap = 6, half = (kWidth - gap * 3) / 2;
  const int x1 = gap, x2 = gap * 2 + half;

  // Which node and how fresh goes beside the heading. On its own line it cost a whole row
  // and, at kBodyHeight - 16, drew straight through the sparkline.
  float temp = kFahrenheit && !isnan(row.temperature) ? row.temperature * 9 / 5 + 32 : row.temperature;
  drawBigReading(x1, 2, kWidth - gap * 2, 68, "Temperature", fmt(temp, 1, ""), kFahrenheit ? "F" : "C", TFT_WHITE,
                 String(row.shortName) + "  " + age(row.envTime), conditionIcon(row));

  // Three across: dew point is derived rather than measured, but it is the one that says
  // how the air actually feels, so it earns a tile of its own.
  const int third = (kWidth - gap * 4) / 3;
  const int t1 = gap, t2 = gap * 2 + third, t3 = gap * 3 + third * 2;
  drawTile(t1, 74, third, 50, "Humidity", fmt(row.humidity, 0, "%"), TFT_WHITE, kIconHumidity16, 16);
  if (!isnan(row.humidity)) {
    // A bar along the bottom of the tile: the number is the reading, this is the feel of it.
    int barW = (int)((third - 20) * constrain(row.humidity, 0.0f, 100.0f) / 100.0f);
    body.fillRect(t1 + 10, 74 + 50 - 4, third - 20, 3, TFT_BLACK);
    body.fillRect(t1 + 10, 74 + 50 - 4, barW, 3, kGreen);
  }
  float dew = dewPointC(row.temperature, row.humidity);
  if (kFahrenheit && !isnan(dew)) dew = dew * 9 / 5 + 32;
  drawTile(t2, 74, third, 50, "Dew point", fmt(dew, 0, kFahrenheit ? "F" : "C"), TFT_WHITE,
           kIconDroplet16, 16);
  drawTile(t3, 74, third, 50, "Pressure hPa", fmt(row.pressure, 0, ""), TFT_WHITE, kIconGauge16, 16);

  int sparkY = 128, sparkH = 60;
  if (!isnan(row.iaq) || !isnan(row.voc)) {
    // IAQ is 0-clean; the VOC Index is relative to that node's own baseline, where 100 is
    // normal. Different scales, so they get their own tiles rather than one shared label.
    drawTile(x1, 128, half, 40, "IAQ", fmt(row.iaq, 0, ""), isnan(row.iaq) || row.iaq <= 150 ? TFT_WHITE : kWarn,
             kIconHaze24);
    drawTile(x2, 128, half, 40, "VOC Index", fmt(row.voc, 0, ""), isnan(row.voc) || row.voc <= 150 ? TFT_WHITE : kWarn,
             kIconHaze24);
    sparkY = 172;
    sparkH = 16;
  }
  drawSparkline(x1, sparkY, kWidth - gap * 2, sparkH);
}

static void drawEnvironmentPage() {
  if (const NodeRow *station = envStationView ? stationNode() : nullptr) {
    drawStationView(*station);
    return;
  }
  static size_t order[kMaxNodes];
  size_t count;
  sortedIndexes(order, count, FilterEnv);
  if (count == 0) {
    drawEmpty("No environment readings yet", "Nodes with sensors send them every 30 min");
    return;
  }
  clampScroll(count);
  const char *labels[] = {"Node", "Temp", "Humidity", "Pressure", "Age"};
  const int xs[] = {8, 140, 210, 278, 312};
  drawColumnHeader(labels, xs, 5);
  for (int i = 0; i < kVisibleRows && scroll + i < (int)count; i++) {
    const NodeRow &row = nodes[order[scroll + i]];
    int y = kRowHeight * (i + 1);
    drawNameCell(row, y);
    float temp = kFahrenheit && !isnan(row.temperature) ? row.temperature * 9 / 5 + 32 : row.temperature;
    body.setTextDatum(TR_DATUM);
    body.setTextColor(TFT_WHITE, TFT_BLACK);
    body.drawString(fmt(temp, 1, kFahrenheit ? " F" : " C"), xs[1], y + 3);
    body.drawString(fmt(row.humidity, 0, "%"), xs[2], y + 3);
    body.drawString(fmt(row.pressure, 0, ""), xs[3], y + 3);
    body.setTextColor(kDim, TFT_BLACK);
    body.drawString(age(row.envTime), xs[4], y + 3);
  }
}

// The EPA index is defined on a 24 hour average, so this is its realtime form: a NowCast over
// the last 12 hourly means, taken as the worse of the PM2.5 and PM10 sub-indices. Nodes that
// report too rarely to fill that window simply get no index, which the gate decides for us.
static int16_t aqiFor(const NodeRow &row) {
  const uint32_t now = nowEpoch();
  if (now == 0) return aqi::kUnavailable;
  return aqi::worst(aqi::fromPm25(pm25History.concentration(row.num, now)),
                    aqi::fromPm100(pm10History.concentration(row.num, now)));
}

static uint16_t aqiColor(int16_t index) {
  if (index == aqi::kUnavailable) return kDim;
  switch (aqi::band(index)) {
  case aqi::Good: return kGreen;
  case aqi::Moderate: return TFT_WHITE;
  case aqi::UnhealthySensitive: return kWarn;
  default: return kBad;
  }
}

// Prefer a node we can actually index; otherwise the one reporting the most.
static NodeRow *aqStationNode() {
  NodeRow *best = nullptr;
  int bestScore = -1;
  for (size_t i = 0; i < nodeCount; i++) {
    NodeRow &r = nodes[i];
    if (!r.hasAq) continue;
    int score = (aqiFor(r) != aqi::kUnavailable) * 8 + (!isnan(r.pm25)) + (!isnan(r.pm100)) +
                (!isnan(r.co2)) + (!isnan(r.voc)) + (!isnan(r.hcho));
    if (score > bestScore || (score == bestScore && best && r.aqTime > best->aqTime)) {
      bestScore = score;
      best = &r;
    }
  }
  return best;
}

static void drawAqStationView(const NodeRow &row) {
  const int gap = 6;
  const int16_t index = aqiFor(row);
  const uint32_t now = nowEpoch();
  const float nowcast = pm25History.concentration(row.num, now);

  String value = index == aqi::kUnavailable ? String("--") : String(index);
  String note = String(row.shortName) + "  " + age(row.aqTime);
  drawBigReading(gap, 2, kWidth - gap * 2, 68, "Air Quality Index", value,
                 index == aqi::kUnavailable ? "" : aqi::bandLabelShort(aqi::band(index)), aqiColor(index), note,
                 kIconHaze32);

  // The raw reading is the present; the NowCast is what the index is actually computed on, so
  // show both rather than leaving the reader to wonder why they differ.
  const int third = (kWidth - gap * 4) / 3;
  const int t1 = gap, t2 = gap * 2 + third, t3 = gap * 3 + third * 2;
  drawTile(t1, 74, third, 50, "PM2.5 now", fmt(row.pm25, 0, ""), TFT_WHITE);
  drawTile(t2, 74, third, 50, "PM10 now", fmt(row.pm100, 0, ""), TFT_WHITE);
  drawTile(t3, 74, third, 50, "PM2.5 12h", fmt(nowcast, 1, ""), aqiColor(index));

  // Three empty tiles say less than one line explaining the index, so the gas row only
  // appears when there is a gas to put in it.
  if (!isnan(row.co2) || !isnan(row.voc) || !isnan(row.hcho)) {
    drawTile(t1, 128, third, 50, "CO2 ppm", fmt(row.co2, 0, ""), TFT_WHITE);
    drawTile(t2, 128, third, 50, "VOC Index", fmt(row.voc, 0, ""),
             isnan(row.voc) || row.voc <= 150 ? TFT_WHITE : kWarn);
    drawTile(t3, 128, third, 50, "HCHO ppb", fmt(row.hcho, 0, ""), TFT_WHITE);
    return;
  }

  body.setTextDatum(TL_DATUM);
  body.setTextFont(2);
  body.setTextColor(kDim, TFT_BLACK);
  if (index == aqi::kUnavailable) {
    body.drawString(String("Needs 2 of the last 3 hours, holding ") +
                        max(pm25History.hoursHeld(row.num), pm10History.hoursHeld(row.num)) + "/12",
                    gap + 4, 132);
  } else {
    body.drawString("NowCast over 12 hourly means, EPA 2024 bands", gap + 4, 132);
  }
}

static void drawAirQualityPage() {
  static size_t order[kMaxNodes];
  size_t count;
  sortedIndexes(order, count, FilterAq);
  if (count == 0) {
    drawEmpty("No air quality readings yet", "Nodes with PM or CO2 sensors send them every 30 min");
    return;
  }
  if (aqStationView) {
    if (const NodeRow *station = aqStationNode()) {
      drawAqStationView(*station);
      return;
    }
  }
  clampScroll(count);
  const char *labels[] = {"Node", "PM2.5", "PM10", "CO2", "VOC", "HCHO", "Age"};
  const int xs[] = {8, 112, 156, 200, 244, 288, 318};
  drawColumnHeader(labels, xs, 7);
  for (int i = 0; i < kVisibleRows && scroll + i < (int)count; i++) {
    const NodeRow &row = nodes[order[scroll + i]];
    int y = kRowHeight * (i + 1);
    drawNameCell(row, y);
    body.setTextDatum(TR_DATUM);
    body.setTextColor(TFT_WHITE, TFT_BLACK);
    body.drawString(fmt(row.pm25, 0, ""), xs[1], y + 3);
    body.drawString(fmt(row.pm100, 0, ""), xs[2], y + 3);
    body.drawString(fmt(row.co2, 0, ""), xs[3], y + 3);
    body.drawString(fmt(row.voc, 0, ""), xs[4], y + 3);
    body.drawString(fmt(row.hcho, 0, ""), xs[5], y + 3);
    body.setTextColor(kDim, TFT_BLACK);
    body.drawString(age(row.aqTime), xs[6], y + 3);
  }
}

static void screenStats() {
  Serial.print("sprite ");
  Serial.print(spriteOk ? "ok" : "FAILED");
  Serial.print(", free RAM ");
  Serial.print(freeRam());
  Serial.print(", draws ");
  Serial.print(drawCount);
  Serial.print(", page ");
  Serial.print((int)page);
  Serial.print(", nodes ");
  Serial.print(nodeCount);
  Serial.print(", mynode ");
  Serial.print(my_node_num);
  Serial.print(", nodeReport ");
  Serial.print(haveNodeReport ? "yes" : "no");
  Serial.print(", lastRadioMs ");
  Serial.print(lastRadioActivity);
  Serial.print(", clock ");
  Serial.println(nowEpoch());
}

static void drawAll() {
  drawCount++;
  drawHeader();
  body.fillSprite(TFT_BLACK);
  switch (page) {
  case PageRadio: drawRadioPage(); break;
  case PageNodes: drawNodesPage(); break;
  case PageEnvironment: drawEnvironmentPage(); break;
  case PageAirQuality: drawAirQualityPage(); break;
  default: break;
  }
  body.pushSprite(0, kHeaderHeight);
  drawFooter();
}

// ---- Buttons -------------------------------------------------------------------

struct Button {
  uint8_t pin;
  bool wasDown;
  uint32_t changedAt;
};

static Button buttons[] = {
  {WIO_5S_LEFT, false, 0}, {WIO_5S_RIGHT, false, 0}, {WIO_5S_UP, false, 0}, {WIO_5S_DOWN, false, 0},
  {WIO_KEY_C, false, 0}, {WIO_KEY_B, false, 0}, {WIO_KEY_A, false, 0}, {WIO_5S_PRESS, false, 0},
};

static void setPage(int newPage) {
  page = (Page)((newPage + PageCount) % PageCount);
  scroll = 0;
  dirty = true;
}

static void onPress(uint8_t pin) {
  switch (pin) {
  case WIO_5S_LEFT: setPage(page - 1); break;
  case WIO_5S_RIGHT: setPage(page + 1); break;
  case WIO_5S_UP: scroll = max(0, scroll - kVisibleRows / 2); dirty = true; break;
  case WIO_5S_DOWN: scroll += kVisibleRows / 2; dirty = true; break;  // clamped when drawn
  // One button for "show me the detail", on whichever page offers one.
  case WIO_5S_PRESS:
    if (page == PageEnvironment) envStationView = !envStationView;
    else if (page == PageAirQuality) aqStationView = !aqStationView;
    dirty = true;
    break;
  case WIO_KEY_C: setPage(PageRadio); break;
  case WIO_KEY_B: setPage(PageNodes); break;
  // Already there: toggle the station view rather than re-selecting the same page.
  case WIO_KEY_A:
    if (page == PageEnvironment) {
      envStationView = !envStationView;
      dirty = true;
    } else {
      setPage(PageEnvironment);
    }
    break;
  }
}

static void pollButtons() {
  uint32_t now = millis();
  for (Button &b : buttons) {
    bool down = digitalRead(b.pin) == LOW;
    if (down != b.wasDown && now - b.changedAt > 30) {
      b.wasDown = down;
      b.changedAt = now;
      if (down) onPress(b.pin);
    }
  }
}

// ---- Arduino -------------------------------------------------------------------

void setup() {
  Serial.begin(115200);
  for (Button &b : buttons) pinMode(b.pin, INPUT_PULLUP);

  tft.begin();
  tft.setRotation(3);
  tft.fillScreen(TFT_BLACK);
  body.setColorDepth(8);
  // A failed sprite allocation makes every body.* call a silent no-op, which would show a
  // blank page under a working header and no error anywhere. Check it and say so.
  spriteOk = body.createSprite(kWidth, kBodyHeight) != nullptr;
  logBegin();
  aqiLoad();
  screenStats();
  drawSplash();
  delay(2500);
  tft.fillScreen(TFT_BLACK);

  // Pins are fixed to Serial1 on SAMD boards; the arguments are ignored.
  mt_serial_init(-1, -1, kRadioBaud);
  set_portnum_callback(onPacket);
  set_text_message_callback(onText);
  drawAll();
}

void loop() {
  uint32_t now = millis();
  mt_loop(now);
  pollButtons();
  pollSerialCommand();
  logSyncDue();
  // A report can finish inside mt_loop and set lastReportDone past the time read above.
  now = millis();

  bool due;
  if (syncing) {
    // The radio restarts its stream on every request, so while a report is coming in only
    // ask again once it has stalled: no node for kNodeReportRetryMs. A large node list can
    // take well over that to stream in full at this baud rate.
    due = now - lastReportProgress > kNodeReportRetryMs;
  } else {
    uint32_t interval = haveNodeReport ? kNodeReportIntervalMs : kNodeReportRetryMs;
    uint32_t since = haveNodeReport ? lastReportDone : lastReportRequest;
    due = lastReportRequest == 0 ||
      (now - since > interval && now - lastReportRequest > kNodeReportRetryMs / 2);
  }
  if (due) {
    lastReportRequest = now;
    lastReportProgress = now;
    if (mt_request_node_report(onNodeReport)) {
      syncing = true;
      dirty = true;
    }
  }

  // Redraw on change, at most twice a second (every 2 s while the node list is
  // streaming in, so drawing doesn't starve the serial buffer), and every 30 s so
  // the ages tick over.
  static uint32_t lastDraw = 0;
  uint32_t minGap = syncing ? 2000 : 500;
  if ((dirty && now - lastDraw > minGap) || now - lastDraw > 30000) {
    dirty = false;
    lastDraw = now;
    drawAll();
  }
}

#else

// Not a Wio Terminal: nothing to drive.
void setup() {
  Serial.begin(115200);
}

void loop() {
  Serial.println("The WioTerminalDashboard example needs a Seeed Wio Terminal.");
  delay(5000);
}

#endif
