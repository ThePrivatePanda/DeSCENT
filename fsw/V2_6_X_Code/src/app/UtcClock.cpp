#include "UtcClock.h"

#include <algorithm>

#include "../config.h"

#if CHIPSAT_DOWNLINK == CHIPSAT_DOWNLINK_LRFHSS

namespace ChipSatApp
{

using namespace ChipSatConfig;

bool UtcClock::stamp(uint64_t clockUs, int64_t utcUs, uint32_t accNs)
{
  if (accNs > kUtcMaxAccNs) {
    count_ = 0;
    return false;
  }
  const uint64_t ahead = static_cast<uint64_t>(utcUs) - clockUs;
  if (count_ == 0 || std::max(most_, ahead) - std::min(least_, ahead) > kUtcAgreeMs * 1000) {
    least_ = most_ = ahead;
    count_ = 1;
    return false;
  }
  least_ = std::min(least_, ahead);
  most_ = std::max(most_, ahead);
  if (++count_ < kUtcStamps) {
    return false;
  }
  count_ = 0;
  return true;
}

} // namespace ChipSatApp

#endif
