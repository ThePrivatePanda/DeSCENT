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

} // namespace ChipSatApp
