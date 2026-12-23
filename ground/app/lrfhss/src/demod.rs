// One hop's samples, cut out of the band and turned into soft bits
use crate::code::SYMBOL_HZ;
use rustfft::num_complex::{Complex32, Complex64};
use std::f64::consts::PI;

pub const PER_SYMBOL: usize = 8;    // samples a symbol once a hop is cut out
const FIRST_CUT: usize = 64;        // and after the first of the two steps down
const TAPS: usize = 192;
const PHASES: usize = 32;
const QUARTER: usize = PHASES / 4;

// The last second or so of the stream, as it came
pub struct History {
    pub first: i64,      // sample
    iq: Vec<u8>,
}

impl History {
    pub fn new() -> History {
        History { first: 0, iq: Vec::new() }
    }

    pub fn push(&mut self, iq: &[u8]) {
        self.iq.extend_from_slice(iq);
    }

    pub fn end(&self) -> i64 {
        self.first + self.iq.len() as i64 / 2
    }

    pub fn forget_before(&mut self, sample: i64) {
        let gone = (sample - self.first).max(0) as usize * 2;
        // a move of the whole buffer, so not for every small push
        if gone > self.iq.len() / 2 {
            self.iq.drain(..gone);
            self.first = sample;
        }
    }

    pub fn get(&self, from: i64, count: usize) -> Option<&[u8]> {
        let at = usize::try_from(from - self.first).ok()? * 2;
        self.iq.get(at..at + 2 * count)
    }
}

pub struct Cutter {
    symbol: usize,
    taps: [f32; TAPS],
}

impl Cutter {
    pub fn new(symbol: usize) -> Cutter {
        // 450 Hz either side, down 50 dB by 1 kHz
        let cutoff = 450.0 / (SYMBOL_HZ * FIRST_CUT as f64);
        let taps: [f64; TAPS] = std::array::from_fn(|i| {
            let x = i as f64 - (TAPS as f64 - 1.0) / 2.0;
            let window = 0.54 + 0.46 * (2.0 * PI * x / TAPS as f64).cos();
            (2.0 * PI * cutoff * x).sin() / x * window
        });
        let sum: f64 = taps.iter().sum();
        Cutter { symbol, taps: taps.map(|t| (t / sum) as f32) }
    }

    // `symbols` symbols from sample `from`, brought to 0 Hz from hz at sample `from`, which moves by
    // drift Hz a second. What the history or the sampled band does not hold comes back as zeros
    pub fn cut(&self, history: &History, from: i64, symbols: usize, hz: f64, drift: f64) -> Vec<Complex32> {
        let rate = self.symbol as f64 * SYMBOL_HZ;
        if hz.abs() > rate / 2.0 - 1000.0 {
            return vec![Complex32::default(); symbols * PER_SYMBOL];
        }
        let block = self.symbol / FIRST_CUT;
        let lead = (TAPS - FIRST_CUT / PER_SYMBOL) / 2;
        let blocks = symbols * FIRST_CUT + 2 * lead;
        // what I and Q in turn add to each half of the sum, over a block of a tone that turns back
        const ONE: f64 = 8000.0;
        let tone = |m: usize| Complex64::from_polar(ONE, -2.0 * PI * hz * m as f64 / rate);
        let to_re: Vec<i16> = (0..block).flat_map(|m| [tone(m).re as i16, -tone(m).im as i16]).collect();
        let to_im: Vec<i16> = (0..block).flat_map(|m| [tone(m).im as i16, tone(m).re as i16]).collect();
        let seconds = block as f64 / rate;
        let begin = -(lead as f64) * seconds;
        let turn = |f: f64| Complex64::cis(-2.0 * PI * f);
        let mut at = turn(hz * begin + drift * begin * begin / 2.0);
        let mut step = turn((hz + drift * (begin + seconds / 2.0)) * seconds);
        let bend = turn(drift * seconds * seconds);
        let mut coarse = Vec::with_capacity(blocks);
        for b in 0..blocks {
            let start = from + (b as i64 - lead as i64) * block as i64;
            let sum = history.get(start, block).map_or(Complex32::default(), |iq| Complex32::new(dot(iq, &to_re), dot(iq, &to_im)));
            coarse.push(sum * Complex32::new(at.re as f32, at.im as f32));
            at *= step;
            step *= bend;
        }
        let scale = 1.0 / (2.0 * ONE as f32 * block as f32);
        coarse
            .windows(TAPS)
            .step_by(FIRST_CUT / PER_SYMBOL)
            .take(symbols * PER_SYMBOL)
            .map(|w| {
                let (mut re, mut im) = ([0f32; 4], [0f32; 4]);
                for (s, t) in w.chunks_exact(4).zip(self.taps.chunks_exact(4)) {
                    for l in 0..4 {
                        re[l] += s[l].re * t[l];
                        im[l] += s[l].im * t[l];
                    }
                }
                Complex32::new(re.iter().sum::<f32>() * scale, im.iter().sum::<f32>() * scale)
            })
            .collect()
    }
}

// In whole numbers because a sum of floats is not vectorised. 2 x 127.5 is the middle of a u8
fn dot(iq: &[u8], by: &[i16]) -> f32 {
    iq.iter().zip(by).map(|(x, t)| (2 * *x as i16 - 255) as i32 * *t as i32).sum::<i32>() as f32
}

// Each symbol against its two tones, with the phase it starts at as the answer's: [for a 0, for a 1]
pub fn tones(samples: &[Complex32]) -> Vec<[Complex32; 2]> {
    let turns: [Complex32; PER_SYMBOL] = std::array::from_fn(|m| {
        Complex32::cis((PI / 2.0 * (m as f64 + 0.5) / PER_SYMBOL as f64) as f32) / PER_SYMBOL as f32
    });
    samples
        .chunks_exact(PER_SYMBOL)
        .map(|s| {
            let (mut low, mut high) = (Complex32::default(), Complex32::default());
            for (x, t) in s.iter().zip(&turns) {
                low += x * t;
                high += x * t.conj();
            }
            [low, high]
        })
        .collect()
}

// Known bits taken off: what is left turns only with the carrier's error
pub fn strip(tones: &[[Complex32; 2]], bits: &[u8]) -> Vec<Complex32> {
    let mut quarter = 0usize;
    tones
        .iter()
        .zip(bits)
        .map(|(t, bit)| {
            let x = t[*bit as usize];
            let x = match quarter % 4 {
                0 => x,
                1 => Complex32::new(x.im, -x.re),
                2 => -x,
                _ => Complex32::new(-x.im, x.re),
            };
            quarter += if *bit == 1 { 1 } else { 3 };
            x
        })
        .collect()
}

// |sum of x turned back by hz and drift|, squared, the middle of x being where hz holds
pub fn line_up(x: &[Complex32], symbols_each: f64, hz: f64, drift: f64) -> f32 {
    let seconds = symbols_each / SYMBOL_HZ;
    let begin = -(x.len() as f64 - 1.0) / 2.0 * seconds;
    let turn = |f: f64| {
        let c = Complex64::cis(-2.0 * PI * f);
        Complex32::new(c.re as f32, c.im as f32)
    };
    let mut at = turn(hz * begin + drift * begin * begin / 2.0);
    let mut step = turn((hz + drift * (begin + seconds / 2.0)) * seconds);
    let bend = turn(drift * seconds * seconds);
    let mut sum = Complex32::default();
    for x in x {
        sum += x * at;
        at *= step;
        step *= bend;
    }
    sum.norm_sqr()
}

pub struct Soft {
    pub llr: Vec<f32>,
    pub off_hz: f64,        // the carrier's error over the hop, by its own phase
    pub sure: f32,          // 0 to 1, how well that phase holds together
}

// Forward and backward over the phase a symbol can start at, in 32 steps: a bit turns it a quarter one way
// or the other, and noise and a little frequency error a step more or less. The hop's own phase is never
// asked for. known is each bit's log-likelihood before any of this, noise the power beside `level` in a symbol
pub fn soft_bits(tones: &[[Complex32; 2]], known: &[f32], level: f32, noise: &[f32]) -> Soft {
    const SLIP: f32 = 0.12;
    const SURE: f32 = 30.0;     // the most one symbol may say, so a strong signal's phase may sit between steps
    let n = tones.len();
    let circle: [Complex32; PHASES] = std::array::from_fn(|p| Complex32::cis((2.0 * PI * p as f64 / PHASES as f64) as f32));
    let likely: Vec<[[f32; PHASES]; 2]> = (0..n)
        .map(|i| {
            let scale = (2.0 * level / noise[i]).min(SURE / level);
            let mut g = [[0f32; PHASES]; 2];
            let mut top = f32::NEG_INFINITY;
            for bit in 0..2 {
                let x = tones[i][bit] * scale;
                let prior = known[i] * (bit as f32 - 0.5);
                for (p, c) in circle.iter().enumerate() {
                    g[bit][p] = x.re * c.re + x.im * c.im + prior;
                    top = top.max(g[bit][p]);
                }
            }
            g.map(|row| row.map(|v| (v - top).exp()))
        })
        .collect();
    let spread = |v: &[f32; PHASES]| -> [f32; PHASES] {
        std::array::from_fn(|p| (1.0 - 2.0 * SLIP) * v[p] + SLIP * (v[(p + 1) % PHASES] + v[(p + PHASES - 1) % PHASES]))
    };
    // a hop that isn't there with a burst on it can leave no phase likely at all, and 0 / 0 spoils the packet
    let scaled = |v: [f32; PHASES]| {
        let mut v = v.map(|x| x + 1e-20);
        let sum: f32 = v.iter().sum();
        v.iter_mut().for_each(|x| *x /= sum);
        v
    };
    let mut ahead = vec![[1.0 / PHASES as f32; PHASES]; n + 1];
    for i in 0..n {
        let was = &ahead[i];
        let next = std::array::from_fn(|p| {
            let (from0, from1) = ((p + QUARTER) % PHASES, (p + PHASES - QUARTER) % PHASES);
            was[from0] * likely[i][0][from0] + was[from1] * likely[i][1][from1]
        });
        ahead[i + 1] = scaled(spread(&next));
    }
    let mut behind = [1.0 / PHASES as f32; PHASES];
    let mut llr = vec![0f32; n];
    let mut carrier = vec![Complex32::default(); n];
    for i in (0..n).rev() {
        let after = spread(&behind);
        let mut total = [1e-30f32; 2];
        let mut here = [0f32; PHASES];
        for p in 0..PHASES {
            let ways = [likely[i][0][p] * after[(p + PHASES - QUARTER) % PHASES], likely[i][1][p] * after[(p + QUARTER) % PHASES]];
            here[p] = ways[0] + ways[1];
            total[0] += ahead[i][p] * ways[0];
            total[1] += ahead[i][p] * ways[1];
            // four times the phase is the carrier's alone, whatever the bits were
            carrier[i] += circle[4 * p % PHASES] * (ahead[i][p] * here[p]);
        }
        carrier[i] /= total[0] + total[1];
        llr[i] = (total[1] / total[0]).ln() - known[i];
        behind = scaled(here);
    }
    let (off, best) = (-20..=20)
        .map(|hz| (hz as f64, line_up(&carrier, 1.0, 4.0 * hz as f64, 0.0)))
        .max_by(|a, b| a.1.total_cmp(&b.1))
        .unwrap();
    let side = |d: f64| line_up(&carrier, 1.0, 4.0 * (off + d), 0.0);
    Soft { llr, off_hz: off + peak(side(-1.0), best, side(1.0)), sure: best.sqrt() / n as f32 }
}

// Where between three evenly spaced points a parabola through them tops out, in steps from the middle one
pub fn peak(before: f32, middle: f32, after: f32) -> f64 {
    let bend = before - 2.0 * middle + after;
    if bend < 0.0 { (0.5 * (before - after) / bend).clamp(-0.5, 0.5) as f64 } else { 0.0 }
}
