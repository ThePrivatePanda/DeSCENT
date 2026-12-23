#pragma once

#include <stddef.h>
#include <stdint.h>

namespace ChipSatApp
{

// When an LR-FHSS board may start a packet: at its own slot, (CSID mod boards) x period / boards into
// each period, counted in UTC from 1970 once the GPS has given it and from power-on until then. Boards
// with GPS time then take turns whenever each was switched on, and so do boards without it switched on
// together at a release, with nothing said between them. The time is a free-running microsecond count
// that a reset zeroes and a Stop1 holds still, so what has to outlive a reset is kept in five words of
// the RTC's backup registers with the RTC's own count, which runs on the LSI through a reset (RM0461
// 6.2.15). A woken board has lost its place until GPS time comes again: the time asleep isn't added,
// since the LSI drifts by more than a slot over a parked wake interval. A reset while parked does add it,
// off the RTC, so the place it restores is only rough until then
class TxSchedule
{
public:
  static constexpr size_t kWords = 5;

  enum class Start : uint8_t { PowerOn, Restored, Random };

  void configure(uint8_t csid, uint8_t boards, uint32_t periodMs);

  // Once, with the words as the reset left them. The power gone (a real power-on, or the supervisor
  // cutting it) starts at 0, or anywhere in the period if the cell's voltage says it was cut under
  // load. The seed is only used for that
  Start start(uint64_t clockUs, uint32_t rtcTicks, const uint32_t words[kWords], bool powerGone, bool diedUnderLoad,
              uint32_t seed);

  bool inSlot(uint64_t clockUs) const;
  uint32_t sinceSlotUs(uint64_t clockUs) const;   // since this board's last slot began
  uint32_t offsetMs() const { return offsetUs_ / 1000; }
  uint32_t intoPeriodMs(uint64_t clockUs) const { return static_cast<uint32_t>((clockUs + aheadUs_) % periodUs_ / 1000); }
  uint32_t wholePeriodsMs(uint32_t ms) const;   // ms rounded up to them

  // True the first time and then once every kScheduleSaveMs, with the words to keep. Measures the LSI
  // on the way, over kRateSpanUs at a time
  bool save(uint64_t clockUs, uint32_t rtcTicks, uint32_t words[kWords]);

  // UTC less the clock, off UtcClock. Taken the first time since the start or a wake, then only when it
  // is over kUtcSlackMs away. True if taken, with how far that moved the slots, the short way round
  bool toUtc(uint64_t aheadUs, int32_t &movedMs);
  bool onUtc() const { return onUtc_; }

  // the clock stood still and the RTC didn't
  void woken()
  {
    rateFromTicks_ = 0;
    onUtc_ = false;
  }

private:
  static constexpr uint64_t kRateSpanUs = 10000000;   // the RTC counts ms, so 1 in 10000

  uint32_t periodUs_ = 1;
  uint32_t offsetUs_ = 0;
  uint64_t aheadUs_ = 0;   // the schedule's time less the clock
  bool onUtc_ = false;
  uint64_t savedUs_ = 0;
  uint32_t nsPerTick_ = 1000000;   // LSI / 32 at its nominal 32 kHz
  uint64_t rateFromUs_ = 0;
  uint32_t rateFromTicks_ = 0;     // 0 for not started
};

} // namespace ChipSatApp
