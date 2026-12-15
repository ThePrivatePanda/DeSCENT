#pragma once

// RadioLib 7.1.2's LR-FHSS encoder and hop sequence, as free functions, for test_lrfhss.cpp to check
// our own against. Test-only: never built into the firmware
#include <stddef.h>
#include <stdint.h>

namespace LrFhssOracle
{

struct Params
{
  uint8_t codingRate;     // 0 5/6, 1 2/3, 2 1/2, 3 1/3 (the header's own numbering)
  uint8_t bandwidth;      // 0 39.06 kHz ... 8 1523.4 kHz, 9 1574.2 kHz
  bool narrowGrid;        // false: the FCC grid, 25.390625 kHz
  uint8_t headerCount;    // 1 to 4
  uint16_t hopSequenceId; // 0 to 511
  uint8_t syncWord[4];
};

// The whitened payload, its bytes nibble-swapped as the radio sends them
void whiten(const uint8_t *in, size_t length, uint8_t *out);

// The whole frame for the radio's buffer: headers, then the payload blocks. Bits are MSB first in each
// byte. out needs 256 bytes
void buildPacket(const Params &params, const uint8_t *payload, size_t length, uint8_t *out, size_t *outBytes,
                 size_t *outBits, size_t *outHops);

// The grid index of each hop, in order, after the 4 - headerCount steps the radio skips
bool hopSequence(const Params &params, size_t count, uint16_t *hops);

} // namespace LrFhssOracle
