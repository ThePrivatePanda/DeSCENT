#include "TxSchedule.h"

#include "../config.h"

#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS

namespace ChipSatApp
{

using namespace ChipSatConfig;

// The time in µs, the RTC's count at it, ns per count, and this over the four
static uint32_t checkOf(const uint32_t *words)
{
  uint32_t check = 0x5C4ED01EUL;
  for (size_t i = 0; i < TxSchedule::kWords - 1; ++i) {
    check = (check ^ words[i]) * 16777619UL;
  }
  return check;
}

void TxSchedule::configure(uint8_t csid, uint8_t boards, uint32_t periodMs)
{
  periodUs_ = periodMs * 1000;
  offsetUs_ = static_cast<uint32_t>(static_cast<uint64_t>(csid % boards) * periodUs_ / boards);
}

TxSchedule::Start TxSchedule::start(uint64_t clockUs, uint32_t rtcTicks, const uint32_t words[kWords], bool powerGone,
                                    bool diedUnderLoad, uint32_t seed)
{
  // Under the brown-out level the words can last a while on what the rail has left with the LSI stopped,
  // so they only count when the power was there throughout
  if (!powerGone && words[kWords - 1] == checkOf(words)) {
    const uint64_t savedUs = static_cast<uint64_t>(words[1]) << 32 | words[0];
    nsPerTick_ = words[3];
    aheadUs_ = savedUs + static_cast<uint64_t>(rtcTicks - words[2]) * nsPerTick_ / 1000 - clockUs;
    return Start::Restored;
  }
  if (!diedUnderLoad) {
    return Start::PowerOn;
  }
  seed = (seed ^ seed >> 16) * 2654435761UL;
  aheadUs_ = (seed ^ seed >> 15) % periodUs_;
  return Start::Random;
}

uint32_t TxSchedule::sinceSlotUs(uint64_t clockUs) const
{
  return static_cast<uint32_t>((clockUs + aheadUs_ + periodUs_ - offsetUs_) % periodUs_);
}

bool TxSchedule::inSlot(uint64_t clockUs) const
{
  return sinceSlotUs(clockUs) < kSlotWindowMs * 1000;
}

uint32_t TxSchedule::wholePeriodsMs(uint32_t ms) const
{
  const uint32_t periodMs = periodUs_ / 1000;
  return (ms + periodMs - 1) / periodMs * periodMs;
}

bool TxSchedule::toUtc(uint64_t aheadUs, int32_t &movedMs)
{
  const int64_t byUs = static_cast<int64_t>(aheadUs - aheadUs_);
  const int64_t slackUs = kUtcSlackMs * 1000;
  if (onUtc_ && byUs >= -slackUs && byUs <= slackUs) {
    return false;
  }
  aheadUs_ = aheadUs;
  onUtc_ = true;
  const int64_t periodUs = periodUs_;
  int64_t movedUs = byUs % periodUs;
  if (movedUs > periodUs / 2) {
    movedUs -= periodUs;
  } else if (movedUs < -periodUs / 2) {
    movedUs += periodUs;
  }
  movedMs = static_cast<int32_t>(movedUs / 1000);
  return true;
}

bool TxSchedule::save(uint64_t clockUs, uint32_t rtcTicks, uint32_t words[kWords])
{
  if (savedUs_ != 0 && clockUs - savedUs_ < kScheduleSaveMs * 1000) {
    return false;
  }
  savedUs_ = clockUs;
  if (rateFromTicks_ == 0) {
    rateFromUs_ = clockUs;
    rateFromTicks_ = rtcTicks;
  } else if (clockUs - rateFromUs_ >= kRateSpanUs && rtcTicks != rateFromTicks_) {   // an RTC that never started stands still
    nsPerTick_ = static_cast<uint32_t>((clockUs - rateFromUs_) * 1000 / (rtcTicks - rateFromTicks_));
    rateFromUs_ = clockUs;
    rateFromTicks_ = rtcTicks;
  }
  const uint64_t nowUs = clockUs + aheadUs_;
  words[0] = static_cast<uint32_t>(nowUs);
  words[1] = static_cast<uint32_t>(nowUs >> 32);
  words[2] = rtcTicks;
  words[3] = nsPerTick_;
  words[4] = checkOf(words);
  return true;
}

} // namespace ChipSatApp

#endif
