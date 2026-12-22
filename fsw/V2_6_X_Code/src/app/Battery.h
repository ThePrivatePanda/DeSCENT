#pragma once

#include <stdint.h>

namespace ChipSatApp
{

// What the cell has left to spend, from its voltage (config.h kBand*), and what each phase does in
// it (FlightController.h). The numbers are the battery events' what (log/SystemEvent.h), so they are
// what goes on the chip. Worse is higher
enum class Band : uint8_t
{
  None = 0,   // no reading yet this boot
  Nominal = 1,
  Low = 2,
  Critical = 3,
};

// The band a quiet reading puts the board in. volts is NAN when the gauge gave none, which is Low
// and never a rise. From None, at a start, the plain lines, and diedUnderLoad (STATUS.VL was set)
// one band lower. After that down on the plain lines, up only past kBandRise*, and never up in the air
Band bandFor(float volts, Band previous, bool diedUnderLoad, bool air);

const char *bandWord(Band band);

// kParkedBucketMs of parked time: the gauge's charge rate (CRATE) as each chunk read it, and the wakes
// that went out in it, by kind
struct ParkedBucket
{
  float crateSumPctPerHour = 0.0f;
  uint16_t crateReads = 0;
  uint16_t packetWakes = 0;   // a 55-byte packet
  uint16_t burstWakes = 0;    // a burst of ground packets
};

// The parked wake interval in Nominal from the gauge (config.h kParkedAdaptive). The budget is what
// the cell holds over kParkedReservePct spread over kParkedHorizonH. The floor is the drain averaged
// over the buckets less what their wakes cost, so it holds when the interval changed inside them, and a
// wake every T adds wakeMah / T to it. The shortest rung whose drain fits the budget; none, or the
// reserve reached, the longest. Fewer than kParkedBuckets, a bucket with no CRATE reading or no valid
// soc is configuredMs
uint32_t parkedWakeFromGauge(const ParkedBucket *buckets, uint8_t count, bool socValid, float socPercent, float wakeMah,
                             uint32_t configuredMs);

} // namespace ChipSatApp
