// EPA Air Quality Index, and the NowCast that makes it reportable in real time.
//
// The breakpoints are the March 2024 revision: PM2.5's Good/Moderate cut moved from 12.0 to
// 9.0, so a table copied from older material reads 12.0 ug/m3 as the top of Good when it is
// now 56. Kept Arduino-free so it mirrors the firmware's AirQualityBands/NowCast line for line.

#pragma once

#include <math.h>
#include <stdint.h>
#include <string.h>

namespace aqi {

enum Band { Good, Moderate, UnhealthySensitive, Unhealthy, VeryUnhealthy, Hazardous };
static constexpr int16_t kUnavailable = -1;

struct Breakpoint {
  float cLow, cHigh;
  int16_t iLow, iHigh;
};

// 24-hour PM2.5, 40 CFR 58 Appendix G as amended in 2024.
static const Breakpoint kPm25[] = {
  {0.0f, 9.0f, 0, 50},       {9.1f, 35.4f, 51, 100},     {35.5f, 55.4f, 101, 150},
  {55.5f, 125.4f, 151, 200}, {125.5f, 225.4f, 201, 300}, {225.5f, 325.4f, 301, 500},
};

// 24-hour PM10. The current AQS table collapses the top into one 301-500 band.
static const Breakpoint kPm100[] = {
  {0.0f, 54.0f, 0, 50},       {55.0f, 154.0f, 51, 100},   {155.0f, 254.0f, 101, 150},
  {255.0f, 354.0f, 151, 200}, {355.0f, 424.0f, 201, 300}, {425.0f, 604.0f, 301, 500},
};

inline int16_t lookup(float c, const Breakpoint *table, size_t n) {
  if (isnan(c) || c < 0.0f) return kUnavailable;
  if (c > table[n - 1].cHigh) return 500;  // off the top of the table, not an error
  for (size_t i = 0; i < n; i++) {
    if (c <= table[i].cHigh) {
      const Breakpoint &b = table[i];
      return (int16_t)lroundf((b.iHigh - b.iLow) / (b.cHigh - b.cLow) * (c - b.cLow) + b.iLow);
    }
  }
  return kUnavailable;
}

// EPA truncates PM2.5 to one decimal before the lookup, which also closes the gap the table
// leaves between one band's top (9.0) and the next band's bottom (9.1).
inline int16_t fromPm25(float ugm3) {
  if (isnan(ugm3) || ugm3 < 0.0f) return kUnavailable;
  return lookup(floorf(ugm3 * 10.0f) / 10.0f, kPm25, sizeof(kPm25) / sizeof(kPm25[0]));
}

inline int16_t fromPm100(float ugm3) {
  if (isnan(ugm3) || ugm3 < 0.0f) return kUnavailable;
  return lookup(floorf(ugm3), kPm100, sizeof(kPm100) / sizeof(kPm100[0]));
}

// The AQI is the worst pollutant, never a blend.
inline int16_t worst(int16_t a, int16_t b) {
  if (a == kUnavailable) return b;
  if (b == kUnavailable) return a;
  return a > b ? a : b;
}

inline Band band(int16_t index) {
  if (index <= 50) return Good;
  if (index <= 100) return Moderate;
  if (index <= 150) return UnhealthySensitive;
  if (index <= 200) return Unhealthy;
  if (index <= 300) return VeryUnhealthy;
  return Hazardous;
}

inline const char *bandLabel(Band b) {
  switch (b) {
  case Good: return "Good";
  case Moderate: return "Moderate";
  case UnhealthySensitive: return "Unhealthy for Sensitive Groups";
  case Unhealthy: return "Unhealthy";
  case VeryUnhealthy: return "Very Unhealthy";
  default: return "Hazardous";
  }
}

inline const char *bandLabelShort(Band b) {
  switch (b) {
  case Good: return "Good";
  case Moderate: return "Moderate";
  case UnhealthySensitive: return "Sensitive";
  case Unhealthy: return "Unhealthy";
  case VeryUnhealthy: return "Very Unhealthy";
  default: return "Hazardous";
  }
}

// AirNow's NowCast: a weighted average of the last 12 hourly concentrations, weighted by how
// much the air is moving. Steady air averages all 12 nearly evenly; a rising plume collapses
// toward the most recent hour instead of being flattened by stale ones.
class NowCast {
 public:
  static constexpr uint8_t kHours = 12;

  void reset() {
    for (uint8_t i = 0; i < kHours; i++) {
      sum[i] = 0.0f;
      count[i] = 0;
    }
    newestHour = 0;
    seeded = false;
  }

  // epochSec picks the hour the sample lands in; several samples in one hour are averaged.
  void add(uint32_t epochSec, float ugm3) {
    if (isnan(ugm3) || ugm3 < 0.0f) return;
    const uint32_t hour = epochSec / 3600;
    if (!seeded) {
      newestHour = hour;
      seeded = true;
    } else if (hour > newestHour) {
      const uint32_t shift = hour - newestHour;
      if (shift >= kHours) {
        reset();
        newestHour = hour;
        seeded = true;
      } else {
        for (int8_t i = kHours - 1; i >= (int8_t)shift; i--) {
          sum[i] = sum[i - shift];
          count[i] = count[i - shift];
        }
        for (uint32_t i = 0; i < shift; i++) {
          sum[i] = 0.0f;
          count[i] = 0;
        }
        newestHour = hour;
      }
    } else if (newestHour - hour >= kHours) {
      return;  // older than the window
    }
    const uint32_t slot = newestHour - hour;
    sum[slot] += ugm3;
    count[slot]++;
  }

  // NaN when there is not enough recent history to report. Pass the current time: hours age
  // out on their own, so a sensor that went quiet stops being reported as current.
  float concentration(uint32_t epochSec) const {
    if (!seeded) return NAN;
    const uint32_t hour = epochSec / 3600;
    if (hour < newestHour) return NAN;  // time went backwards; refuse rather than invent an age
    const uint32_t offset = hour - newestHour;
    if (offset >= kHours) return NAN;

    float hourly[kHours];
    uint8_t ages[kHours];
    uint8_t n = 0, recent = 0;
    for (uint8_t i = 0; i < kHours; i++) {
      const uint32_t age = offset + i;
      if (age >= kHours || count[i] == 0) continue;
      hourly[n] = sum[i] / count[i];
      ages[n] = (uint8_t)age;
      if (age < 3) recent++;
      n++;
    }
    // AirNow publishes the window and the weight but no validity rule, so this gate is ours:
    // without two of the three most recent hours the stored hours are too stale to describe
    // air that may have changed since.
    if (n < 2 || recent < 2) return NAN;

    float lo = hourly[0], hi = hourly[0];
    for (uint8_t i = 1; i < n; i++) {
      if (hourly[i] < lo) lo = hourly[i];
      if (hourly[i] > hi) hi = hourly[i];
    }
    float w = hi > 0.0f ? 1.0f - (hi - lo) / hi : 1.0f;
    if (w < 0.5f) w = 0.5f;
    if (w > 1.0f) w = 1.0f;

    float num = 0.0f, den = 0.0f;
    for (uint8_t i = 0; i < n; i++) {
      const float weight = powf(w, ages[i]);
      num += hourly[i] * weight;
      den += weight;
    }
    return den > 0.0f ? num / den : NAN;
  }

  uint8_t hoursHeld() const {
    uint8_t n = 0;
    for (uint8_t i = 0; i < kHours; i++)
      if (count[i]) n++;
    return n;
  }

 private:
  float sum[kHours] = {};
  uint16_t count[kHours] = {};
  uint32_t newestHour = 0;  // slot i holds hour (newestHour - i)
  bool seeded = false;
};

// History for the few nodes that actually report PM2.5, with least-recently-heard eviction.
class NowCastSet {
 public:
  static constexpr uint8_t kNodes = 6;

  void add(uint32_t node, uint32_t epochSec, float ugm3) {
    if (epochSec == 0 || isnan(ugm3) || ugm3 < 0.0f) return;
    int8_t slot = find(node);
    if (slot < 0) {
      for (uint8_t i = 0; i < kNodes; i++)
        if (!slots[i].used) { slot = (int8_t)i; break; }
    }
    if (slot < 0) {
      slot = 0;
      for (uint8_t i = 1; i < kNodes; i++)
        if (slots[i].lastEpoch < slots[slot].lastEpoch) slot = (int8_t)i;
    }
    if (!slots[slot].used || slots[slot].node != node) {
      slots[slot].used = true;
      slots[slot].node = node;
      slots[slot].lastEpoch = 0;
      slots[slot].history.reset();
    }
    if (epochSec > slots[slot].lastEpoch) slots[slot].lastEpoch = epochSec;
    slots[slot].history.add(epochSec, ugm3);
  }

  float concentration(uint32_t node, uint32_t epochSec) const {
    const int8_t slot = find(node);
    return slot < 0 ? NAN : slots[slot].history.concentration(epochSec);
  }

  uint8_t hoursHeld(uint32_t node) const {
    const int8_t slot = find(node);
    return slot < 0 ? 0 : slots[slot].history.hoursHeld();
  }

  bool nodeAt(uint8_t i, uint32_t &node) const {
    if (i >= kNodes || !slots[i].used) return false;
    node = slots[i].node;
    return true;
  }

 private:
  struct Slot {
    uint32_t node = 0;
    uint32_t lastEpoch = 0;
    bool used = false;
    NowCast history;
  };
  Slot slots[kNodes];

  int8_t find(uint32_t node) const {
    for (uint8_t i = 0; i < kNodes; i++)
      if (slots[i].used && slots[i].node == node) return (int8_t)i;
    return -1;
  }
};

}  // namespace aqi
