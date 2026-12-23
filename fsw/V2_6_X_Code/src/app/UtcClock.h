#pragma once

#include <stdint.h>

namespace ChipSatApp
{

// When GPS time is good enough to put the LR-FHSS slots on (TxSchedule::toUtc). Until the receiver has
// solved for time it says 20 ms and is 90 to 290 ms off, then under 1 ms and right (24 boots of flight
// logs, October to December 2026). A frame can only be noticed late, by up to 80 ms in those, so of a
// run that agrees the earliest counts
class UtcClock
{
public:
  // One NAV-PVT: its UTC, the receiver's own error, and the slot clock as its frame started. True when it
  // is the last of kUtcStamps good ones in a row, and the next run starts
  bool stamp(uint64_t clockUs, int64_t utcUs, uint32_t accNs);
  void restart() { count_ = 0; }
  uint64_t aheadUs() const { return most_; }   // UTC less the slot clock, from the run just finished

private:
  uint64_t least_ = 0;
  uint64_t most_ = 0;
  uint8_t count_ = 0;
};

} // namespace ChipSatApp
