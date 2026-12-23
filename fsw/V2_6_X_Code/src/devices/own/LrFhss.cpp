#include "LrFhss.h"

#include <string.h>

namespace ChipSatDevices
{
namespace LrFhss
{

namespace
{

constexpr size_t kHeaderBytes = 5;
constexpr size_t kCodedHeaderBits = 2 * 8 * kHeaderBytes;

bool bitAt(const uint8_t *bytes, size_t index)
{
  return (bytes[index / 8] >> (7 - index % 8) & 1) != 0;
}

// Appends to a frame that starts out all zeros
struct BitWriter
{
  uint8_t *out;
  size_t at;

  void put(bool bit)
  {
    if (bit) {
      out[at / 8] |= static_cast<uint8_t>(0x80 >> at % 8);
    }
    ++at;
  }
};

// The order coded bits are sent in, header and payload alike: strides of twice the square root, each
// pass from a new start
class Interleaver
{
public:
  explicit Interleaver(size_t bits) : bits_(bits)
  {
    size_t root = 0;
    while (root * root < bits) {
      ++root;
    }
    stride_ = 2 * root;
    startStep_ = root / 2;
  }

  size_t next()
  {
    const size_t index = at_;
    at_ += stride_;
    if (at_ >= bits_) {
      start_ += startStep_;
      if (start_ >= stride_) {
        start_ = ++firstStart_;
      }
      at_ = start_;
    }
    return index;
  }

private:
  size_t bits_;
  size_t stride_;
  size_t startStep_;
  size_t at_ = 0;
  size_t start_ = 0;
  size_t firstStart_ = 0;
};

// Of every period bits out of the 1/3 coder, the ones that are sent
struct Puncture
{
  uint8_t period;
  uint8_t kept;
  uint8_t at[6];
};

constexpr Puncture kPuncture[4] = {
  {15, 6, {0, 1, 4, 6, 10, 12}},
  {6, 3, {0, 1, 4}},
  {3, 2, {0, 1}},
  {3, 3, {0, 1, 2}},
};

// Coded bit index of the payload: 1/3, constraint length 7, 133 171 165 in octal, worked out from the 7
// bits it depends on, so the 1400 coded bits never have to be held. The taps are mirrored, the newest
// bit is the lowest here
bool codedPayloadBit(const Puncture &puncture, const uint8_t *data, size_t index)
{
  constexpr uint8_t taps[3] = {0x6D, 0x4F, 0x57};
  const size_t coded = index / puncture.kept * puncture.period + puncture.at[index % puncture.kept];
  const size_t newest = coded / 3;
  uint8_t window = 0;
  for (size_t back = 0; back < 7 && back <= newest; ++back) {
    window |= static_cast<uint8_t>(bitAt(data, newest - back) << back);
  }
  return __builtin_parity(window & taps[coded % 3]) != 0;
}

// 1/2, constraint length 5, 27 31 in octal, tail biting: the bits before the first are the last ones
bool codedHeaderBit(const uint8_t *header, size_t index)
{
  constexpr uint8_t taps[2] = {0x1D, 0x13};
  constexpr size_t bits = 8 * kHeaderBytes;
  uint8_t window = 0;
  for (size_t back = 0; back < 5; ++back) {
    window |= static_cast<uint8_t>(bitAt(header, (index / 2 + bits - back) % bits) << back);
  }
  return __builtin_parity(window & taps[index % 2]) != 0;
}

uint16_t payloadCrc(const uint8_t *data, size_t length)
{
  uint16_t crc = 0xFFFF;
  for (size_t i = 0; i < length; ++i) {
    crc ^= static_cast<uint16_t>(data[i] << 8);
    for (uint8_t bit = 0; bit < 8; ++bit) {
      crc = static_cast<uint16_t>((crc & 0x8000) != 0 ? crc << 1 ^ 0x755B : crc << 1);
    }
  }
  return crc;
}

uint8_t headerCrc(const uint8_t *data, size_t length)
{
  uint8_t crc = 0xFF;
  for (size_t i = 0; i < length; ++i) {
    crc ^= data[i];
    for (uint8_t bit = 0; bit < 8; ++bit) {
      crc = static_cast<uint8_t>((crc & 0x80) != 0 ? crc << 1 ^ 0x2F : crc << 1);
    }
  }
  return crc;
}

} // namespace

void whiten(const uint8_t *in, size_t length, uint8_t *out)
{
  uint8_t lfsr = 0xFF;   // x^8 + x^6 + x^5 + x^4 + 1
  for (size_t i = 0; i < length; ++i) {
    const uint8_t white = in[i] ^ lfsr;
    out[i] = static_cast<uint8_t>(white << 4 | white >> 4);
    lfsr = static_cast<uint8_t>(lfsr << 1 | __builtin_parity(lfsr & 0xB8));
  }
}

size_t buildFrame(const Config &config, const uint8_t *payload, size_t length, uint8_t *frame)
{
  const size_t bytes = (frameBits(config, length) + 7U) / 8;
  if (length > kMaxPayloadBytes || bytes > kMaxFrameBytes) {
    return 0;
  }
  memset(frame, 0, bytes);
  BitWriter writer = {frame, 0};

  uint8_t header[kHeaderBytes] = {
    static_cast<uint8_t>(length),
    static_cast<uint8_t>(static_cast<uint8_t>(config.codingRate) << 3 | (config.narrowGrid ? 1 : 0) << 2 |
                         1 << 1 /* hopping */ | config.bandwidth >> 3),
    static_cast<uint8_t>(config.bandwidth << 5 | config.hopId >> 4)};
  for (uint8_t left = config.headers; left-- > 0;) {
    header[3] = static_cast<uint8_t>(config.hopId << 4 | left << 2);
    header[4] = headerCrc(header, 4);
    writer.at += 2;
    Interleaver order(kCodedHeaderBits);
    for (size_t i = 0; i < kCodedHeaderBits; ++i) {
      if (i == kCodedHeaderBits / 2) {
        for (size_t bit = 0; bit < 8 * sizeof kSyncWord; ++bit) {
          writer.put(bitAt(kSyncWord, bit));
        }
      }
      writer.put(codedHeaderBit(header, order.next()));
    }
  }

  uint8_t data[kMaxPayloadBytes + 3];
  whiten(payload, length, data);
  const uint16_t crc = payloadCrc(data, length);
  data[length] = static_cast<uint8_t>(crc >> 8);
  data[length + 1] = static_cast<uint8_t>(crc);
  data[length + 2] = 0;
  const uint16_t coded = codedBits(config.codingRate, length);
  Interleaver order(coded);
  for (size_t i = 0; i < coded; ++i) {
    if (i % kFragmentBits == 0) {
      writer.at += 2;
    }
    writer.put(codedPayloadBit(kPuncture[static_cast<uint8_t>(config.codingRate)], data, order.next()));
  }
  return bytes;
}

uint8_t planHops(const Config &config, size_t length, Hop *hops)
{
  // carriers of 488.28 Hz in each bandwidth, and between two positions of the grid
  constexpr uint16_t carriers[10] = {80, 176, 280, 376, 688, 792, 1480, 1584, 3120, 3224};
  constexpr int32_t carrierSteps = 512;
  const int32_t cell = config.narrowGrid ? 8 : 52;
  const int32_t positions = carriers[config.bandwidth] / cell;

  // The hop generator is a shift register over the positions, its polynomial and seed the hop ID
  uint16_t state = 6;
  uint16_t poly = 0;
  uint16_t seed = 0;
  if (positions == 10 || positions == 22 || positions == 28 || positions == 30 || positions == 35 || positions == 47 ||
      positions == 60 || positions == 62) {
    constexpr uint8_t polys[6] = {33, 45, 48, 51, 54, 57};
    if (config.hopId >= 384) {
      return 0;
    }
    state = positions >= 60 ? 56 : 6;
    poly = polys[config.hopId >> 6];
    seed = config.hopId & 0x3F;
  } else if (positions == 86 || positions == 99) {
    constexpr uint8_t polys[4] = {65, 68, 71, 72};
    poly = polys[config.hopId >> 7];
    seed = config.hopId & 0x7F;
  } else if (positions == 185 || positions == 198) {
    constexpr uint8_t polys[2] = {142, 149};
    poly = polys[config.hopId >> 8];
    seed = config.hopId & 0xFF;
  } else if (positions == 390 || positions == 403) {
    poly = 264;
    seed = config.hopId;
  } else {
    return 0;
  }

  const uint8_t count = hopCount(config, length);
  uint16_t bitsLeft = frameBits(config, length);
  const int32_t centre = ((1 + positions % 2) * cell / 2 + config.deviceOffset) * carrierSteps;
  // a packet with fewer headers starts as far into the sequence as if the missing ones had been sent
  for (int hop = config.headers - 4; hop < count; ++hop) {
    uint16_t position;
    do {
      state = static_cast<uint16_t>((state & 1) != 0 ? state >> 1 ^ poly : state >> 1);
      position = state == seed ? seed : state ^ seed;
    } while (position > positions);
    if (hop < 0) {
      continue;
    }
    const int32_t index = position - 1 >= positions / 2 ? position - 1 - positions : position - 1;
    hops[hop].steps = -index * cell * carrierSteps - centre;
    if (hop < config.headers && (config.headers - hop) % 2 == 0) {
      hops[hop].steps += carrierSteps / 2;
    }
    // the first header a symbol longer for the pulse shape, taken off the last block
    uint16_t symbols = hop == 0 ? kHeaderBits + 1 : hop < config.headers ? kHeaderBits : kBlockBits;
    if (symbols > bitsLeft) {
      symbols = bitsLeft;
    }
    hops[hop].symbols = symbols;
    bitsLeft -= symbols;
  }
  return count;
}

void HopFeed::start(const Config &config, size_t length)
{
  headers_ = config.headers;
  hops_ = hopCount(config, length);
  next_ = kSlots;
  onAir_ = 0;
  latest_ = 0;
}

uint8_t HopFeed::hopAt(uint32_t ms) const
{
  const uint32_t symbol = ms * 125 / 256;   // ms / 2.048
  const uint32_t headerEnd = headers_ * kHeaderBits + 1U;
  const uint32_t hop = symbol < headerEnd ? (symbol == 0 ? 0 : (symbol - 1) / kHeaderBits)
                                          : headers_ + (symbol - headerEnd) / kBlockBits;
  return static_cast<uint8_t>(hop < hops_ ? hop : hops_ - 1U);
}

// The margin is 5 ms for the start and the tick, and 1 in 32 for a clock running on MSI
void HopFeed::interrupted(bool hopped, uint32_t sinceStartMs)
{
  const uint32_t marginMs = 5 + sinceStartMs / 32;
  const uint8_t least = hopAt(sinceStartMs > marginMs ? sinceStartMs - marginMs : 0);
  latest_ = hopAt(sinceStartMs + marginMs);
  if (hopped) {
    ++onAir_;
  }
  if (onAir_ < least) {
    onAir_ = least;
  } else if (onAir_ > latest_) {
    onAir_ = latest_;
  }
}

bool HopFeed::next(uint8_t &hop)
{
  if (next_ < latest_ + 2) {   // too late for these, they went or go out from an old entry
    next_ = latest_ + 2;
  }
  if (next_ >= hops_ || next_ >= onAir_ + kSlots) {
    return false;
  }
  hop = next_++;
  return true;
}

} // namespace LrFhss
} // namespace ChipSatDevices
