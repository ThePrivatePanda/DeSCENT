// buildLRFHSSPacket, resetLRFHSS and stepLRFHSS from RadioLib 7.1.2 (src/modules/SX126x/SX126x_LR_FHSS.cpp),
// taken out of the SX126x class with its fields as parameters and nothing else changed. They are
// adapted from Semtech's LR-FHSS demo, whose licence is kept below as it requires.
//
//   The Clear BSD License
//   Copyright Semtech Corporation 2021. All rights reserved.
//
//   Redistribution and use in source and binary forms, with or without
//   modification, are permitted (subject to the limitations in the disclaimer
//   below) provided that the following conditions are met:
//       * Redistributions of source code must retain the above copyright
//         notice, this list of conditions and the following disclaimer.
//       * Redistributions in binary form must reproduce the above copyright
//         notice, this list of conditions and the following disclaimer in the
//         documentation and/or other materials provided with the distribution.
//       * Neither the name of the Semtech corporation nor the
//         names of its contributors may be used to endorse or promote products
//         derived from this software without specific prior written permission.
//
//   NO EXPRESS OR IMPLIED LICENSES TO ANY PARTY'S PATENT RIGHTS ARE GRANTED BY
//   THIS LICENSE. THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND
//   CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT
//   NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A
//   PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL SEMTECH CORPORATION BE
//   LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
//   CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
//   SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
//   INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
//   CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
//   ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
//   POSSIBILITY OF SUCH DAMAGE.
#include "lrfhss_oracle.h"

#include <string.h>
#include "utils/CRC.h"
#include "utils/FEC.h"
#include "utils/Utils.h"

namespace LrFhssOracle
{

static const size_t kMaxEncoded = 608;
static const size_t kHeaderBits = 114;
static const size_t kHeaderBytes = 10;
static const size_t kSyncWordBytes = 4;
static const size_t kFragmentBits = 48;
static const size_t kBlockBits = 50;

static const uint8_t kHeaderInterleaver[80] = {
  0,  18, 36, 54, 72, 4,  22, 40, 58, 76, 8,  26, 44, 62, 12, 30, 48, 66, 16, 34, 52, 70, 1,  19, 37, 55, 73,
  5,  23, 41, 59, 77, 9,  27, 45, 63, 13, 31, 49, 67, 17, 35, 53, 71, 2,  20, 38, 56, 74, 6,  24, 42, 60, 78,
  10, 28, 46, 64, 14, 32, 50, 68, 3,  21, 39, 57, 75, 7,  25, 43, 61, 79, 11, 29, 47, 65, 15, 33, 51, 69,
};

void whiten(const uint8_t *in, size_t length, uint8_t *out)
{
  uint8_t lfsr = 0xFF;
  for (size_t i = 0; i < length; i++) {
    uint8_t u = in[i] ^ lfsr;
    out[i] = ((u & 0x0F) << 4) | ((u & 0xF0) >> 4);
    lfsr = (lfsr << 1) | (((lfsr & 0x80) >> 7) ^ (((lfsr & 0x20) >> 5) ^ (((lfsr & 0x10) >> 4) ^ ((lfsr & 0x08) >> 3))));
  }
}

void buildPacket(const Params &p, const uint8_t *in, size_t in_len, uint8_t *out, size_t *out_len, size_t *out_bits,
                 size_t *out_hops)
{
  memset(out, 0, 256);
  whiten(in, in_len, out);

  RadioLibCRCInstance.size = 16;
  RadioLibCRCInstance.poly = 0x755B;
  RadioLibCRCInstance.init = 0xFFFF;
  RadioLibCRCInstance.out = 0x0000;
  uint16_t crc16 = RadioLibCRCInstance.checksum(out, in_len);
  out[in_len] = (crc16 >> 8) & 0xFF;
  out[in_len + 1] = crc16 & 0xFF;
  out[in_len + 2] = 0;

  uint8_t tmp[kMaxEncoded] = {0};
  size_t nb_bits = 0;
  RadioLibConvCodeInstance.begin(3);
  RadioLibConvCodeInstance.encode(out, 8 * (in_len + 2) + 6, tmp, &nb_bits);
  memset(out, 0, 256);

  if (p.codingRate != 3) {
    uint32_t matrix_index = 0;
    uint8_t matrix[15] = {1, 1, 0, 0, 1, 0, 1, 0, 0, 0, 1, 0, 1, 0, 0};
    uint8_t matrix_len = p.codingRate == 0 ? 15 : p.codingRate == 1 ? 6 : 3;
    uint32_t j = 0;
    for (uint32_t i = 0; i < nb_bits; i++) {
      if (matrix[matrix_index]) {
        if (TEST_BIT_IN_ARRAY_LSB(tmp, i)) {
          SET_BIT_IN_ARRAY_LSB(out, j);
        } else {
          CLEAR_BIT_IN_ARRAY_LSB(out, j);
        }
        j++;
      }
      if (++matrix_index == matrix_len) {
        matrix_index = 0;
      }
    }
    nb_bits = j;
    memcpy(tmp, out, (nb_bits + 7) / 8);
  }

  uint16_t step = 0;
  while ((size_t)(step * step) < nb_bits) {
    step++;
  }
  const uint16_t step_v = step >> 1;
  step <<= 1;
  uint16_t pos = 0;
  uint16_t st_idx = 0;
  uint16_t st_idx_init = 0;
  int16_t bits_left = nb_bits;
  uint16_t out_row_index = kHeaderBits * p.headerCount;
  while (bits_left > 0) {
    int16_t in_row_width = bits_left;
    if (in_row_width > (int16_t)kFragmentBits) {
      in_row_width = kFragmentBits;
    }
    CLEAR_BIT_IN_ARRAY_LSB(out, out_row_index);
    CLEAR_BIT_IN_ARRAY_LSB(out, out_row_index + 1);
    for (int16_t j = 0; j < in_row_width; j++) {
      if (TEST_BIT_IN_ARRAY_LSB(tmp, pos)) {
        SET_BIT_IN_ARRAY_LSB(out, j + 2 + out_row_index);
      } else {
        CLEAR_BIT_IN_ARRAY_LSB(out, j + 2 + out_row_index);
      }
      pos += step;
      if (pos >= nb_bits) {
        st_idx += step_v;
        if (st_idx >= step) {
          st_idx_init++;
          st_idx = st_idx_init;
        }
        pos = st_idx;
      }
    }
    bits_left -= kFragmentBits;
    out_row_index += 2 + in_row_width;
  }

  uint8_t raw_header[kHeaderBytes / 2];
  raw_header[0] = in_len;
  raw_header[1] = (p.codingRate << 3) | ((uint8_t)p.narrowGrid << 2) | (1 << 1) | (p.bandwidth >> 3);
  raw_header[2] = ((p.bandwidth & 0x07) << 5) | (p.hopSequenceId >> 4);
  raw_header[3] = ((p.hopSequenceId & 0x000F) << 4);
  RadioLibCRCInstance.size = 8;
  RadioLibCRCInstance.poly = 0x2F;
  RadioLibCRCInstance.init = 0xFF;
  RadioLibCRCInstance.out = 0x00;
  uint16_t header_offset = 0;
  for (size_t i = 0; i < p.headerCount; i++) {
    raw_header[3] = (raw_header[3] & ~0x0C) | ((p.headerCount - i - 1) << 2);
    raw_header[4] = RadioLibCRCInstance.checksum(raw_header, (kHeaderBytes / 2 - 1));
    uint8_t coded_header[kHeaderBytes] = {0};
    RadioLibConvCodeInstance.begin(2);
    RadioLibConvCodeInstance.encode(raw_header, 8 * kHeaderBytes / 2, coded_header);
    RadioLibConvCodeInstance.encode(raw_header, 8 * kHeaderBytes / 2, coded_header);
    CLEAR_BIT_IN_ARRAY_LSB(out, header_offset);
    CLEAR_BIT_IN_ARRAY_LSB(out, header_offset + 1);
    for (size_t j = 0; j < (8 * kHeaderBytes / 2); j++) {
      if (TEST_BIT_IN_ARRAY_LSB(coded_header, kHeaderInterleaver[j])) {
        SET_BIT_IN_ARRAY_LSB(out, header_offset + 2 + j);
      } else {
        CLEAR_BIT_IN_ARRAY_LSB(out, header_offset + 2 + j);
      }
    }
    for (size_t j = 0; j < (8 * kHeaderBytes / 2); j++) {
      if (TEST_BIT_IN_ARRAY_LSB(coded_header, kHeaderInterleaver[(8 * kHeaderBytes / 2) + j])) {
        SET_BIT_IN_ARRAY_LSB(out, header_offset + 2 + (8 * kHeaderBytes / 2) + (8 * kSyncWordBytes) + j);
      } else {
        CLEAR_BIT_IN_ARRAY_LSB(out, header_offset + 2 + (8 * kHeaderBytes / 2) + (8 * kSyncWordBytes) + j);
      }
    }
    for (size_t j = 0; j < (8 * kSyncWordBytes); j++) {
      if (TEST_BIT_IN_ARRAY_LSB(p.syncWord, j)) {
        SET_BIT_IN_ARRAY_LSB(out, header_offset + 2 + (8 * kHeaderBytes / 2) + j);
      } else {
        CLEAR_BIT_IN_ARRAY_LSB(out, header_offset + 2 + (8 * kHeaderBytes / 2) + j);
      }
    }
    header_offset += kHeaderBits;
  }

  uint16_t length_bits = (in_len + 2) * 8 + 6;
  switch (p.codingRate) {
    case 0: length_bits = ((length_bits * 6) + 4) / 5; break;
    case 1: length_bits = length_bits * 3 / 2; break;
    case 2: length_bits = length_bits * 2; break;
    case 3: length_bits = length_bits * 3; break;
  }
  *out_hops = (length_bits + 47) / 48 + p.headerCount;
  uint16_t payload_bits = length_bits / kFragmentBits * kBlockBits;
  uint16_t last_block_bits = length_bits % kFragmentBits;
  if (last_block_bits > 0) {
    payload_bits += last_block_bits + 2;
  }
  *out_bits = (kHeaderBits * p.headerCount) + payload_bits;
  *out_len = (*out_bits + 7) / 8;
}

bool hopSequence(const Params &p, size_t count, uint16_t *hops)
{
  const uint16_t numChan[] = {80, 176, 280, 376, 688, 792, 1480, 1584, 3120, 3224};
  const uint8_t lfsrPoly1[] = {33, 45, 48, 51, 54, 57};
  const uint8_t lfsrPoly2[] = {65, 68, 71, 72};
  const uint8_t lfsrPoly3[] = {142, 149};
  uint32_t nb_channel_in_grid = p.narrowGrid ? 8 : 52;
  uint16_t ngrid = numChan[p.bandwidth] / nb_channel_in_grid;
  uint16_t state = 6, poly = 0, seed = 0;
  switch (ngrid) {
    case 10: case 22: case 28: case 30: case 35: case 47:
      if (p.hopSequenceId >= 384) return false;
      poly = lfsrPoly1[p.hopSequenceId >> 6]; seed = p.hopSequenceId & 0x3F; break;
    case 60: case 62:
      if (p.hopSequenceId >= 384) return false;
      state = 56; poly = lfsrPoly1[p.hopSequenceId >> 6]; seed = p.hopSequenceId & 0x3F; break;
    case 86: case 99:
      poly = lfsrPoly2[p.hopSequenceId >> 7]; seed = p.hopSequenceId & 0x7F; break;
    case 185: case 198:
      poly = lfsrPoly3[p.hopSequenceId >> 8]; seed = p.hopSequenceId & 0xFF; break;
    case 390: case 403:
      poly = 264; seed = p.hopSequenceId; break;
    default:
      return false;
  }
  auto step = [&]() {
    uint16_t hop;
    do {
      uint16_t lsb = state & 1;
      state >>= 1;
      if (lsb) state ^= poly;
      hop = seed;
      if (hop != state) hop ^= state;
    } while (hop > ngrid);
    return hop;
  };
  for (int i = 0; i < 4 - p.headerCount; ++i) step();
  for (size_t i = 0; i < count; ++i) hops[i] = step();
  return true;
}

} // namespace LrFhssOracle
