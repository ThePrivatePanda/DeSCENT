#include "Battery.h"
#include <math.h>
#include "../config.h"
#include "../constants.h"

namespace ChipSatApp
{

using namespace ChipSatConfig;

Band bandFor(float volts, Band previous, bool diedUnderLoad, bool air)
{
  const Band plain = isnan(volts) ? (kBenchNoCell ? Band::Nominal : Band::Low)
                   : volts < kBandLowV ? Band::Critical
                   : volts <= kBandNominalV ? Band::Low
                   : Band::Nominal;
  if (previous == Band::None) {
    return diedUnderLoad && plain != Band::Critical ? static_cast<Band>(static_cast<uint8_t>(plain) + 1) : plain;
  }
  if (plain >= previous) {
    return plain;
  }
  if (air || isnan(volts)) {
    return previous;
  }
  const Band risen = volts >= kBandRiseNominalV ? Band::Nominal : volts >= kBandRiseLowV ? Band::Low : Band::Critical;
  return risen < previous ? risen : previous;
}

uint32_t parkedWakeFromGauge(const ParkedBucket *buckets, uint8_t count, bool socValid, float socPercent, float wakeMah,
                             uint32_t configuredMs)
{
  constexpr uint32_t longestMs = kParkedRungsMs[sizeof kParkedRungsMs / sizeof kParkedRungsMs[0] - 1];
  if (!socValid || count < kParkedBuckets) {
    return configuredMs;
  }
  float crate = 0.0f;
  float spentMah = 0.0f;
  for (uint8_t i = 0; i < count; ++i) {
    if (buckets[i].crateReads == 0) {
      return configuredMs;
    }
    crate += buckets[i].crateSumPctPerHour / buckets[i].crateReads;
    spentMah += buckets[i].packetWakes * kPacketWakeMah + buckets[i].burstWakes * kBurstWakeMah;
  }
  if (socPercent <= kParkedReservePct) {
    return longestMs;
  }
  const float hours = count * (kParkedBucketMs / 3600000.0f);
  const float drainMa = -crate / count / 100.0f * ChipSatConstants::kCellMah;
  const float floorMa = drainMa - spentMah / hours;
  const float budgetMa = (socPercent - kParkedReservePct) / 100.0f * ChipSatConstants::kCellMah / kParkedHorizonH;
  for (uint32_t rungMs : kParkedRungsMs) {
    if (floorMa + wakeMah / (rungMs / 3600000.0f) <= budgetMa) {
      return rungMs;
    }
  }
  return longestMs;
}

const char *bandWord(Band band)
{
  switch (band) {
    case Band::Nominal: return "nominal";
    case Band::Low: return "low";
    case Band::Critical: return "critical";
    default: return "none";
  }
}

} // namespace ChipSatApp
