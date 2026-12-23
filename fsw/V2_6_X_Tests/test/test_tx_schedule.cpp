// When an LR-FHSS board may start a packet (app/TxSchedule): its slot, for any board, count and period,
// where the time picks up after each kind of reset, and GPS time (app/UtcClock). Runs on a laptop.
//   g++ -std=gnu++17 -Wall -Wextra -Itest/mock -I../V2_6_X_Code/src -DCHIPSAT_DOWNLINK=2 test/test_tx_schedule.cpp ../V2_6_X_Code/src/app/{TxSchedule,UtcClock}.cpp -o /tmp/schedule && /tmp/schedule
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "app/TxSchedule.h"
#include "app/UtcClock.h"

using ChipSatApp::TxSchedule;
using ChipSatApp::UtcClock;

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
  check(after.start(0, 3000, words, true, false, 0) == TxSchedule::Start::PowerOn && after.intoPeriodMs(0) == 0,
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
    ++bins[schedule.intoPeriodMs(0) / 1000];
  }
  const auto range = std::minmax_element(bins, bins + 8);
  printf("     100 boards at 80 voltages each: %u to %u starts in each eighth of the period\n", *range.first, *range.second);
  check(*range.first > 800 && *range.second < 1200, "after a cut under load the starts spread over the whole period");
}

// A stamp a second from fromS on, the UTC aheadUs more than the clock. Which one trusted it, 0 for none
static unsigned int stamps(UtcClock &utc, uint32_t fromS, int64_t aheadUs, const std::vector<int32_t> &lateMs, uint32_t accNs = 300)
{
  for (size_t i = 0; i < lateMs.size(); ++i) {
    const uint64_t clock = (fromS + i) * 1000000ULL;
    if (utc.stamp(clock + lateMs[i] * 1000LL, static_cast<int64_t>(clock) + aheadUs, accNs)) {
      return static_cast<unsigned int>(i + 1);
    }
  }
  return 0;
}

static void testUtcClock()
{
  const int64_t ahead = 1794800000123456;
  UtcClock utc;
  check(stamps(utc, 10, ahead - 150000, {0, 0, 0, 0, 0, 0, 0, 0}, 20000000) == 0 && stamps(utc, 18, ahead, {4, 0, 9, 80, 3}) == 5 &&
        utc.aheadUs() == static_cast<uint64_t>(ahead),
        "stamps at 20 ms don't count, then five good ones do, and the earliest of them is the time");
  check(stamps(utc, 23, ahead, {0, 0, 0, 0}) == 0 && stamps(utc, 27, ahead - 150000, {0}, 20000000) == 0 &&
        stamps(utc, 28, ahead, {0, 0, 0, 0, 0}) == 5, "a bad one starts the count again, and so does a run used up");
  check(stamps(utc, 33, ahead, {0, 0, 0, 400, 0, 0, 0, 0, 0}) == 9 && utc.aheadUs() == static_cast<uint64_t>(ahead),
        "one over 100 ms out isn't trusted, nor what it is counted with");
}

// Two boards switched on 41.7 s apart, their GPS either side of midnight, on a period a day isn't a
// whole number of
static void testUtcSlots()
{
  const int64_t midnight = 20774LL * 86400 * 1000000;
  const int64_t onUs[2] = {midnight - 60000000, midnight - 18300000};
  TxSchedule board[2];
  bool taken = true;
  int32_t moved = 0;
  for (size_t i = 0; i < 2; ++i) {
    board[i].configure(static_cast<uint8_t>(9 + i), 100, 7001);
    board[i].start(0, 0, kNothing, true, false, 0);
    UtcClock utc;
    taken = taken && stamps(utc, 30, onUs[i], {0, 0, 0, 0, 0}) == 5 && board[i].toUtc(utc.aheadUs(), moved) && board[i].onUtc();
  }
  unsigned int wrong = 0;
  for (int64_t atUs = midnight - 7001000; atUs < midnight + 86400000000LL; atUs += 613000) {
    const uint32_t first = board[0].sinceSlotUs(static_cast<uint64_t>(atUs - onUs[0]));
    const uint32_t second = board[1].sinceSlotUs(static_cast<uint64_t>(atUs - onUs[1]));
    wrong += first == (static_cast<uint64_t>(atUs) - 9 * 70010) % 7001000 && (second + 70010) % 7001000 == first ? 0 : 1;
  }
  check(taken && wrong == 0, "two boards on UTC keep neighbouring slots over midnight and the day after");

  TxSchedule schedule;
  schedule.configure(9, 100, 8000);
  schedule.start(0, 0, kNothing, true, false, 0);
  const uint64_t ahead = 1794800007000000;   // 7 s into a period, so 1 s back is the short way
  check(schedule.toUtc(ahead, moved) && moved == -1000 && schedule.intoPeriodMs(0) == 7000,
        "GPS time from power-on: the slots move the short way round");
  check(!schedule.toUtc(ahead + 20000, moved) && !schedule.toUtc(ahead - 20000, moved) && schedule.intoPeriodMs(0) == 7000 &&
        schedule.toUtc(ahead - 21000, moved) && moved == -21, "then held to 20 ms, and moved for 21");
  schedule.woken();
  check(!schedule.onUtc() && schedule.toUtc(ahead - 16000, moved) && moved == 5, "after a wake the first time is taken, however near");
  schedule.woken();
  check(schedule.toUtc(ahead - 5016000, moved) && moved == 3000, "5 s ahead of UTC on an 8 s period: 3 s on is the short way");

  uint32_t words[TxSchedule::kWords] = {};
  schedule.save(5000000, 5000, words);
  TxSchedule after;
  after.configure(9, 100, 8000);
  check(after.start(300000, 8000, words, false, false, 0) == TxSchedule::Start::Restored &&
        apart(after.sinceSlotUs(300000), schedule.sinceSlotUs(8000000), 8000000) == 0 && !after.onUtc(),
        "a reset goes on in UTC, and the next GPS time is a first one");
}

int main()
{
  testSlots();
  testRestore();
  testWoken();
  testRandom();
  testUtcClock();
  testUtcSlots();
  printf("%s: %d checks, %d failed\n", failures ? "FAILED" : "PASSED", checks, failures);
  return failures ? 1 : 0;
}
