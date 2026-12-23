#pragma once
// LR-FHSS frames and hop plans: the radio only sends the bits it is given and hops where it is told
// (DS_SX1261-2 Rev 2.2, 6.3 and 14.4), the rest is here. No Arduino in it, test_lrfhss.cpp checks it bit
// for bit against RadioLib 7.1.2. The format's own numbers (polynomials, grids, the hop generator) are
// the ones Semtech's demo uses (github.com/Lora-net/SWDM001)

#include <stddef.h>
#include <stdint.h>

namespace ChipSatDevices
{
namespace LrFhss
{

constexpr uint32_t kSymbolUs = 2048;       // 488.28125 bit/s
constexpr uint16_t kHeaderBits = 114;      // 2 guard, half the header, the sync word, the other half
constexpr uint16_t kFragmentBits = 48;     // coded payload per hop
constexpr uint16_t kBlockBits = 50;        // with its 2 guard bits
constexpr uint8_t  kSyncWord[4] = {0x12, 0xAD, 0x10, 0x1B};
constexpr size_t   kMaxFrameBytes = 255;   // the radio's packet length is one register
constexpr size_t   kMaxPayloadBytes = 189; // fills it at 5/6 with one header
constexpr uint8_t  kMaxHops = 40;          // the same frame
constexpr uint8_t  kSlots = 16;            // the radio's hop table

// As the header numbers them
enum class CodingRate : uint8_t { FiveSixths, TwoThirds, Half, Third };

struct Config
{
  CodingRate codingRate;
  uint8_t bandwidth;     // 0 39.06 kHz, 6 722.66, 8 1523.4, 9 1574.2, the rest between
  bool narrowGrid;       // 3.90625 kHz between positions, otherwise 25.390625
  uint8_t headers;       // 1 to 4
  uint16_t hopId;        // 0 to 383, or 511 from 86 positions up
  int8_t deviceOffset;   // every hop moved down by this many 488.28 Hz
};

// The two settings a board can have (Settings.h kOffFhssPreset)
constexpr uint8_t kPresetLead = 1;   // the lab lead's, so his decoder can check our transmitter
constexpr uint8_t kPresetOurs = 2;   // the fleet's: a hop ID per packet and each board its own place in the grid's cells

constexpr uint16_t rotatingHopId(uint8_t csid, uint16_t counter)
{
  return static_cast<uint16_t>((((static_cast<uint32_t>(csid) << 16 | counter) * 2654435761UL & 0xFFFFFFFFUL) >> 16) % 384);
}

constexpr Config presetConfig(uint8_t preset, uint8_t csid, uint16_t counter)
{
  return preset == kPresetOurs
    ? Config{CodingRate::Third, 8, false, 3, rotatingHopId(csid, counter), static_cast<int8_t>(csid * 23 % 52 - 26)}
    : Config{CodingRate::TwoThirds, 6, true, 3, static_cast<uint16_t>(csid % 2 == 0 ? 256 : 299), 0};
}

// The payload, its CRC and the coder's 6 bit tail, coded and punctured
constexpr uint16_t codedBits(CodingRate rate, size_t length)
{
  const uint16_t bits = static_cast<uint16_t>(8 * (length + 2) + 6);
  return rate == CodingRate::FiveSixths ? (bits * 6 + 4) / 5
       : rate == CodingRate::TwoThirds  ? bits * 3 / 2
       : rate == CodingRate::Half       ? bits * 2
                                        : bits * 3;
}

constexpr uint16_t frameBits(const Config &config, size_t length)
{
  const uint16_t coded = codedBits(config.codingRate, length);
  return config.headers * kHeaderBits + coded + 2 * ((coded + kFragmentBits - 1) / kFragmentBits);
}

constexpr uint8_t hopCount(const Config &config, size_t length)
{
  return static_cast<uint8_t>(config.headers + (codedBits(config.codingRate, length) + kFragmentBits - 1) / kFragmentBits);
}

constexpr uint32_t airtimeUs(const Config &config, size_t length)
{
  return frameBits(config, length) * kSymbolUs;
}

static_assert(frameBits(presetConfig(kPresetLead, 2, 0), 55) == 1065 && hopCount(presetConfig(kPresetLead, 2, 0), 55) == 18, "lead");
static_assert(frameBits(presetConfig(kPresetOurs, 2, 0), 55) == 1786 && hopCount(presetConfig(kPresetOurs, 2, 0), 55) == 32, "ours");

// The whitened payload, its bytes nibble-swapped as they are sent
void whiten(const uint8_t *in, size_t length, uint8_t *out);

// The frame for the radio's buffer, first bit in the top of the first byte, into kMaxFrameBytes. Its
// length in bytes, 0 if it doesn't fit
size_t buildFrame(const Config &config, const uint8_t *payload, size_t length, uint8_t *frame);

struct Hop
{
  uint16_t symbols;
  int32_t steps;   // from the carrier, in the radio's frequency steps (32 MHz / 2^25)
};

// Every hop of the packet in order, into kMaxHops. How many, 0 for a hop ID or grid the format doesn't have
uint8_t planHops(const Config &config, size_t length, Hop *hops);

// Which hops still have to go into the radio's 16 slots, and when. Hop n goes into slot n % 16, once
// hop n - 16 is over, so neither the slot on air nor the next one is written: RadioLib 7.1.2 writes a
// slot at any radio interrupt, and on 2026-09-21 every packet's second header went out on hop 17's
// frequency. The hops are counted by the radio's interrupts, held to what the time since the start
// allows: two hops merged into one flag, or one flagged where the radio starts the first, put the
// count right again
class HopFeed
{
public:
  void start(const Config &config, size_t length);   // the first 16 are in
  void interrupted(bool hopped, uint32_t sinceStartMs);
  bool next(uint8_t &hop);   // one to write now, false with none
  uint8_t onAir() const { return onAir_; }

private:
  uint8_t hopAt(uint32_t ms) const;

  uint8_t headers_ = 0;
  uint8_t hops_ = 0;
  uint8_t next_ = 0;
  uint8_t onAir_ = 0;
  uint8_t latest_ = 0;   // the furthest it can have got, by the time
};

} // namespace LrFhss
} // namespace ChipSatDevices
