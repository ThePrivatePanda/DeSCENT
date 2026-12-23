// Our LR-FHSS encoder (devices/own/LrFhss.cpp) against RadioLib 7.1.2's, step by step. RadioLib's
// copy is lrfhss_oracle.cpp and comes from the fetched deps, so ./build.sh build once first
//   g++ -std=gnu++17 -Wall -Wextra -Itest -I../V2_6_X_Code/src -I../deps/RadioLib-7.1.2/src test/test_lrfhss.cpp test/lrfhss_oracle.cpp ../V2_6_X_Code/src/devices/own/LrFhss.cpp ../deps/RadioLib-7.1.2/src/utils/{FEC,CRC,Utils}.cpp -o /tmp/lrfhss && /tmp/lrfhss
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include "devices/own/LrFhss.h"
#include "lrfhss_oracle.h"

static int failures = 0, checks = 0;
static void check(bool ok, const char *what)
{
  ++checks;
  if (!ok) {
    ++failures;
  }
  printf("%s %s\n", ok ? "ok  " : "FAIL", what);
}

// Payloads of every length the packet can have, with bytes that are not all the same
static void fill(uint8_t *payload, size_t length, unsigned seed)
{
  srand(seed);
  for (size_t i = 0; i < length; ++i) {
    payload[i] = static_cast<uint8_t>(rand());
  }
}

static void testWhiten()
{
  bool same = true;
  for (size_t length = 1; length <= 120; ++length) {
    uint8_t payload[120], ours[120], theirs[120];
    fill(payload, length, length);
    ChipSatDevices::LrFhss::whiten(payload, length, ours);
    LrFhssOracle::whiten(payload, length, theirs);
    same = same && memcmp(ours, theirs, length) == 0;
  }
  check(same, "step 1: whitening matches RadioLib for every length 1 to 120");
}

using namespace ChipSatDevices::LrFhss;

static const char *const kRates[4] = {"5/6", "2/3", "1/2", "1/3"};

static LrFhssOracle::Params oracleParams(const Config &c)
{
  LrFhssOracle::Params p = {static_cast<uint8_t>(c.codingRate), c.bandwidth, c.narrowGrid, c.headers, c.hopId, {}};
  memcpy(p.syncWord, kSyncWord, sizeof p.syncWord);
  return p;
}

// Every rate, grid, bandwidth and header count, at every length whose frame fits, the hop ID moving
// through its whole range as it goes
static void testFrames()
{
  for (uint8_t rate = 0; rate < 4; ++rate) {
    unsigned frames = 0, wrong = 0, wrongCounts = 0, tooLong = 0;
    unsigned hopId = rate;
    for (int narrow = 0; narrow < 2; ++narrow) {
      for (uint8_t bandwidth = 0; bandwidth < 10; ++bandwidth) {
        for (uint8_t headers = 1; headers <= 4; ++headers) {
          for (size_t length = 1; length <= 200; ++length) {
            hopId = (hopId + 7) % 512;
            const Config config = {static_cast<CodingRate>(rate), bandwidth, narrow != 0, headers, static_cast<uint16_t>(hopId), 0};
            uint8_t payload[200], ours[kMaxFrameBytes], theirs[256];
            fill(payload, length, static_cast<unsigned>(length) * 31 + hopId);
            const size_t bytes = buildFrame(config, payload, length, ours);
            if ((frameBits(config, length) + 7) / 8 > static_cast<int>(kMaxFrameBytes)) {
              tooLong += bytes == 0 ? 0 : 1;
              continue;
            }
            size_t theirBytes = 0, theirBits = 0, theirHops = 0;
            LrFhssOracle::buildPacket(oracleParams(config), payload, length, theirs, &theirBytes, &theirBits, &theirHops);
            ++frames;
            wrong += bytes != theirBytes || memcmp(ours, theirs, bytes) != 0 ? 1 : 0;
            wrongCounts += frameBits(config, length) != theirBits || hopCount(config, length) != theirHops ? 1 : 0;
          }
        }
      }
    }
    printf("     %s: %u frames, %u differ, %u with other counts, %u too long but built\n", kRates[rate], frames, wrong,
           wrongCounts, tooLong);
    check(frames > 1000 && wrong == 0 && wrongCounts == 0 && tooLong == 0, "step 2: frames match RadioLib, every length that fits");
  }
}

// Every hop ID on every grid, and the plan's own rules: the symbols add up to the frame, and each
// frequency is the grid position RadioLib's setLRFHSSHop works out
static void testHops()
{
  unsigned plans = 0, refusals = 0, wrong = 0;
  for (int narrow = 0; narrow < 2; ++narrow) {
    for (uint8_t bandwidth = 0; bandwidth < 10; ++bandwidth) {
      for (uint16_t hopId = 0; hopId < 512; ++hopId) {
        for (uint8_t headers = 1; headers <= 4; ++headers) {
          const Config config = {static_cast<CodingRate>((hopId + headers) % 4), bandwidth, narrow != 0, headers, hopId,
                                 static_cast<int8_t>(narrow != 0 ? hopId % 8 - 4 : hopId % 52 - 26)};
          const size_t length = 1 + hopId % 60;
          Hop ours[kMaxHops];
          uint16_t theirs[kMaxHops];
          const uint8_t hops = planHops(config, length, ours);
          const bool known = LrFhssOracle::hopSequence(oracleParams(config), hopCount(config, length), theirs);
          if (!known) {
            ++refusals;
            wrong += hops == 0 ? 0 : 1;
            continue;
          }
          ++plans;
          static const int carriers[10] = {80, 176, 280, 376, 688, 792, 1480, 1584, 3120, 3224};
          const int cell = narrow != 0 ? 8 : 52;
          const int n = carriers[bandwidth] / cell;
          bool same = hops == hopCount(config, length);
          int left = frameBits(config, length);
          for (int i = 0; same && i < hops; ++i) {
            int index = theirs[i] - 1;
            index -= index >= n / 2 ? n : 0;
            const int steps = -index * (narrow != 0 ? 4096 : 26624) - (1 + n % 2) * (cell / 2) * 512 -
                              config.deviceOffset * 512 + (i < headers && (headers - i) % 2 == 0 ? 256 : 0);
            const int symbols = i == 0 ? 115 : i < headers ? 114 : left < 50 ? left : 50;
            left -= symbols;
            same = ours[i].steps == steps && ours[i].symbols == symbols;
          }
          wrong += same && left == 0 ? 0 : 1;
        }
      }
    }
  }
  printf("     %u plans, %u the format doesn't have, %u differ\n", plans, refusals, wrong);
  check(plans > 20000 && refusals > 0 && wrong == 0, "step 3: hop frequencies and lengths match RadioLib's sequence, every hop ID and grid");
}

// lrfhss_presets.inc: what RadioLib's encoder makes of a packet on each preset, with the hop ID, the
// offset and the plan worked out apart from this code
struct Reference
{
  uint8_t preset, csid;
  uint16_t counter, hopId;
  int8_t offset;
  uint16_t bits;
  uint8_t hops;
  const char *payload, *frame, *plan;
};
static const Reference kReferences[] = {
#include "data/lrfhss_presets.inc"
};

static void testPresets()
{
  for (const Reference &r : kReferences) {
    const Config config = packetConfig(presetFormat(r.preset, r.csid), r.csid, r.counter);
    uint8_t payload[55], frame[kMaxFrameBytes];
    for (size_t i = 0; i < sizeof payload; ++i) {
      sscanf(r.payload + 2 * i, "%2hhx", &payload[i]);
    }
    const size_t bytes = buildFrame(config, payload, sizeof payload, frame);
    std::string hex;
    for (size_t i = 0; i < bytes; ++i) {
      char two[3];
      snprintf(two, sizeof two, "%02X", frame[i]);
      hex += two;
    }
    Hop hops[kMaxHops];
    const uint8_t count = planHops(config, sizeof payload, hops);
    std::string plan;
    for (uint8_t i = 0; i < count; ++i) {
      plan += (i ? " " : "") + std::to_string(hops[i].symbols) + ":" + std::to_string(hops[i].steps);
    }
    const bool same = config.hopId == r.hopId && config.deviceOffset == r.offset && count == r.hops &&
                      frameBits(config, sizeof payload) == r.bits && hex == r.frame && plan == r.plan;
    printf("     %s csid %u counter %u: hop ID %u, %u hops, %u us on air\n", r.preset == 1 ? "A" : "B", r.csid,
           r.counter, config.hopId, count, airtimeUs(config, sizeof payload));
    check(same, "step 4: the preset's hop ID, offset, frame and plan are the reference's");
  }
}

// Every format a board can be set to, as the block has it: the time on air from the format's own numbers,
// the board's hop ID and offset, and its 55 byte packet's frame and hops as RadioLib makes them
static void testFormats()
{
  static const unsigned codedFor55[4] = {555, 693, 924, 1386};
  unsigned formats = 0, refusals = 0, wrongIds = 0, wrongTimes = 0, wrongFrames = 0, wrongPlans = 0, over383 = 0;
  for (unsigned i = 0; i < 4 * 4 * 2 * kBandwidths * 2 * 2; ++i) {
    Format format = {static_cast<CodingRate>(i % 4), static_cast<uint8_t>(i / 16 % kBandwidths), i / 160 % 2 != 0,
                     static_cast<uint8_t>(i / 4 % 4 + 1), i / 320 % 2 != 0, 0, i / 640 != 0};
    const unsigned cell = format.narrowGrid ? 8 : 52;
    const unsigned positions = kCarriers[format.bandwidth] / cell;
    if (!format.narrowGrid && format.bandwidth < 6) {
      Hop none[kMaxHops];
      refusals += planHops(packetConfig(format, 9, 0), 55, none) == 0 && !hasHops(format.bandwidth, false) ? 1 : 0;
      continue;
    }
    const unsigned ids = positions <= 62 ? 384 : 512;
    ++formats;
    for (uint8_t csid : {1, 2, 9, 128, 255}) {
      for (uint16_t counter : {0, 1, 777, 65535}) {
        format.hopId = format.rotatingHopId ? 0 : static_cast<uint16_t>((counter * 7U + csid) % ids);
        const Config config = packetConfig(format, csid, counter);
        const unsigned hopId = format.rotatingHopId ? static_cast<uint32_t>((csid * 65536ULL + counter) * 2654435761ULL) / 65536 % ids
                                                    : format.hopId;
        wrongIds += config.hopId != hopId || config.deviceOffset != (format.deviceOffset ? csid * 23 % static_cast<int>(cell) - static_cast<int>(cell) / 2 : 0) ? 1 : 0;
        over383 += config.hopId > 383 ? 1 : 0;
        const unsigned coded = codedFor55[i % 4];
        const unsigned bits = format.headers * 114 + coded + 2 * ((coded + 47) / 48);
        wrongTimes += airtimeUs(config, 55) != bits * 2048 ? 1 : 0;

        uint8_t payload[55], ours[kMaxFrameBytes], theirs[256];
        fill(payload, sizeof payload, i + csid + counter);
        const size_t bytes = buildFrame(config, payload, sizeof payload, ours);
        size_t theirBytes = 0, theirBits = 0, theirHops = 0;
        LrFhssOracle::buildPacket(oracleParams(config), payload, sizeof payload, theirs, &theirBytes, &theirBits, &theirHops);
        wrongFrames += bytes == 0 || bytes != theirBytes || memcmp(ours, theirs, bytes) != 0 ? 1 : 0;

        Hop hops[kMaxHops];
        uint16_t sequence[kMaxHops];
        bool same = planHops(config, sizeof payload, hops) == theirHops && LrFhssOracle::hopSequence(oracleParams(config), theirHops, sequence);
        for (size_t hop = 0; same && hop < theirHops; ++hop) {
          const int index = sequence[hop] - 1 - (sequence[hop] - 1 >= static_cast<int>(positions / 2) ? static_cast<int>(positions) : 0);
          const int carrier = -index * static_cast<int>(cell) - static_cast<int>((1 + positions % 2) * cell / 2) - config.deviceOffset;
          same = hops[hop].steps == carrier * 512 + (hop < format.headers && (format.headers - hop) % 2 == 0 ? 256 : 0);
        }
        wrongPlans += same ? 0 : 1;
      }
    }
  }
  printf("     %u formats: %u wrong hop IDs or offsets, %u times on air, %u frames, %u plans; %u packets on hop IDs over 383\n", formats,
         wrongIds, wrongTimes, wrongFrames, wrongPlans, over383);
  check(formats == 896 && refusals == 384 && wrongIds == 0 && wrongTimes == 0 && over383 > 0, "every format's time on air, hop ID and device offset, on 5 boards");
  check(wrongFrames == 0 && wrongPlans == 0, "and its frame and hops are RadioLib's");
}

// The two presets, and the longest and shortest packets there are
static const Format kFlown[4] = {presetFormat(1, 7), presetFormat(2, 7), {CodingRate::Third, 9, true, 4, true, 0, true},
                                 {CodingRate::FiveSixths, 0, true, 1, false, 1, false}};

// The radio: hop k's interrupt comes as hop k starts, and each hop reads its slot then. Interrupts
// blocked over [blockFrom, blockTo) merge into one flag taken at the end. clock scales the time the
// refills are given, as an MSI would. Checks what the radio would have sent and when slots are written
struct Air
{
  unsigned stale = 0;     // hops sent from a slot not refilled for them
  unsigned unsafe = 0;    // writes to the slot on air or the next hop's
  uint8_t flagged = 0;
};

static Air fly(const Config &config, size_t length, uint32_t blockFrom, uint32_t blockTo, double clock, bool flagAtStart)
{
  Hop hops[kMaxHops];
  const uint8_t count = planHops(config, length, hops);
  std::vector<uint32_t> starts;
  uint32_t symbols = 0;
  for (uint8_t i = 0; i < count; ++i) {
    starts.push_back((symbols * kSymbolUs + 999) / 1000);
    symbols += hops[i].symbols;
  }
  int slots[kSlots];
  for (int i = 0; i < kSlots; ++i) {
    slots[i] = i;
  }
  Air air;
  HopFeed feed;
  feed.start(config, length);
  bool flag = flagAtStart;
  uint8_t onAir = 0;
  for (uint32_t ms = 0; ms < (symbols * kSymbolUs) / 1000; ++ms) {
    if (onAir + 1 < count && ms >= starts[onAir + 1]) {
      ++onAir;
      air.stale += slots[onAir % kSlots] != onAir ? 1 : 0;
      flag = true;
    }
    if (flag && (ms < blockFrom || ms >= blockTo)) {
      flag = false;
      ++air.flagged;
      feed.interrupted(true, static_cast<uint32_t>(ms * clock));
      uint8_t hop;
      while (feed.next(hop)) {
        air.unsafe += hop % kSlots == onAir % kSlots || hop % kSlots == (onAir + 1) % kSlots ? 1 : 0;
        slots[hop % kSlots] = hop;
      }
    }
  }
  return air;
}

static void testRefills()
{
  for (const Format &format : kFlown) {
    const Config config = packetConfig(format, 7, 1);
    const uint32_t airMs = airtimeUs(config, 55) / 1000;
    Air air = fly(config, 55, 0, 0, 1.0, false);
    check(air.stale == 0 && air.unsafe == 0 && air.flagged == hopCount(config, 55) - 1,
          "an interrupt per hop: every hop from its own entry, no slot written while on air or next");
    air = fly(config, 55, 0, 0, 1.0, true);
    check(air.stale == 0 && air.unsafe == 0, "one more flagged at the first hop's own start: the same");
    unsigned stale = 0, unsafe = 0, runs = 0;
    for (uint32_t blockMs : {30U, 110U, 250U, 600U, 1200U}) {
      for (uint32_t from = 0; from < airMs; from += 17) {
        for (double clock : {0.98, 1.0, 1.02}) {
          for (bool extra : {false, true}) {
            air = fly(config, 55, from, from + blockMs, clock, extra);
            stale += air.stale;
            unsafe += air.unsafe;
            ++runs;
          }
        }
      }
    }
    printf("     %u packets with interrupts blocked 30 to 1200 ms anywhere, clock off by 2 %%: %u stale hops, %u unsafe writes\n",
           runs, stale, unsafe);
    check(stale == 0 && unsafe == 0, "blocked up to 1.2 s, the merged flags cost no hop");
  }
  // Over the slack. Hops 16 to 21 start meanwhile, 22 is the next one and never written, and 23 may be
  // the next by the time margin. From 24 on they are right again
  const Config config = packetConfig(presetFormat(2, 7), 7, 1);
  const Air air = fly(config, 55, 0, 2600, 1.0, false);
  printf("     blocked the first 2.6 s: %u hops stale\n", air.stale);
  check(air.stale == 8 && air.unsafe == 0, "blocked past the slack, hops 16 to 23 are lost and no more");
}

int main()
{
  testWhiten();
  testFrames();
  testHops();
  testPresets();
  testFormats();
  testRefills();
  printf("%s: %d checks, %d failed\n", failures == 0 ? "PASSED" : "FAILED", checks, failures);
  return failures == 0 ? 0 : 1;
}
