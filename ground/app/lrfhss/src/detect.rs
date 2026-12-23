// Finds the sync word in every 244 Hz bin at every half symbol. A symbol is one turn of an MSK tone, 122 Hz
// above or below the carrier, so its two tones are adjacent bins of an FFT twice a symbol long. Each symbol
// times the conjugate of the one before leaves only the carrier's turn over a symbol, the same all along the
// 32 bits, so their sum needs no phase and hardly any frequency search. What passes is summed coherently.
use rustfft::{num_complex::Complex32, Fft, FftPlanner};
use std::f32::consts::PI;
use std::sync::Arc;

const TILE: usize = 128;       // bins, 31 kHz: the noise is measured, and candidates rationed, in each
const STEPS: usize = 64;       // half symbols looked through at a time, 66 ms
const SPAN: usize = 62;        // half symbols from the sync word's first bit to its last
const ROWS: usize = STEPS + SPAN;
const PER_TILE: usize = 4;     // candidates one tile gives in one look

// Rounding to whole steps leaves a twelfth of one squared in I and in Q. A dongle that sends one value
// over and over has less, and every bin of it would pass for a sync word
const ROUNDING: f32 = 1.0 / 6.0;
const FIRST: f32 = 8.0;        // over the noise's mean, for the sum of products
const SECOND: f32 = 17.0;      // and for the coherent sum
// The coherent sum over the power that is there, 32 for a carrier with no noise. Where other boards lift
// that power the two above let random bits through by the hundred; at 0 dB a header still gives 16
const LINED_UP: f32 = 11.0;

#[derive(Debug, Clone, Copy)]
pub struct Candidate {
    pub at: i64,       // sample its sync word starts at, to a quarter of a symbol
    pub hz: f64,       // carrier, from the tuned frequency
    pub score: f32,
    pub noise: f32,    // power of a sample
}

type Row = [f32; TILE + 1];

struct Tile {
    re: Vec<Row>,
    im: Vec<Row>,
    power: Vec<Row>,
    // products of each row with the one a symbol on, by which tones the two bits are
    same: Vec<[Row; 2]>,
    up: Vec<[Row; 2]>,
    down: Vec<[Row; 2]>,
}

pub struct Detector {
    symbol: usize,       // samples
    bin_hz: f64,
    first_bin: i32,
    window: Vec<f32>,
    fft: Arc<dyn Fft<f32>>,
    line: Vec<Complex32>,
    scratch: Vec<Complex32>,
    tiles: Vec<Tile>,
    filled: usize,       // rows of the tiles
    sync: [bool; 32],
    next: i64,           // sample the next row's symbol starts at
}

impl Detector {
    // Carriers from low to high, in Hz from the tuned frequency
    pub fn new(symbol: usize, sync: [u8; 4], low: f64, high: f64) -> Detector {
        let size = 2 * symbol;
        let bin_hz = crate::code::SYMBOL_HZ / 2.0;
        let edge = (symbol - 4) as i32;
        let first_bin = ((low / bin_hz - 0.5) as i32).max(-edge);
        let last_bin = (high / bin_hz - 0.5) as i32;
        // the last tile runs past `high`, unless that is past what is sampled
        let tiles = ((last_bin - first_bin) as usize).div_ceil(TILE).min((edge - first_bin) as usize / TILE);
        let fft = FftPlanner::new().plan_fft_forward(size);
        // a symbol with half-symbol ramps into its neighbours: no wider a filter than the symbol alone,
        // and a strong board's skirts fall away much faster
        let ramp = symbol / 2;
        let window: Vec<f32> = (0..symbol + ramp)
            .map(|i| {
                let from_end = i.min(symbol + ramp - 1 - i) as f32 + 0.5;
                if from_end < ramp as f32 { 0.5 - 0.5 * (PI * from_end / ramp as f32).cos() } else { 1.0 }
            })
            .collect();
        let norm = window.iter().map(|w| w * w).sum::<f32>().sqrt().recip();
        let empty = || Tile {
            re: vec![[0.0; TILE + 1]; ROWS],
            im: vec![[0.0; TILE + 1]; ROWS],
            power: vec![[0.0; TILE + 1]; ROWS],
            same: vec![[[0.0; TILE + 1]; 2]; ROWS],
            up: vec![[[0.0; TILE + 1]; 2]; ROWS],
            down: vec![[[0.0; TILE + 1]; 2]; ROWS],
        };
        Detector {
            symbol,
            bin_hz,
            first_bin,
            window: window.into_iter().map(|w| w * norm).collect(),
            scratch: vec![Complex32::default(); fft.get_inplace_scratch_len()],
            fft,
            line: vec![Complex32::default(); size],
            tiles: (0..tiles).map(|_| empty()).collect(),
            filled: 0,
            sync: std::array::from_fn(|i| sync[i / 8] >> (7 - i % 8) & 1 == 1),
            next: symbol as i64 / 2,
        }
    }

    // The samples the next row wants: from this one on, this many
    pub fn wants(&self) -> (i64, usize) {
        (self.next - self.symbol as i64 / 4, self.window.len())
    }

    // iq is what wants() said, as raw u8 pairs
    pub fn row(&mut self, iq: &[u8], found: &mut Vec<Candidate>) {
        self.line.fill(Complex32::default());
        // the symbol's first sample at index 0, so the phase of every bin is that of the symbol's start
        let (before, rest) = iq.split_at(self.symbol / 2);
        let (ramp, flat) = self.window.split_at(self.symbol / 4);
        let head = self.line.len() - ramp.len();
        for (part, window, at) in [(before, ramp, head), (rest, flat, 0)] {
            for ((s, iq), w) in self.line[at..].iter_mut().zip(part.chunks_exact(2)).zip(window) {
                *s = Complex32::new((iq[0] as f32 - 127.5) * w, (iq[1] as f32 - 127.5) * w);
            }
        }
        self.fft.process_with_scratch(&mut self.line, &mut self.scratch);
        let size = self.line.len() as i32;
        for (t, tile) in self.tiles.iter_mut().enumerate() {
            let first = self.first_bin + (t * TILE) as i32;
            let (re, im, power) = (&mut tile.re[self.filled], &mut tile.im[self.filled], &mut tile.power[self.filled]);
            for k in 0..=TILE {
                let x = self.line[(first + k as i32).rem_euclid(size) as usize];
                re[k] = x.re;
                im[k] = x.im;
                power[k] = x.norm_sqr();
            }
            if self.filled >= 2 {
                tile.multiply(self.filled - 2);
            }
        }
        self.filled += 1;
        self.next += self.symbol as i64 / 2;
        if self.filled == ROWS {
            let start = self.next - (ROWS * self.symbol / 2) as i64;
            for (t, tile) in self.tiles.iter_mut().enumerate() {
                let first = self.first_bin + (t * TILE) as i32;
                let (noise, kept) = tile.look(&self.sync, first);
                for (row, bin, off, score) in kept {
                    found.push(Candidate {
                        at: start + (row * self.symbol / 2) as i64,
                        hz: ((first + bin as i32) as f64 + 0.5 + off as f64) * self.bin_hz,
                        score,
                        noise,
                    });
                }
                tile.keep_the_last_rows();
            }
            self.filled = SPAN;
        }
    }
}

impl Tile {
    fn multiply(&mut self, r: usize) {
        let (a_re, a_im, b_re, b_im) = (&self.re[r], &self.im[r], &self.re[r + 2], &self.im[r + 2]);
        for (out, a, b) in [(&mut self.same[r], 0, 0), (&mut self.up[r], 0, 1), (&mut self.down[r], 1, 0)] {
            let [re, im] = out;
            for k in 0..TILE + 1 - a.max(b) {
                re[k] = b_re[k + b] * a_re[k + a] + b_im[k + b] * a_im[k + a];
                im[k] = b_im[k + b] * a_re[k + a] - b_re[k + b] * a_im[k + a];
            }
        }
    }

    fn keep_the_last_rows(&mut self) {
        for rows in [&mut self.re, &mut self.im, &mut self.power] {
            rows.copy_within(STEPS.., 0);
        }
        for rows in [&mut self.same, &mut self.up, &mut self.down] {
            rows.copy_within(STEPS.., 0);
        }
    }

    // The noise, and what was found: row, bin, how far off the bin in bins, and score
    fn look(&self, sync: &[bool; 32], first: i32) -> (f32, Vec<(usize, usize, f32, f32)>) {
        let mut quiet: Vec<f32> = self.power[SPAN..].iter().step_by(4).flat_map(|r| &r[..TILE]).copied().collect();
        let mid = quiet.len() / 2;
        let median = *quiet.select_nth_unstable_by(mid, f32::total_cmp).1;
        let noise = (median / std::f32::consts::LN_2).max(ROUNDING);
        let mut kept: Vec<(usize, usize, f32, f32)> = Vec::new();
        let floor = FIRST * 31.0 * noise * noise;
        for row in 0..STEPS {
            let (mut re, mut im) = ([0f32; TILE], [0f32; TILE]);
            for (i, pair) in sync.windows(2).enumerate() {
                let r = row + 2 * i;
                let (rows, at) = match (pair[0], pair[1]) {
                    (false, false) => (&self.same[r], 0),
                    (true, true) => (&self.same[r], 1),
                    (false, true) => (&self.up[r], 0),
                    (true, false) => (&self.down[r], 0),
                };
                // a 1 turns the phase a quarter on and a 0 a quarter back, which between them is a sign
                for (sum, part) in [(&mut re, &rows[0]), (&mut im, &rows[1])] {
                    let part = &part[at..at + TILE];
                    if pair[0] {
                        sum.iter_mut().zip(part).for_each(|(s, p)| *s += p);
                    } else {
                        sum.iter_mut().zip(part).for_each(|(s, p)| *s -= p);
                    }
                }
            }
            let square: [f32; TILE] = std::array::from_fn(|k| re[k] * re[k] + im[k] * im[k]);
            for bin in 0..TILE {
                if square[bin] < floor {
                    continue;
                }
                let energy: f32 = sync.iter().enumerate().map(|(i, bit)| self.power[row + 2 * i][bin + *bit as usize]).sum();
                let signal = (1.0 - 32.0 * noise / energy).max(0.0);
                if square[bin] < (0.3 * signal * signal).max(0.1) * energy * energy {
                    continue;
                }
                let turn = Complex32::new(im[bin], -re[bin]).arg();
                let Some((turn, score)) = self.coherent(sync, row, bin, turn, noise, energy, signal) else { continue };
                // the phase a carrier in the middle of the two bins would turn, a half turn a bin
                let whole = PI * ((first + bin as i32) as f32 + 0.5);
                let off = ((turn - whole + PI).rem_euclid(2.0 * PI) - PI) / PI;
                match kept.iter_mut().find(|k| k.0.abs_diff(row) <= 2 && k.1.abs_diff(bin) <= 2) {
                    Some(k) if k.3 < score => *k = (row, bin, off, score),
                    Some(_) => {}
                    None => kept.push((row, bin, off, score)),
                }
            }
        }
        kept.sort_by(|a, b| b.3.total_cmp(&a.3));
        kept.truncate(PER_TILE);
        (noise, kept)
    }

    // turn is the carrier's phase over one symbol as the products have it
    fn coherent(&self, sync: &[bool; 32], row: usize, bin: usize, turn: f32, noise: f32, energy: f32, signal: f32) -> Option<(f32, f32)> {
        let mut quarter = 0i32;
        let symbols: [Complex32; 32] = std::array::from_fn(|i| {
            let (r, k) = (row + 2 * i, bin + sync[i] as usize);
            let x = Complex32::new(self.re[r][k], self.im[r][k]);
            let x = match quarter & 3 {
                0 => x,
                1 => Complex32::new(x.im, -x.re),
                2 => -x,
                _ => Complex32::new(-x.im, x.re),
            };
            quarter += if sync[i] { 1 } else { -1 };
            x
        });
        let sum_at = |t: f32| {
            let (back, mut at, mut sum) = (Complex32::cis(-t), Complex32::new(1.0, 0.0), Complex32::default());
            for s in &symbols {
                sum += s * at;
                at *= back;
            }
            (t, sum.norm_sqr())
        };
        let best_of = |a: (f32, f32), b: (f32, f32)| if b.1 > a.1 { b } else { a };
        // random bits of a strong signal are far over the noise too, but don't add up
        let least = (SECOND * 32.0 * noise).max((19.0 * signal).max(LINED_UP) * energy);
        // a coarse step misses the peak by a third of its height at most
        let coarse = [-0.28, -0.14, 0.0, 0.14, 0.28].map(|d| sum_at(turn + d)).into_iter().reduce(best_of)?;
        if coarse.1 < 0.5 * least {
            return None;
        }
        let (turn, best) = [-0.07, 0.07].map(|d| sum_at(coarse.0 + d)).into_iter().fold(coarse, best_of);
        (best >= least).then_some((turn, best / (32.0 * noise)))
    }
}
