// When an LR-FHSS board may start a packet (app/TxSchedule): its slot, for any board, count and period,
// and where the time picks up after each kind of reset. Runs on a laptop.
//   g++ -std=gnu++17 -Wall -Wextra -Itest/mock -I../V2_6_X_Code/src -DCHIPSAT_DOWNLINK=2 test/test_tx_schedule.cpp ../V2_6_X_Code/src/app/TxSchedule.cpp -o /tmp/schedule && /tmp/schedule
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include "app/TxSchedule.h"

using ChipSatApp::TxSchedule;

static int failures = 0, checks = 0;
static void check(bool ok, const char *what)
{
  ++checks;
  failures += ok ? 0 : 1;
  printf("%s %s\n", ok ? "ok  " : "FAIL", what);
}

static const uint32_t kNothing[TxSchedule::kWords] = {};

// how far a from b, round the period
static uint32_t apart(uint64_t a, uint64_t b, uint32_t period)
{
  const uint32_t d = static_cast<uint32_t>((a > b ? a - b : b - a) % period);
  return std::min(d, period - d);
}

static void testSlots()
{
  unsigned int wrong = 0, slots = 0;
  for (uint32_t periodMs : {2281U, 8000U, 65535U}) {
    for (uint32_t boards : {1U, 7U, 100U, 255U}) {
      for (uint32_t csid = 1; csid <= 255; ++csid) {
        TxSchedule schedule;
        schedule.configure(static_cast<uint8_t>(csid), static_cast<uint8_t>(boards), periodMs);
        schedule.start(0, 0, kNothing, true, false, 0);
        const uint64_t offset = static_cast<uint64_t>(csid % boards) * periodMs * 1000 / boards;
        // the first period, either side of the clock's 32 bit wrap, and 30 days in
        for (uint64_t k : {uint64_t{0}, (uint64_t{1} << 32) / (periodMs * 1000), uint64_t{30} * 86400000 / periodMs}) {
          const uint64_t at = offset + k * periodMs * 1000;
          ++slots;
          wrong += schedule.inSlot(at) && schedule.inSlot(at + 49999) && !schedule.inSlot(at + 50000) &&
                   (at == 0 || !schedule.inSlot(at - 1)) && schedule.sinceSlotUs(at + 1234567) == 1234567 ? 0 : 1;
        }
      }
    }
  }
  printf("     %u slots, %u wrong\n", slots, wrong);
  check(wrong == 0, "each slot opens at (CSID mod N) x T / N into the period, for 50 ms, on past the 32 bit wrap");
  TxSchedule schedule;
  schedule.configure(9, 100, 8000);
  check(schedule.wholePeriodsMs(1) == 8000 && schedule.wholePeriodsMs(8000) == 8000 && schedule.wholePeriodsMs(8001) == 16000,
        "a time rounded up to whole periods");
}

// Up for upS with the LSI off by lsi, then a reset blindMs after the last pass. How far the restored time
// is from the true one
static uint32_t restoredOffUs(uint32_t upS, double lsi, uint32_t blindMs, uint32_t rtcFrom)
{
  TxSchedule schedule;
  schedule.configure(9, 100, 8000);
  schedule.start(300000, rtcFrom, kNothing, true, false, 0);
  uint32_t words[TxSchedule::kWords] = {};
  unsigned int saves = 0;
  const auto ticks = [lsi, rtcFrom](uint64_t us) { return rtcFrom + static_cast<uint32_t>(us / 1000.0 * lsi); };
  uint64_t us = 300000;
  for (; us < upS * 1000000ULL; us += 700) {
    saves += schedule.save(us, ticks(us), words) ? 1 : 0;
  }
  if (saves < upS - upS / 1000 - 1 || saves > upS) {   // each up to one 0.7 ms pass late
    printf("     %u saves in %u s\n", saves, upS);
    return 0xFFFFFFFF;
  }
  us += blindMs * 1000ULL;
  TxSchedule after;
  after.configure(9, 100, 8000);
  const uint64_t clock = 350000;   // the new boot's own, when it gets to the schedule
  if (after.start(clock, ticks(us), words, false, true, 1) != TxSchedule::Start::Restored) {
    return 0xFFFFFFFF;
  }
  return apart(after.sinceSlotUs(clock), schedule.sinceSlotUs(us), 8000000);
}

static void testRestore()
{
  uint32_t worst = 0;
  for (double lsi : {0.95, 0.999, 1.0, 1.05}) {
    for (uint32_t upS : {30U, 75U, 4400U}) {   // the last past the clock's 32 bit wrap
      for (uint32_t blindMs : {20U, 6000U}) {
        for (uint32_t rtcFrom : {5U, 0xFFFFFF00U}) {   // and with the RTC's count wrapping
          worst = std::max(worst, restoredOffUs(upS, lsi, blindMs, rtcFrom));
        }
      }
    }
  }
  printf("     restored up to %u us off\n", worst);
  check(worst < 5000, "a reset 20 ms or 6 s after the last save: the time goes on within 5 ms, the LSI up to 5 % off");
  const uint32_t early = restoredOffUs(5, 1.05, 6000, 5);
  printf("     %u us off in the first 10 s\n", early);
  check(early < 400000, "before the LSI has been measured, within its 5 % of the time since the save");

  TxSchedule schedule;
  schedule.configure(9, 100, 8000);
  schedule.start(0, 0, kNothing, true, false, 0);
  uint32_t words[TxSchedule::kWords] = {};
  check(schedule.save(1500000, 1500, words) && !schedule.save(2400000, 2400, words) && schedule.save(2500000, 2500, words),
        "saved once a second");
  unsigned int taken = 0;
  for (size_t bit = 0; bit < 32 * TxSchedule::kWords; ++bit) {
    uint32_t hurt[TxSchedule::kWords];
    std::copy(words, words + TxSchedule::kWords, hurt);
    hurt[bit / 32] ^= 1UL << bit % 32;
    TxSchedule after;
    after.configure(9, 100, 8000);
    taken += after.start(0, 3000, hurt, false, false, 0) == TxSchedule::Start::Restored ? 1 : 0;
  }
  TxSchedule after;
  check(taken == 0 && after.start(0, 3000, kNothing, false, false, 0) == TxSchedule::Start::PowerOn,
        "one bit wrong anywhere, or registers never written, restore nothing");
  check(after.start(0, 3000, words, true, false, 0) == TxSchedule::Start::PowerOn && after.timeMs(0) == 0,
        "with the power gone good words aren't used either");
}

// asleep the clock stands and the RTC goes on: the first rate after a wake doesn't mix the two
static void testWoken()
{
  TxSchedule schedule;
  schedule.configure(9, 100, 8000);
  schedule.start(0, 1, kNothing, true, false, 0);
  uint32_t words[TxSchedule::kWords] = {};
  uint64_t us = 0;
  uint32_t asleepMs = 0;
  for (; us < 15000000; us += 1000) {
    schedule.save(us, 1 + static_cast<uint32_t>(us / 1000), words);
  }
  asleepMs = 600000;
  schedule.woken();
  bool good = true;
  for (; us < 60000000; us += 1000) {
    if (schedule.save(us, 1 + asleepMs + static_cast<uint32_t>(us / 1000), words)) {
      good = good && words[3] > 990000 && words[3] < 1010000;
    }
  }
  check(good, "ten minutes asleep don't reach the LSI's measured rate");
}

static void testRandom()
{
  unsigned int bins[8] = {};
  for (uint32_t i = 0; i < 8000; ++i) {
    TxSchedule schedule;
    schedule.configure(9, 100, 8000);
    const uint32_t volts = 3600000 + i % 80 * 78;   // the gauge's counts, 78.125 uV
    if (schedule.start(0, 0, kNothing, true, true, (i / 80 + 1) << 24 ^ volts) != TxSchedule::Start::Random) {
      check(false, "power gone and died under load is a random start");
    }
    ++bins[schedule.timeMs(0) / 1000];
  }
  const auto range = std::minmax_element(bins, bins + 8);
  printf("     100 boards at 80 voltages each: %u to %u starts in each eighth of the period\n", *range.first, *range.second);
  check(*range.first > 800 && *range.second < 1200, "after a cut under load the starts spread over the whole period");
}

int main()
{
  testSlots();
  testRestore();
  testWoken();
  testRandom();
  printf("%s: %d checks, %d failed\n", failures ? "FAILED" : "PASSED", checks, failures);
  return failures ? 1 : 0;
}
