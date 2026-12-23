// The settings block: what is accepted, what is refused, and why. Runs on a laptop.
//   g++ -std=gnu++17 -Wall -Wextra -Itest/mock -I../V2_6_X_Code/src -DCHIPSAT_RADIO_MODULE=1 
//     test/test_settings.cpp ../V2_6_X_Code/src/Settings.cpp ../V2_6_X_Code/src/app/Telemetry.cpp \
//     -o /tmp/settings && /tmp/settings
//
// The block that flies cannot be fed bad bytes - it is one const object in flash - so these go
// through parse(), which is the same code reading the same rules.
#include <cstdio>
#include <cstring>

#include "Settings.h"
#include "config.h"
#include "app/Telemetry.h"

using namespace ChipSatSettings;
using namespace ChipSatDevices::LrFhss;

static int failures = 0;

static void check(bool ok, const char* what)
{
  printf("%s %s\n", ok ? "ok    " : "FAILED", what);
  failures += ok ? 0 : 1;
}

static void sign(uint8_t out[kBlockBytes], bool goodCrc);

static void put32(uint8_t* at, uint32_t v)
{
  for (size_t b = 0; b < 4; b++) at[b] = (v >> (8 * b)) & 0xFF;
}

// One phase's rate at its place in the block
static uint8_t* rateAt(uint8_t block[kBlockBytes], size_t phase)
{
  return block + kOffRates + kRateBytes * phase;
}

// A block holding the given values, with a CRC that is right unless told otherwise. The air
// transmits at intervalMs; the log slots are flat like the build's, every table off
static void build(uint8_t out[kBlockBytes], uint8_t csid, uint8_t module, uint8_t sf, int8_t dbm,
                  uint32_t intervalMs = 1000, uint8_t layout = kLayoutVersion, bool goodCrc = true)
{
  memset(out, 0, kBlockBytes);
  memcpy(out, kMagic, sizeof kMagic);
  out[kOffLayout] = layout;
  out[kOffCsid] = csid;
  out[kOffModule] = module;
  out[kOffSf] = sf;
  out[kOffDbm] = static_cast<uint8_t>(dbm);
  out[kOffSetBy] = kSetByTool;
  const uint32_t fixed[kRateSlots] = {60000, intervalMs, 1000, 50};
  static const uint8_t pct[4] = {75, 50, 35, 20};
  static const uint32_t ms[5] = {10000, 30000, 60000, 120000, 180000};
  for (size_t p = 0; p < kRateSlots; p++) {
    uint8_t* r = rateAt(out, p);
    put32(r + kRateFixed, fixed[p]);
    r[kRateFromSoc] = 0;
    for (size_t i = 0; i < 4; i++) r[kRatePercent + i] = pct[i];
    for (size_t i = 0; i < 5; i++) put32(r + kRateInterval + 4 * i, p < kPhases ? ms[i] : fixed[p]);
  }
#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
  out[kOffFhss] = 0x19;   // Preset A on an even board: 2/3, 3 headers, 3.9 kHz grid, 722.7 kHz, hop ID 256
  out[kOffFhssBandwidth] = 0x16;
#endif
  sign(out, goodCrc);
}

static void sign(uint8_t out[kBlockBytes], bool goodCrc = true)
{
  const uint16_t crc = ChipSatTelemetry::calculateCRC16(out, kOffCrc);
  out[kOffCrc] = goodCrc ? (crc & 0xFF) : ((crc & 0xFF) ^ 0x01);
  out[kOffCrc + 1] = (crc >> 8) & 0xFF;
}

static Parse run(const uint8_t block[kBlockBytes], Settings* out, const char** why)
{
  *why = nullptr;
  return parse(block, out, why);
}

#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
// Blocks of Preset A on board 2 and Preset B on board 9, HP at SF7 and 14 dBm, made from the layout by a
// program that shares no code with ours
static const char* const kPresetBlocks[2] = {
  "5aa5434849505341544346475aa57b3c060202070e0260ea0000004b322314102700003075000060ea0000c0d4010020bf0200e8030000004b322314102700003075000060ea0000c0d4010020bf020060ea0000004b32231460ea000060ea000060ea000060ea000060ea000032000000004b322314320000003200000032000000320000003200000000000000000000000000000000001900000016001207",
  "5aa5434849505341544346475aa57b3c060902070e0260ea0000004b322314102700003075000060ea0000c0d4010020bf0200e8030000004b322314102700003075000060ea0000c0d4010020bf020060ea0000004b32231460ea000060ea000060ea000060ea000060ea000032000000004b322314320000003200000032000000320000003200000000000000000000000000000000006b0000000800a0b2"
};

static void testFhss()
{
  uint8_t block[kBlockBytes];
  Settings got;
  const char* why = nullptr;
  for (size_t b = 0; b < 2; b++) {
    for (size_t i = 0; i < kBlockBytes; i++) {
      sscanf(kPresetBlocks[b] + 2 * i, "%2hhx", &block[i]);
    }
    const Format want = presetFormat(static_cast<uint8_t>(b + 1), b == 0 ? 2 : 9);
    check(run(block, &got, &why) == Parse::kGood && got.csid == (b == 0 ? 2 : 9) && got.module == kModuleHp &&
          got.fhss.codingRate == want.codingRate && got.fhss.bandwidth == want.bandwidth && got.fhss.narrowGrid == want.narrowGrid &&
          got.fhss.headers == want.headers && got.fhss.rotatingHopId == want.rotatingHopId && got.fhss.hopId == want.hopId &&
          got.fhss.deviceOffset == want.deviceOffset, b == 0 ? "Preset A's block, board 2" : "Preset B's, board 9");
  }

  // every value of every field, and the hop IDs either side of each limit
  unsigned taken = 0, refused = 0, wrong = 0;
  for (unsigned flags = 0; flags < 128; flags++) {
    for (unsigned bandwidth = 0; bandwidth < 16; bandwidth++) {
      for (unsigned hopId : {0, 1, 255, 256, 299, 383, 384, 511}) {
        build(block, 9, kModuleHp, 7, 14);
        block[152] = static_cast<uint8_t>(flags);
        block[156] = static_cast<uint8_t>(bandwidth | hopId / 256 << 4);
        block[157] = static_cast<uint8_t>(hopId);
        sign(block);
        const bool narrow = (flags & 16) != 0;
        const bool rotates = (flags & 32) != 0;
        // 25.4 kHz has hops from 722.7 kHz up. Up to 62 positions are 3.9 kHz to 183.6 and all of 25.4
        const bool good = bandwidth <= 9 && (narrow || bandwidth >= 6) &&
                          hopId < (rotates ? 1U : narrow && bandwidth >= 4 ? 512U : 384U);
        const bool took = run(block, &got, &why) == Parse::kGood;
        taken += took ? 1 : 0;
        refused += took ? 0 : 1;
        wrong += took != good || (!took && why == nullptr) ? 1 : 0;
        if (took) {
          wrong += static_cast<unsigned>(got.fhss.codingRate) != flags % 4 || got.fhss.headers != flags / 4 % 4 + 1 ||
                   got.fhss.narrowGrid != narrow || got.fhss.rotatingHopId != rotates ||
                   got.fhss.deviceOffset != ((flags & 64) != 0) || got.fhss.bandwidth != bandwidth || got.fhss.hopId != hopId ? 1 : 0;
        }
      }
    }
  }
  printf("       %u blocks taken, %u refused, %u wrong\n", taken, refused, wrong);
  check(taken > 1000 && refused > 1000 && wrong == 0, "every LR-FHSS field reads back as written, or the block is refused for it");

  struct Refused { size_t at; uint8_t value; const char* says; const char* what; };
  for (Refused c : {Refused{152, 0x99, "bits", "bit 7 of 152 set"}, Refused{156, 0x36, "bits", "bit 5 of 156 set"},
                    Refused{156, 0x1A, "bandwidth over 9", "bandwidth 10"}, Refused{152, 0x09, nullptr, "25.4 kHz at 722.7 is fine"},
                    Refused{156, 0x10, nullptr, "3.9 kHz at 39.1 is fine"}, Refused{152, 0x39, "rotating", "rotating with an ID"},
                    Refused{kOffLayout, 4, "layout", "layout 4"}, Refused{kOffLayout, 5, "layout", "layout 5"}}) {
    build(block, 9, kModuleHp, 7, 14);
    block[c.at] = c.value;
    sign(block);
    const bool took = run(block, &got, &why) == Parse::kGood;
    check(took == (c.says == nullptr) && (took || strstr(why, c.says) != nullptr), c.what);
  }
  build(block, 9, kModuleHp, 7, 14);
  block[152] = 0x09;
  block[156] = 0x15;
  sign(block);
  check(run(block, &got, &why) == Parse::kRejected && strstr(why, "25.4") != nullptr, "25.4 kHz at 386.7 is refused, saying so");

  // the shortest period each coding rate and header count takes, from the bits of the 55 byte packet
  static const unsigned coded[4] = {555, 693, 924, 1386};
  unsigned wrongPeriods = 0;
  for (unsigned rate = 0; rate < 4; rate++) {
    for (unsigned headers = 1; headers <= 4; headers++) {
      const unsigned least = (headers * 114 + coded[rate] + 2 * ((coded[rate] + 47) / 48)) * 2048 / 1000 + 100;
      for (unsigned periodMs : {0U, least - 1, least, 65535U}) {
        build(block, 9, kModuleHp, 7, 14);
        block[152] = static_cast<uint8_t>(16 | (headers - 1) << 2 | rate);
        block[153] = 40;
        block[154] = periodMs & 0xFF;
        block[155] = static_cast<uint8_t>(periodMs >> 8);
        sign(block);
        const bool took = run(block, &got, &why) == Parse::kGood;
        wrongPeriods += took != (periodMs != least - 1) ||
                        (took && (slotPeriodMs(got) != (periodMs == 0 ? 8000 : periodMs) || slotBoards(got) != 40)) ? 1 : 0;
      }
    }
  }
  check(wrongPeriods == 0, "a period holds the packet and 100 ms at every coding rate and header count, or 0 for 8 s");
}
#endif

int main()
{
#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
  const auto isBuilt = [](const Settings& s) {
    const Format want = presetFormat(CHIPSAT_FHSS_PRESET, CHIPSAT_ID);
    return s.fhss.codingRate == want.codingRate && s.fhss.headers == want.headers && s.fhss.narrowGrid == want.narrowGrid &&
           s.fhss.bandwidth == want.bandwidth && s.fhss.rotatingHopId == want.rotatingHopId && s.fhss.hopId == want.hopId &&
           s.fhss.deviceOffset == want.deviceOffset && s.slotBoards == 0 && s.slotPeriodMs == 0;
  };
  check(isBuilt(active()), "compiled: the preset it is built with");
  begin();
  check(source() == Source::kBlock && isBuilt(active()), "and so says the block in the image");
#endif

  uint8_t block[kBlockBytes];
  Settings got;
  const char* why = nullptr;

  // A freshly built image carries a valid block saying setBy = build. It is a true statement about
  // what the image does, not an empty slot, so the ground can tell damage from "nobody configured it"
  build(block, 255, kModuleLe, 7, 14, 1000);
  block[kOffSetBy] = kSetByBuild;
  const uint16_t rebuilt = ChipSatTelemetry::calculateCRC16(block, kOffCrc);
  block[kOffCrc] = rebuilt & 0xFF;
  block[kOffCrc + 1] = rebuilt >> 8;
  check(run(block, &got, &why) == Parse::kGood && got.setBy == kSetByBuild,
        "a build-signed block is good, and says the build put it there");

  // the ordinary case
  build(block, 9, kModuleLe, 12, 15, 500);
  check(run(block, &got, &why) == Parse::kGood, "a written block is accepted");
  check(got.csid == 9 && got.module == kModuleLe && got.spreadingFactor == 12 &&
        got.targetDbm == 15 && got.setBy == kSetByTool && got.transmit[1].fixedMs == 500,
        "every field comes back, interval little endian");

  build(block, 12, kModuleHp, 9, 20, 0);
  check(run(block, &got, &why) == Parse::kGood && got.transmit[1].fixedMs == 0,
        "an interval of zero is allowed and means back to back");

  // a damaged block is never half-believed
  build(block, 9, kModuleLe, 12, 15, 500, kLayoutVersion, false);
  check(run(block, &got, &why) == Parse::kDamaged && why != nullptr,
        "a bad CRC is damage, and says so - it can no longer mean nobody wrote it");

  int caught = 0;
  for (size_t i = 0; i < kOffCrc; i++) {
    build(block, 9, kModuleLe, 12, 15);
    block[i] ^= 0x01;              // one bit, anywhere the CRC covers
    caught += run(block, &got, &why) != Parse::kGood;
  }
  check(caught == static_cast<int>(kOffCrc), "one flipped bit anywhere under the CRC is caught");

  // the two states the operator has to be able to tell apart
  build(block, 9, kModuleLe, 12, 15);
  block[kOffSetBy] = kSetByTool;
  { const uint16_t c = ChipSatTelemetry::calculateCRC16(block, kOffCrc);
    block[kOffCrc] = c & 0xFF; block[kOffCrc + 1] = c >> 8; }
  check(run(block, &got, &why) == Parse::kGood && got.setBy == kSetByTool,
        "a tool-written block says a tool put it there");

  // things that are written but cannot be transmitted with
  build(block, 9, kModuleLe, 12, 15, 1000, 5);
  check(run(block, &got, &why) == Parse::kRejected && why != nullptr,
        "a layout this firmware does not know is refused, with a reason");
  for (uint8_t old : {uint8_t(1), uint8_t(2), uint8_t(3)}) {
    build(block, 9, kModuleLe, 12, 15, 1000, old);
    if (run(block, &got, &why) != Parse::kRejected || why == nullptr) {
      printf("FAILED layout %u was accepted\n", old);
      failures++;
    }
  }
  check(true, "an older layout is refused too: slots 2 and 3 held transmit gaps there");

  // layout 4: the log has rates of its own
  build(block, 9, kModuleLe, 12, 15);
  check(run(block, &got, &why) == Parse::kGood && got.log[0].fixedMs == 1000 && got.log[1].fixedMs == 50 &&
        !got.log[0].fromSoc && !got.log[1].fromSoc && got.log[1].socIntervalMs[4] == 50 &&
        got.log[0].socPercent[3] == 20,
        "both log rates are read");

  // 1 to 19 ms is refused in every log value, band or fixed, used or not
  int refused = 0, asked = 0;
  for (size_t slot : {size_t(2), size_t(3)}) {
    for (int cell = -1; cell < 5; cell++) {
      for (bool follows : {false, true}) {
        for (uint32_t bad : {uint32_t(1), uint32_t(19)}) {
          build(block, 9, kModuleLe, 12, 15);
          uint8_t* r = rateAt(block, slot);
          r[kRateFromSoc] = follows ? 1 : 0;
          put32(r + (cell < 0 ? kRateFixed : kRateInterval + 4 * cell), bad);
          sign(block);
          asked++;
          refused += run(block, &got, &why) == Parse::kRejected && why != nullptr ? 1 : 0;
        }
      }
    }
  }
  check(refused == asked, "1 and 19 ms are refused in every log cell, with or without the battery");
  build(block, 9, kModuleLe, 12, 15);
  { uint8_t* r = rateAt(block, 3);
    put32(r + kRateFixed, 0);
    put32(r + kRateInterval, 0);
    put32(r + kRateInterval + 4, 20);
    put32(rateAt(block, 2) + kRateInterval + 16, 0); }
  sign(block);
  check(run(block, &got, &why) == Parse::kGood && got.log[1].fixedMs == 0 && got.log[1].socIntervalMs[0] == 0 &&
        got.log[1].socIntervalMs[1] == 20 && got.log[0].socIntervalMs[4] == 0,
        "0 and 20 ms are allowed in a log cell");
  build(block, 9, kModuleLe, 12, 15);
  put32(rateAt(block, 0) + kRateInterval, 7);
  put32(rateAt(block, 1) + kRateFixed, 19);
  sign(block);
  check(run(block, &got, &why) == Parse::kGood, "1 to 19 ms is still fine for transmit: it never was refused");

  // The bytes layout 3 kept log gaps in hold the parked fields from 138, the four times from 144, and are
  // reserved from 152, where layout 6 has what an LR-FHSS image sends
  build(block, 9, kModuleLe, 12, 15);
  check(kOffParkedWake == 138 && kOffParkedFix == 142 && kOffAirMin == 144 && kOffFixFirst == 146 && kOffFixMore == 148 &&
        kOffParkedFixTime == 150 && kOffReserved == 152,
        "the parked fields at 138 and 142, the times at 144 to 151");
#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
  testFhss();
#else
  memset(block + kOffReserved, 0xFF, kOffCrc - kOffReserved);
  sign(block);
  check(run(block, &got, &why) == Parse::kGood, "a LoRa image takes the block whatever 152 to 157 say");
#endif
  build(block, 9, kModuleLe, 12, 15);
  check(run(block, &got, &why) == Parse::kGood && got.parkedWakeMs == 0 && got.parkedFixEvery == 0 &&
        parkedWakeMs(got) == ChipSatConfig::kParkedWakeMsDefault && parkedFixEvery(got) == ChipSatConfig::kParkedFixEveryDefault,
        "parked fields 0, as every block written before them: the compiled defaults, 10 min and every 6th wake");

  build(block, 9, kModuleLe, 12, 15);
  put32(block + kOffParkedWake, 300000);
  block[kOffParkedFix] = 0xE8;   // 1000, little endian
  block[kOffParkedFix + 1] = 0x03;
  sign(block);
  check(run(block, &got, &why) == Parse::kGood && parkedWakeMs(got) == 300000 && parkedFixEvery(got) == 1000,
        "a parked wake of 5 min and a GPS search every 1000th wake are read as written");

  struct Parked { uint32_t wakeMs; uint16_t every; bool good; };
  for (Parked c : {Parked{5000, 1, true}, Parked{3600000, 1000, true}, Parked{4999, 0, false}, Parked{3600001, 0, false},
                   Parked{1, 0, false}, Parked{0, 1001, false}, Parked{0, 0xFFFF, false}}) {
    build(block, 9, kModuleLe, 12, 15);
    put32(block + kOffParkedWake, c.wakeMs);
    block[kOffParkedFix] = c.every & 0xFF;
    block[kOffParkedFix + 1] = c.every >> 8;
    sign(block);
    if ((run(block, &got, &why) == Parse::kGood) != c.good) {
      printf("FAILED parked wake %u ms, every %u: %s\n", static_cast<unsigned>(c.wakeMs), static_cast<unsigned>(c.every),
             c.good ? "refused" : "accepted");
      failures++;
    }
  }
  check(true, "a parked wake under 5 s or over 1 h is refused, and a GPS search every more than 1000 wakes; 0 is the default");

  // The four times, each a uint16 of seconds where a block written before them holds 0
  build(block, 9, kModuleLe, 12, 15);
  check(run(block, &got, &why) == Parse::kGood && got.airMinS == 0 && got.fixFirstS == 0 && got.fixMoreS == 0 &&
        got.parkedFixS == 0 && airMinMs(got) == ChipSatConfig::kAirMinMs && fixFirstMs(got) == ChipSatConfig::kFixFirstMs &&
        fixMoreMs(got) == ChipSatConfig::kFixMoreMs && parkedFixMs(got) == ChipSatConfig::kParkedFixMs,
        "the times 0, as every block written before them: the compiled defaults, 3, 5, 5 and 2 min");
  const size_t timeAt[4] = {kOffAirMin, kOffFixFirst, kOffFixMore, kOffParkedFixTime};
  const uint16_t timeMax[4] = {3600, 3600, 3600, 1800};
  auto timed = [&](size_t which, uint16_t s) {
    build(block, 9, kModuleLe, 12, 15);
    block[timeAt[which]] = s & 0xFF;
    block[timeAt[which] + 1] = s >> 8;
    sign(block);
    return run(block, &got, &why);
  };
  check(timed(0, 60) == Parse::kGood && airMinMs(got) == 60000 && fixFirstMs(got) == ChipSatConfig::kFixFirstMs &&
        timed(1, 1) == Parse::kGood && fixFirstMs(got) == 31000 && airMinMs(got) == ChipSatConfig::kAirMinMs &&
        timed(2, 900) == Parse::kGood && fixMoreMs(got) == 900000 && timed(3, 30) == Parse::kGood && parkedFixMs(got) == 30000,
        "each time is read as written, in seconds, and leaves the others at their defaults");
  bool limits = true;
  for (size_t w = 0; w < 4; w++) {
    limits = limits && timed(w, timeMax[w]) == Parse::kGood && timed(w, timeMax[w] + 1) == Parse::kRejected && why != nullptr &&
             timed(w, 0xFFFF) == Parse::kRejected;
  }
  check(limits, "an air minimum or a landed fix window up to 1 h and a parked search up to 30 min are taken, a second more refused");

  // the same block settings.rs reads, offsets copied by hand between the two
  static const uint8_t golden[kBlockBytes] = {
#include "data/settings_layout4.inc"
  };
#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS
  check(run(golden, &got, &why) == Parse::kRejected && strstr(why, "layout") != nullptr, "a LoRa image's golden block is refused");
#else
  check(run(golden, &got, &why) == Parse::kGood, "the golden layout 4 block is accepted");
  const Rate& gt = got.transmit[0];
  const Rate& at = got.transmit[1];
  const Rate& gl = got.log[0];
  const Rate& al = got.log[1];
  check(got.csid == 7 && got.module == kModuleHp && got.spreadingFactor == 9 && got.targetDbm == 20 && got.setBy == kSetByTool,
        "golden: the head");
  check(gt.fixedMs == 60000 && gt.fromSoc && gt.socPercent[0] == 80 && gt.socPercent[3] == 20 &&
        gt.socIntervalMs[0] == 11000 && gt.socIntervalMs[4] == 51000, "golden: ground transmit");
  check(at.fixedMs == 1000 && !at.fromSoc && at.socPercent[0] == 75 && at.socPercent[3] == 20 &&
        at.socIntervalMs[0] == 1100 && at.socIntervalMs[4] == 5100, "golden: air transmit");
  check(gl.fixedMs == 10000 && gl.fromSoc && gl.socPercent[1] == 60 && gl.socIntervalMs[0] == 12000 &&
        gl.socIntervalMs[3] == 42000 && gl.socIntervalMs[4] == 0, "golden: ground log");
  check(al.fixedMs == 50 && !al.fromSoc && al.socPercent[0] == 70 && al.socPercent[3] == 10 && al.socIntervalMs[0] == 50 &&
        al.socIntervalMs[1] == 100 && al.socIntervalMs[2] == 0 && al.socIntervalMs[3] == 20 && al.socIntervalMs[4] == 5000,
        "golden: air log");
  check(got.parkedWakeMs == 0 && got.parkedFixEvery == 0, "golden: parked fields 0");

  static const uint8_t goldenParked[kBlockBytes] = {
#include "data/settings_layout4_parked.inc"
  };
  check(run(goldenParked, &got, &why) == Parse::kGood && got.parkedWakeMs == 90000 && got.parkedFixEvery == 5 &&
        got.transmit[0].socIntervalMs[4] == 51000, "golden with the parked fields: a wake every 90 s, a GPS search every 5th");
  check(got.airMinS == 0 && got.fixFirstS == 0 && got.fixMoreS == 0 && got.parkedFixS == 0, "golden with the parked fields: times 0");

  static const uint8_t goldenTimes[kBlockBytes] = {
#include "data/settings_layout4_times.inc"
  };
  check(run(goldenTimes, &got, &why) == Parse::kGood && got.parkedWakeMs == 90000 && got.parkedFixEvery == 5 &&
        got.airMinS == 60 && got.fixFirstS == 240 && got.fixMoreS == 420 && got.parkedFixS == 90,
        "golden with the times: air 60 s, fixes 240 s then 420 s, a parked search of 90 s");
#endif

  build(block, 0, kModuleLe, 12, 15);
  check(run(block, &got, &why) == Parse::kRejected, "board id 0 is refused");

  build(block, 255, kModuleLe, 7, 14);
  check(run(block, &got, &why) == Parse::kGood, "board id 255 is allowed: it says nobody set it");

  build(block, 9, 3, 12, 15);
  check(run(block, &got, &why) == Parse::kRejected, "a module that is neither LE nor HP is refused");

  for (uint8_t sf : {uint8_t(4), uint8_t(13), uint8_t(0), uint8_t(24)}) {
    build(block, 9, kModuleLe, sf, 15);
    if (run(block, &got, &why) != Parse::kRejected) {
      printf("FAILED spreading factor %u was accepted\n", sf);
      failures++;
    }
  }
  check(true, "spreading factors outside 5 to 12 are refused, 24 among them");

  // the September failure, now a runtime rule instead of a static_assert
  build(block, 9, kModuleLe, 9, 20);
  check(run(block, &got, &why) == Parse::kRejected, "20 dBm on an LE module is refused");
  build(block, 12, kModuleHp, 9, 20);
  check(run(block, &got, &why) == Parse::kGood, "20 dBm on an HP module is accepted");
  build(block, 9, kModuleLe, 9, 15);
  check(run(block, &got, &why) == Parse::kGood, "15 dBm on an LE module is accepted");
  build(block, 12, kModuleHp, 9, 15);
  check(run(block, &got, &why) == Parse::kRejected, "15 dBm on an HP module is refused: no such row");

  // the magic has to be exactly the agreed bytes, or a tool and the firmware disagree about where
  // the block is
  check(kMagic[2] == 'C' && kMagic[11] == 'G' && kBlockBytes == 160 && kOffCrc == 158 && kLayoutVersion == (ChipSatConfig::kSlottedDownlink ? 6 : 4) &&
        kRateSlots == 4 && kOffRates + kRateBytes * kRateSlots == kOffParkedWake,
        "the layout is the one the dashboard was given");

  // a rate per slot
  build(block, 9, kModuleLe, 12, 15);
  check(run(block, &got, &why) == Parse::kGood && got.transmit[0].fixedMs == 60000 && got.transmit[1].fixedMs == 1000 &&
        !got.transmit[0].fromSoc && !got.transmit[1].fromSoc && got.transmit[1].socPercent[0] == 75 &&
        got.transmit[0].socIntervalMs[4] == 180000,
        "both transmit rates come back with their fixed gap, off, and the build's table");

  build(block, 9, kModuleLe, 12, 15);
  { uint8_t* r = rateAt(block, 3);   // the air log follows its own table
    r[kRateFromSoc] = 1;
    r[kRatePercent + 0] = 90; r[kRatePercent + 1] = 60; r[kRatePercent + 2] = 30; r[kRatePercent + 3] = 5;
    put32(r + kRateInterval + 4 * 4, 200000);
    put32(rateAt(block, 0) + kRateFixed, 300000); }
  sign(block);
  check(run(block, &got, &why) == Parse::kGood && got.log[1].fromSoc && !got.transmit[1].fromSoc &&
        got.log[1].socPercent[0] == 90 && got.log[1].socPercent[3] == 5 && got.log[1].socIntervalMs[4] == 200000 &&
        got.transmit[1].socIntervalMs[4] == 180000 && got.log[0].socPercent[0] == 75 && got.transmit[0].fixedMs == 300000,
        "one slot's table is its own: the others keep theirs, and transmit and log are independent");

  build(block, 9, kModuleLe, 12, 15);
  rateAt(block, 1)[kRateFromSoc] = 2;
  sign(block);
  check(run(block, &got, &why) == Parse::kRejected, "a battery flag that is not 0 or 1 is refused");

  build(block, 9, kModuleLe, 12, 15);
  rateAt(block, 2)[kRatePercent + 1] = 75;   // equal to the one above it, a log slot
  sign(block);
  check(run(block, &got, &why) == Parse::kRejected && why != nullptr,
        "thresholds that do not fall are refused, even with the table off");

  build(block, 9, kModuleLe, 12, 15);
  rateAt(block, 0)[kRatePercent + 2] = 55;   // rises above the one before it
  sign(block);
  check(run(block, &got, &why) == Parse::kRejected, "a threshold that rises is refused, in any slot");

  for (uint8_t bad : {uint8_t(0), uint8_t(100), uint8_t(255)}) {
    build(block, 9, kModuleLe, 12, 15);
    uint8_t* r = rateAt(block, 3);
    if (bad == 0) r[kRatePercent + 3] = 0; else r[kRatePercent + 0] = bad;
    sign(block);
    if (run(block, &got, &why) != Parse::kRejected) {
      printf("FAILED threshold %u was accepted\n", bad);
      failures++;
    }
  }
  check(true, "thresholds outside 1 to 99 are refused");

  build(block, 9, kModuleLe, 12, 15);
  for (size_t i = 0; i < 5; i++) put32(rateAt(block, 1) + kRateInterval + 4 * i, 0);
  sign(block);
  check(run(block, &got, &why) == Parse::kGood && got.transmit[1].socIntervalMs[2] == 0,
        "an interval of zero in a table is allowed, as it is for a fixed gap");

  printf("\n%s: %d failed\n", failures == 0 ? "all ok" : "FAILURES", failures);
  return failures == 0 ? 0 : 1;
}
