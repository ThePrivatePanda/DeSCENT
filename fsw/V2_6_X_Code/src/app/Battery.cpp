#include "Battery.h"
#include <math.h>
#include "../config.h"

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
