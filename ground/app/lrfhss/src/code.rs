// The bit layer of LR-FHSS: header fields, hop sequences, codes, interleavers and whitening, each the
// inverse of what the transmitter does. The tables and the transmit side they invert are Semtech's
// LR-FHSS demo's (SWDM001), read in the form RadioLib 7.1.2 has it (fsw/V2_6_X_Tests/test/lrfhss_oracle.cpp):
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
//
// Soft bits are log-likelihood ratios everywhere: above 0 is a 1, and 0 says nothing.

pub const SYMBOL_HZ: f64 = 488.28125;
pub const HEADER_BITS: usize = 114;   // 2 zeros, 40 coded, 32 of sync word, 40 coded
pub const SYNC_AT: usize = 42;
pub const BLOCK_BITS: usize = 50;     // 2 zeros and 48 coded

const HEADER_INTERLEAVER: [u8; 80] = [
    0, 18, 36, 54, 72, 4, 22, 40, 58, 76, 8, 26, 44, 62, 12, 30, 48, 66, 16, 34, 52, 70, 1, 19, 37, 55, 73,
    5, 23, 41, 59, 77, 9, 27, 45, 63, 13, 31, 49, 67, 17, 35, 53, 71, 2, 20, 38, 56, 74, 6, 24, 42, 60, 78,
    10, 28, 46, 64, 14, 32, 50, 68, 3, 21, 39, 57, 75, 7, 25, 43, 61, 79, 11, 29, 47, 65, 15, 33, 51, 69,
];

// By state, a byte each: the output for a 0 in the high nibble, for a 1 in the low one
const RATE_1_3: [u32; 16] = [
    0x07347043, 0x61521625, 0x16256152, 0x70430734, 0x43703407, 0x25165261, 0x52612516, 0x34074370,
    0x70430734, 0x16256152, 0x61521625, 0x07347043, 0x34074370, 0x52612516, 0x25165261, 0x43703407,
];
const RATE_1_2: [u32; 4] = [0x03122130, 0x21300312, 0x30211203, 0x12033021];

fn output(table: &[u32], state: usize, bit: usize) -> usize {
    (table[state / 4] >> ((3 - state % 4) * 8 + (1 - bit) * 4) & 0xF) as usize
}

// What the header calls a coding rate, and which bits of the rate 1/3 code it sends
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Coding(pub u8);

impl Coding {
    pub fn name(self) -> &'static str {
        ["5/6", "2/3", "1/2", "1/3"][self.0 as usize]
    }

    fn sent(self) -> &'static [bool] {
        const T: bool = true;
        const F: bool = false;
        match self.0 {
            0 => &[T, T, F, F, T, F, T, F, F, F, T, F, T, F, F],
            1 => &[T, T, F, F, T, F],
            2 => &[T, T, F],
            _ => &[T],
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Header {
    pub length: u8,
    pub coding: Coding,
    pub narrow: bool,     // the 3.90625 kHz grid, not the 25.390625 kHz one
    pub bandwidth: u8,
    pub hop_id: u16,
    pub left: u8,         // headers of this packet still to come
}

fn crc(bytes: &[u8], poly: u16, width: u32, init: u16) -> u16 {
    let top = 1u16 << (width - 1);
    let mask = (top - 1) | top;
    bytes.iter().fold(init, |crc, b| {
        (0..8).fold(crc ^ (*b as u16) << (width - 8), |c, _| if c & top != 0 { c << 1 ^ poly } else { c << 1 }) & mask
    })
}

impl Header {
    fn bytes(&self) -> [u8; 5] {
        let mut b = [
            self.length,
            self.coding.0 << 3 | (self.narrow as u8) << 2 | 1 << 1 | self.bandwidth >> 3,
            (self.bandwidth & 7) << 5 | (self.hop_id >> 4) as u8,
            (self.hop_id << 4) as u8 | self.left << 2,
            0,
        ];
        b[4] = crc(&b[..4], 0x2F, 8, 0xFF) as u8;
        b
    }

    fn read(b: [u8; 5]) -> Option<Header> {
        let h = Header {
            length: b[0],
            coding: Coding(b[1] >> 3 & 3),
            narrow: b[1] & 4 != 0,
            bandwidth: (b[1] & 1) << 3 | b[2] >> 5,
            hop_id: (b[2] as u16 & 0x1F) << 4 | b[3] as u16 >> 4,
            left: b[3] >> 2 & 3,
        };
        // which also turns away a modulation other than GMSK, hopping off and the unused bits set
        (h.length > 0 && h.bytes() == b).then_some(h)
    }

    // The coded bits either side of the sync word, most likely of all tail-biting codewords
    pub fn decode(llr: &[f32]) -> Option<Header> {
        let mut coded = [0f32; 80];
        for (j, at) in HEADER_INTERLEAVER.iter().enumerate() {
            coded[*at as usize] = llr[if j < 40 { 2 + j } else { SYNC_AT + 32 + j - 40 }];
        }
        let gain: Vec<[f32; 4]> = coded.chunks_exact(2).map(|c| [0.0, c[1], c[0], c[0] + c[1]]).collect();
        let mut best = (f32::NEG_INFINITY, 0u64);
        for start in 0..16 {
            let mut metric = [f32::NEG_INFINITY; 16];
            let mut path = [0u64; 16];
            metric[start] = 0.0;
            for g in &gain {
                let (was, from) = (metric, path);
                for to in 0..16 {
                    let bit = to & 1;
                    let (a, b) = (to >> 1, to >> 1 | 8);
                    let (ma, mb) = (was[a] + g[output(&RATE_1_2, a, bit)], was[b] + g[output(&RATE_1_2, b, bit)]);
                    metric[to] = ma.max(mb);
                    path[to] = (if mb > ma { from[b] } else { from[a] }) << 1 | bit as u64;
                }
            }
            if metric[start] > best.0 {
                best = (metric[start], path[start]);
            }
        }
        Header::read(best.1.to_be_bytes()[3..].try_into().unwrap())
    }

    pub fn encode(&self, sync: [u8; 4]) -> [u8; HEADER_BITS] {
        let info = bits(&self.bytes());
        // the encoder starts from the state it will end in
        let mut state = info[36..].iter().fold(0, |s, b| s << 1 | *b as usize);
        let mut coded = [0u8; 80];
        for (pair, bit) in coded.chunks_exact_mut(2).zip(&info) {
            let out = output(&RATE_1_2, state, *bit as usize);
            pair.copy_from_slice(&[(out >> 1) as u8, (out & 1) as u8]);
            state = (state << 1 | *bit as usize) & 15;
        }
        let mut frame = [0u8; HEADER_BITS];
        for (j, at) in HEADER_INTERLEAVER.iter().enumerate() {
            frame[if j < 40 { 2 + j } else { SYNC_AT + 32 + j - 40 }] = coded[*at as usize];
        }
        frame[SYNC_AT..SYNC_AT + 32].copy_from_slice(&bits(&sync));
        frame
    }

    fn info_bits(&self) -> usize {
        8 * (self.length as usize + 2) + 6
    }

    fn coded_bits(&self) -> usize {
        let sent = self.coding.sent();
        (0..3 * self.info_bits()).filter(|i| sent[i % sent.len()]).count()
    }

    // Bits on air after the headers, the two zeros that open each block included
    pub fn payload_bits(&self) -> usize {
        let coded = self.coded_bits();
        coded + 2 * coded.div_ceil(BLOCK_BITS - 2)
    }

    pub fn grid_hz(&self) -> f64 {
        SYMBOL_HZ * self.channels() as f64
    }

    fn channels(&self) -> i32 {
        if self.narrow { 8 } else { 52 }
    }

    // Where each hop goes, in Hz from the carrier: four for the headers, the one with `left` to come at
    // 3 - left, then the payload's. None for a band the standard does not have or a hop ID past its end
    pub fn hops(&self) -> Option<Vec<f64>> {
        let grid = *[80, 176, 280, 376, 688, 792, 1480, 1584, 3120, 3224].get(self.bandwidth as usize)? / self.channels();
        let id = self.hop_id;
        let (mut state, poly, seed) = match grid {
            10 | 22 | 28 | 30 | 35 | 47 | 60 | 62 => {
                let poly = *[33u16, 45, 48, 51, 54, 57].get(id as usize >> 6)?;
                (if grid >= 60 { 56 } else { 6 }, poly, id & 0x3F)
            }
            86 | 99 => (6, [65, 68, 71, 72][id as usize >> 7], id & 0x7F),
            185 | 198 => (6, [142, 149][id as usize >> 8], id & 0xFF),
            390 | 403 => (6, 264, id),
            _ => return None,
        };
        let payload = self.payload_bits().div_ceil(BLOCK_BITS);
        let hops = (0..4 + payload).map(|i| {
            let n = loop {
                state = if state & 1 == 1 { state >> 1 ^ poly } else { state >> 1 };
                let n = if state == seed { seed } else { state ^ seed };
                if n as i32 <= grid {
                    break n as i32 - 1;
                }
            };
            let n = if n >= grid / 2 { n - grid } else { n };
            // half a grid step, or a whole one on an odd grid, and a header with an odd count left half a channel up
            let shift = n * self.channels() + (1 + grid % 2) * (self.channels() / 2);
            -shift as f64 * SYMBOL_HZ + if i == 0 || i == 2 { SYMBOL_HZ / 2.0 } else { 0.0 }
        });
        Some(hops.collect())
    }

    // Where in the rate 1/3 code's output each coded bit on air comes from
    fn order(&self) -> Vec<usize> {
        let count = self.coded_bits();
        let sent = self.coding.sent();
        let kept: Vec<usize> = (0..3 * self.info_bits()).filter(|i| sent[i % sent.len()]).collect();
        let root = (0..).find(|r| r * r >= count).unwrap();
        let step = 2 * root;
        let (mut pos, mut start, mut row) = (0, 0, 0);
        let mut order = Vec::with_capacity(count);
        while order.len() < count {
            order.push(kept[pos]);
            pos += step;
            if pos >= count {
                start += root / 2;
                if start >= step {
                    row += 1;
                    start = row;
                }
                pos = start;
            }
        }
        order
    }

    // The payload from the soft bits after the headers, and whether its CRC passed
    pub fn decode_payload(&self, llr: &[f32]) -> (Vec<u8>, bool) {
        let mut coded = vec![0f32; 3 * self.info_bits()];
        let on_air = llr.chunks(BLOCK_BITS).flat_map(|b| &b[2..]);
        for (at, l) in self.order().into_iter().zip(on_air) {
            coded[at] = *l;
        }
        let mut metric = [f32::NEG_INFINITY; 64];
        metric[0] = 0.0;
        let mut from = Vec::with_capacity(self.info_bits());
        for c in coded.chunks_exact(3) {
            let gain: [f32; 8] = std::array::from_fn(|o| {
                (0..3).filter(|i| o >> (2 - i) & 1 == 1).map(|i| c[i]).sum()
            });
            let was = metric;
            let mut upper = 0u64;   // the states whose better way in was from the upper half
            for (to, m) in metric.iter_mut().enumerate() {
                let (a, b) = (to >> 1, to >> 1 | 32);
                let (ma, mb) = (was[a] + gain[output(&RATE_1_3, a, to & 1)], was[b] + gain[output(&RATE_1_3, b, to & 1)]);
                *m = ma.max(mb);
                upper |= ((mb > ma) as u64) << to;
            }
            from.push(upper);
        }
        // six zeros bring the encoder back to state 0
        let mut state = 0;
        let mut info = vec![0u8; from.len()];
        for (bit, upper) in info.iter_mut().zip(&from).rev() {
            *bit = (state & 1) as u8;
            state = state >> 1 | ((upper >> state & 1) as usize) << 5;
        }
        let whole = pack(&info[..8 * (self.length as usize + 2)]);
        let (body, sum) = whole.split_at(self.length as usize);
        let ok = crc(body, 0x755B, 16, 0xFFFF).to_be_bytes() == *sum;
        (whiten(body.iter().map(|b| b.rotate_left(4)), |b| b), ok)
    }

    // The bits on air after the headers
    pub fn encode_payload(&self, payload: &[u8]) -> Vec<u8> {
        let mut whole = whiten(payload.iter().copied(), |b| b.rotate_left(4));
        whole.extend(crc(&whole, 0x755B, 16, 0xFFFF).to_be_bytes());
        let mut info = bits(&whole);
        info.extend([0; 6]);
        let mut state = 0;
        let mut coded = Vec::with_capacity(3 * info.len());
        for bit in info {
            let out = output(&RATE_1_3, state, bit as usize);
            coded.extend([(out >> 2) as u8, (out >> 1 & 1) as u8, (out & 1) as u8]);
            state = (state << 1 | bit as usize) & 63;
        }
        let order = self.order();
        order.chunks(BLOCK_BITS - 2).flat_map(|b| [0, 0].into_iter().chain(b.iter().map(|at| coded[*at]))).collect()
    }
}

fn whiten(bytes: impl Iterator<Item = u8>, then: impl Fn(u8) -> u8) -> Vec<u8> {
    let mut lfsr = 0xFFu8;
    bytes
        .map(|b| {
            let out = then(b ^ lfsr);
            lfsr = lfsr << 1 | ((lfsr >> 7 ^ lfsr >> 5 ^ lfsr >> 4 ^ lfsr >> 3) & 1);
            out
        })
        .collect()
}

pub fn bits(bytes: &[u8]) -> Vec<u8> {
    bytes.iter().flat_map(|b| (0..8).rev().map(move |i| b >> i & 1)).collect()
}

fn pack(bits: &[u8]) -> Vec<u8> {
    bits.chunks(8).map(|b| b.iter().fold(0, |v, bit| v << 1 | bit)).collect()
}
