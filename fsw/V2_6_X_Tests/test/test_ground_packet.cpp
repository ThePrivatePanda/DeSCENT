// The 12-byte ground packet against bytes worked out from the layout by hand (a short Python script,
// not this encoder), and each log scale's edges. Once per board, 2.7.1 has no sun codes
//   for b in 1 2; do g++ -std=gnu++17 -Wall -Wextra -Itest/mock -I../V2_6_X_Code/src -I../V2_6_X_Code/src/app -DCHIPSAT_BOARD=$b test/test_ground_packet.cpp ../V2_6_X_Code/src/app/Telemetry.cpp -o /tmp/ground$b && /tmp/ground$b; done
#include <stdint.h>
#include <cstdio>
#include <cstring>
#include "Telemetry.h"

using ChipSatSensors::SensorData;
using ChipSatTelemetry::kGroundPacketBytes;

static int failures = 0, checks = 0;
static void check(bool ok, const char *what) {
  ++checks; if (!ok) ++failures;
  printf("%s %s\n", ok ? "ok  " : "FAIL", what);
}

static constexpr bool kSun = CHIPSAT_BOARD == CHIPSAT_BOARD_V272;

static void encode(const SensorData &d, uint8_t csid, uint32_t fixAgeMs, uint8_t copy, uint8_t (&out)[kGroundPacketBytes]) {
  ChipSatTelemetry::encodeGroundPacket(d, csid, fixAgeMs, out);
  if (copy != 0) {
    ChipSatTelemetry::setGroundPacketCopy(out, copy);
  }
}

static bool bytesAre(const uint8_t (&got)[kGroundPacketBytes], const uint8_t (&want)[kGroundPacketBytes]) {
  if (memcmp(got, want, kGroundPacketBytes) == 0) {
    return true;
  }
  printf("     got ");
  for (uint8_t b : got) {
    printf(" %02X", b);
  }
  printf("\n     want");
  for (uint8_t b : want) {
    printf(" %02X", b);
  }
  printf("\n");
  return false;
}

static uint32_t statusOf(const uint8_t (&p)[kGroundPacketBytes]) {
  return p[7] | p[8] << 8 | p[9] << 16;
}

// A held fix at Ithaca 3 min old, hAcc 4.5 m, 80 %, 21.3 C, the sun at 5 mV on top and 400 underneath
static SensorData ithaca() {
  SensorData d;
  d.gps.latitudeE7 = 424433500;
  d.gps.longitudeE7 = -765018800;
  d.gps.horizontalAccuracyMm = 4500;
  d.stateOfCharge.cellPercentage = 80.0f;
  d.stateOfCharge.valid = true;
  d.environmental.temperatureC = 21.3f;
  d.environmental.valid = true;
  d.sun.topMv = 5;
  d.sun.bottomMv = 400;
  d.sun.valid = true;
  return d;
}

int main() {
  printf("board %s\n", kSun ? "2.7.2" : "2.7.1");
  const uint8_t check9[9] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
  check(ChipSatTelemetry::calculateCRC8(check9, sizeof check9) == 0xF4, "CRC-8/SMBUS check value of 123456789 is F4");

  uint8_t p[kGroundPacketBytes];
  encode(ithaca(), 21, 180000, 0, p);
  const uint8_t ithaca272[kGroundPacketBytes] = {0x15, 0x27, 0x5D, 0x3C, 0x42, 0x99, 0xC9, 0xF2, 0xB8, 0x08, 0x7B, 0x77};
  const uint8_t ithaca271[kGroundPacketBytes] = {0x15, 0x27, 0x5D, 0x3C, 0x42, 0x99, 0xC9, 0xF2, 0xBF, 0x08, 0x7B, 0x61};
  check(bytesAre(p, kSun ? ithaca272 : ithaca271), "Ithaca: position, 80 % is 50, sun 5 and 400 mV codes 3 and 14 (15 on 2.7.1), 3 min code 2, 4.5 m code 2, 21.3 C is 122.6 -> 123");

  encode(ithaca(), 21, 180000, 5, p);
  const uint8_t copy5[kGroundPacketBytes] = {0x15, 0x27, 0x5D, 0x3C, 0x42, 0x99, 0xC9, 0xF2, 0xB8, 0xA8, 0x7B, 0x6F};
  if (kSun) {
    check(bytesAre(p, copy5), "copy 5: only byte 9's top three bits and the CRC change");
  } else {
    check(statusOf(p) >> 21 == 5 && p[11] == ChipSatTelemetry::calculateCRC8(p, 11), "copy 5 in the top three status bits, the CRC over it");
  }

  SensorData none;
  encode(none, 9, 0, 0, p);
  const uint8_t empty[kGroundPacketBytes] = {0x09, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0x03, 0xFF, 0xD1};
  check(bytesAre(p, empty), "nothing known: no position (0, 0, fix age 15), no gauge 63, no sun 15, no temperature 255");

  SensorData sat = ithaca();
  sat.gps.latitudeE7 = 950000000;
  sat.gps.longitudeE7 = -2000000000;
  sat.gps.horizontalAccuracyMm = 50000;
  sat.stateOfCharge.cellPercentage = 150.0f;
  sat.environmental.temperatureC = 100.0f;
  sat.sun.topMv = 4000;
  sat.sun.bottomMv = 0;
  encode(sat, 200, 10UL * 86400000UL, 7, p);
  const uint8_t sat272[kGroundPacketBytes] = {0xC8, 0xFF, 0xFF, 0x7F, 0x01, 0x00, 0x80, 0xBE, 0x83, 0xFF, 0xFE, 0x47};
  const uint8_t sat271[kGroundPacketBytes] = {0xC8, 0xFF, 0xFF, 0x7F, 0x01, 0x00, 0x80, 0xFE, 0xBF, 0xFF, 0xFE, 0xC7};
  check(bytesAre(p, kSun ? sat272 : sat271), "saturated: +-(2^23 - 1), 62, sun 14 and 0, 10 days 14, 50 m 7, 100 C 254, copy 7");

  SensorData cold;
  cold.gps.latitudeE7 = -335000000;
  cold.gps.longitudeE7 = 1512500000;
  cold.gps.horizontalAccuracyMm = 1999;
  cold.stateOfCharge.valid = true;
  cold.environmental.temperatureC = -50.0f;
  cold.environmental.valid = true;
  encode(cold, 1, 59999, 0, p);
  const uint8_t coldWant[kGroundPacketBytes] = {0x01, 0x06, 0x5B, 0xD0, 0x39, 0x8E, 0x6B, 0xC0, 0x3F, 0x00, 0x00, 0xE4};
  check(bytesAre(p, coldWant), "south and east, 0 %, under a minute, under 2 m, -50 C clamped to 0");

  bool ages = true;
  const struct { uint32_t ms; uint32_t code; } ageEdges[] = {
    {59999, 0}, {60000, 1}, {119999, 1}, {120000, 2}, {239999, 2}, {240000, 3},
    {8191UL * 60000, 13}, {8192UL * 60000, 14}, {0xFFFFFFFF, 14},
  };
  for (const auto &e : ageEdges) {
    encode(ithaca(), 21, e.ms, 0, p);
    ages = ages && (statusOf(p) >> 14 & 0xF) == e.code;
  }
  check(ages, "fix age edges: 1, 2 and 4 min, 8191 and 8192 min");

  bool accuracy = true;
  const struct { uint32_t mm; uint32_t code; } accEdges[] = {
    {1999, 0}, {2000, 1}, {3999, 1}, {4000, 2}, {6000, 3}, {10000, 4}, {15000, 5}, {20000, 6}, {29999, 6}, {30000, 7},
  };
  for (const auto &e : accEdges) {
    SensorData d = ithaca();
    d.gps.horizontalAccuracyMm = e.mm;
    encode(d, 21, 0, 0, p);
    accuracy = accuracy && (statusOf(p) >> 18 & 0x7) == e.code;
  }
  check(accuracy, "fix accuracy edges at 2, 4, 6, 10, 15, 20 and 30 m");

  bool charge = true;
  const struct { float pct; uint32_t code; } chargeEdges[] = {{0.0f, 0}, {0.8f, 0}, {0.9f, 1}, {50.0f, 31}, {99.2f, 62}, {100.0f, 62}, {-3.0f, 0}};
  for (const auto &e : chargeEdges) {
    SensorData d = ithaca();
    d.stateOfCharge.cellPercentage = e.pct;
    encode(d, 21, 0, 0, p);
    charge = charge && (statusOf(p) & 0x3F) == e.code;
  }
  check(charge, "charge: x 62 / 100 rounded, 0 to 62");

  bool temperature = true;
  const struct { float c; uint8_t code; } tempEdges[] = {{-40.0f, 0}, {-39.76f, 0}, {-39.74f, 1}, {0.0f, 80}, {87.0f, 254}, {87.3f, 254}};
  for (const auto &e : tempEdges) {
    SensorData d = ithaca();
    d.environmental.temperatureC = e.c;
    encode(d, 21, 0, 0, p);
    temperature = temperature && p[10] == e.code;
  }
  check(temperature, "temperature: 0.5 C from -40, 87 C is 254");

  bool sun = true;
  const struct { uint16_t mv; uint32_t code; } sunEdges[] = {
    {0, 0}, {1, 0}, {2, 1}, {3, 2}, {4, 2}, {5, 3}, {6, 3}, {7, 4}, {10, 4}, {11, 5}, {15, 5}, {16, 6},
    {22, 6}, {23, 7}, {34, 7}, {35, 8}, {51, 8}, {52, 9}, {76, 9}, {77, 10}, {115, 10}, {116, 11},
    {172, 11}, {173, 12}, {259, 12}, {260, 13}, {389, 13}, {390, 14}, {3300, 14},
  };
  for (const auto &e : sunEdges) {
    SensorData d = ithaca();
    d.sun.topMv = e.mv;
    d.sun.bottomMv = e.mv;
    encode(d, 21, 0, 0, p);
    const uint32_t want = kSun ? e.code : 15;
    sun = sun && (statusOf(p) >> 6 & 0xF) == want && (statusOf(p) >> 10 & 0xF) == want;
  }
  check(sun, kSun ? "sun edges: x1.5 from 2 mV, 389 mV still 13 (from 389.25), 390 is 14"
                  : "sun on 2.7.1: 15 whatever the reading");

  printf("%s: %d checks, %d failed\n", failures == 0 ? "PASSED" : "FAILED", checks, failures);
  return failures == 0 ? 0 : 1;
}
