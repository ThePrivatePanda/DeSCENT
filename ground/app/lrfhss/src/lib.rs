// An LR-FHSS receiver for what a ChipSat sends: both of its presets, any number of boards at once, from the
// u8 IQ of an RTL-SDR at any multiple of 250 kS/s.
//
// detect.rs finds sync words, demod.rs cuts a hop out of the band and turns it into soft bits, code.rs is
// the bit layer. Here a sync word becomes a header, a header a packet to follow from hop to hop, and a
// packet its payload.
//
// Mark Lohatepanont's LR-FHSS Fleet Receiver (MIT) is what the "lead" preset is checked against; none of
// its code is here.
mod code;
mod demod;
mod detect;
#[cfg(test)]
mod tests;

pub use code::{Coding, Header};
use code::{BLOCK_BITS, HEADER_BITS, SYMBOL_HZ, SYNC_AT};
use demod::{Cutter, History, PER_SYMBOL};
use detect::{Candidate, Detector};
use rustfft::num_complex::Complex32;

pub const SYNC: [u8; 4] = [0x12, 0xAD, 0x10, 0x1B];

const KEPT: i64 = 500;              // symbols of the stream behind the detector: three headers and the wait for one
const LONGEST: i64 = 6_600;         // symbols of the longest payload there is, 255 bytes at 1/3: a twin may still be on it
const CARRIER_ERROR_HZ: f64 = 6_000.0;
const CERTAIN: f32 = 20.0;

pub struct Config {
    pub rate: u32,           // samples a second
    pub carrier_hz: f64,     // the ChipSats' carrier, from the frequency the receiver is tuned to
    pub sync: [u8; 4],
    pub any_format: bool,    // every header the standard has, not only the ChipSats' two
}

#[derive(Debug, Clone, PartialEq)]
pub struct Packet {
    pub at: i64,             // sample its payload starts at
    pub header: Header,
    pub payload: Vec<u8>,
    pub crc_ok: bool,
    pub snr_db: f32,         // in a symbol's 488 Hz, over the noise around it
    pub off_hz: f64,         // from where the hop plan has it, a board's own offset included
    pub lost: usize,         // payload hops that brought nothing: hit by another board, or never sent
}

// A packet whose header has been read
#[derive(Clone)]
struct Track {
    found: Candidate,        // the sync word its header was read around
    header: Header,
    hops: Vec<f64>,
    payload_at: i64,         // sample
    // the carrier off its plan, Hz, at a sample, and its drift in Hz a second, with their variances
    off: f64,
    drift: f64,
    when: i64,
    spread: [f64; 3],        // off, both, drift
    level: f32,
    noise: f32,
    around: f32,             // the noise in the band about it, where `noise` holds the filter's own error too
    fitted: bool,
    llr: Vec<f32>,
    unsure: Vec<bool>,       // for each hop, whether its carrier could not be made out
    done: Option<bool>,      // whether its CRC passed
}

pub struct Receiver {
    carrier_hz: f64,
    sync: [u8; 4],
    any_format: bool,
    symbol: i64,
    history: History,
    detector: Detector,
    cutter: Cutter,
    waiting: Vec<Candidate>,
    tracks: Vec<Track>,
}

impl Receiver {
    // Err for a rate that does not divide a symbol evenly
    pub fn new(c: Config) -> Result<Receiver, String> {
        let symbol = c.rate as f64 / SYMBOL_HZ;
        if symbol.fract() != 0.0 || symbol as usize % 512 != 0 {
            return Err(format!("LR-FHSS needs a multiple of 250000 samples a second, not {}", c.rate));
        }
        let symbol = symbol as usize;
        let half = 793_000.0;    // the wider preset's outermost hop, its device offset and the carrier error
        Ok(Receiver {
            carrier_hz: c.carrier_hz,
            sync: c.sync,
            any_format: c.any_format,
            symbol: symbol as i64,
            history: History::new(),
            detector: Detector::new(symbol, c.sync, c.carrier_hz - half, c.carrier_hz + half),
            cutter: Cutter::new(symbol),
            waiting: Vec::new(),
            tracks: Vec::new(),
        })
    }

    // u8 I and Q in pairs, in pieces of any size
    pub fn push(&mut self, iq: &[u8]) -> Vec<Packet> {
        self.history.push(iq);
        let mut found = Vec::new();
        loop {
            let (from, count) = self.detector.wants();
            let Some(iq) = self.history.get(from, count) else { break };
            self.detector.row(iq, &mut found);
        }
        for c in found {
            let near = |w: &&mut Candidate| (w.at - c.at).abs() <= self.symbol && (w.hz - c.hz).abs() < SYMBOL_HZ;
            match self.waiting.iter_mut().find(near) {
                Some(w) if w.score < c.score => *w = c,
                Some(_) => {}
                None => self.waiting.push(c),
            }
        }
        let end = self.history.end();
        let ready = |c: &Candidate| c.at + (HEADER_BITS - SYNC_AT + 3) as i64 * self.symbol <= end;
        let (mut now, later): (Vec<Candidate>, Vec<Candidate>) = self.waiting.iter().partition(|c| ready(c));
        self.waiting = later;
        now.sort_by_key(|c| c.at);
        for c in now {
            if !self.tracks.iter().any(|t| t.explains(&c, self.symbol, self.carrier_hz)) {
                self.tracks.extend(self.read_header(&c));
            }
        }
        let out = self.follow(end);
        self.history.forget_before(self.detector.wants().0 - KEPT * self.symbol);
        out
    }

    fn read_header(&self, c: &Candidate) -> Option<Track> {
        let eighth = self.symbol / PER_SYMBOL as i64;
        let from = c.at - (SYNC_AT + 1) as i64 * self.symbol;
        let samples = self.cutter.cut(&self.history, from, HEADER_BITS + 2, c.hz, 0.0);
        let sync_bits = code::bits(&self.sync);
        let (late, off, sum) = (-3..=3)
            .flat_map(|late: i64| {
                let start = (SYNC_AT as i64 + 1) * PER_SYMBOL as i64 + late;
                let bare = demod::strip(&demod::tones(&samples[start as usize..][..32 * PER_SYMBOL]), &sync_bits);
                (-4..=4).map(move |step| (late, 4.0 * step as f64, demod::line_up(&bare, 1.0, 4.0 * step as f64, 0.0)))
            })
            .max_by(|a, b| a.2.total_cmp(&b.2))?;
        let turned: Vec<Complex32> = samples[(PER_SYMBOL as i64 + late) as usize..][..HEADER_BITS * PER_SYMBOL]
            .iter()
            .enumerate()
            .map(|(k, s)| s * Complex32::cis((-2.0 * std::f64::consts::PI * off * k as f64 / (SYMBOL_HZ * PER_SYMBOL as f64)) as f32))
            .collect();
        let tones = demod::tones(&turned);
        let sync_power: f32 = demod::strip(&tones[SYNC_AT..SYNC_AT + 32], &sync_bits).iter().map(|x| x.norm_sqr()).sum::<f32>() / 32.0;
        let level = sum.sqrt() / 32.0;
        let noise = (sync_power - level * level).max(1e-3 * sync_power);
        let known: Vec<f32> = (0..HEADER_BITS)
            .map(|i| match i {
                0 | 1 => -CERTAIN,
                _ => sync_bits.get(i.wrapping_sub(SYNC_AT)).map_or(0.0, |b| if *b == 1 { CERTAIN } else { -CERTAIN }),
            })
            .collect();
        let header = Header::decode(&demod::soft_bits(&tones, &known, level, &[noise; HEADER_BITS]).llr)?;
        let hops = header.hops()?;
        let hz = c.hz + off;
        let off = hz - self.carrier_hz - hops[3 - header.left as usize];
        // the narrow preset's boards share one plan; the wide one's sit anywhere in a grid step of it
        let room = CARRIER_ERROR_HZ + if header.narrow { 0.0 } else { header.grid_hz() / 2.0 };
        let ours = (header.coding.0, header.narrow, header.bandwidth) == (3, false, 8);
        let leads = (header.coding.0, header.narrow, header.bandwidth) == (1, true, 6);
        if off.abs() > room || !self.any_format && (header.left > 2 || !(ours || leads)) {
            return None;
        }
        Some(Track {
            found: *c,
            payload_at: from + self.symbol + late * eighth + (header.left as i64 + 1) * HEADER_BITS as i64 * self.symbol,
            header,
            hops,
            off,
            drift: 0.0,
            when: from + (HEADER_BITS as i64 / 2 + 1) * self.symbol,
            spread: [0.0; 3],
            level,
            noise,
            around: c.noise / self.symbol as f32,
            fitted: false,
            llr: Vec::new(),
            unsure: Vec::new(),
            done: None,
        })
    }

    fn follow(&mut self, end: i64) -> Vec<Packet> {
        let mut out = Vec::new();
        for i in 0..self.tracks.len() {
            let t = &mut self.tracks[i];
            if t.done.is_some() {
                continue;
            }
            if !t.fitted {
                if t.payload_at + 3 * self.symbol > end {
                    continue;
                }
                t.fit(&self.history, &self.cutter, self.symbol, self.carrier_hz, self.sync);
            }
            while t.llr.len() < t.header.payload_bits() {
                let count = (t.header.payload_bits() - t.llr.len()).min(BLOCK_BITS);
                if t.payload_at + (t.llr.len() + count + 3) as i64 * self.symbol > end {
                    break;
                }
                t.hop(&self.history, &self.cutter, self.symbol, self.carrier_hz);
            }
            if t.llr.len() < t.header.payload_bits() {
                continue;
            }
            let (payload, crc_ok) = t.header.decode_payload(&t.llr);
            t.done = Some(crc_ok);
            let t = &self.tracks[i];
            // a header misread makes a second track of the same packet. Of the two one is sent: a good one at
            // once, a bad one when no other is left that could still be good
            let twin = |o: &Track| {
                o.explains(&t.found, self.symbol, self.carrier_hz) || t.explains(&o.found, self.symbol, self.carrier_hz)
            };
            let held = |o: &Track| o.done == Some(true) || !crc_ok && o.done.is_none();
            if self.tracks.iter().enumerate().any(|(k, o)| k != i && held(o) && twin(o)) {
                continue;
            }
            out.push(Packet {
                at: t.payload_at,
                header: t.header,
                lost: t.lost(crc_ok.then_some(&payload)),
                payload,
                crc_ok,
                snr_db: 10.0 * (t.level * t.level / t.around).log10(),
                off_hz: t.off,
            });
        }
        self.tracks.retain(|t| t.done.is_none() || t.payload_at + LONGEST * self.symbol > end);
        out
    }
}

impl Track {
    // Whether c is the sync word of one of this packet's headers
    fn explains(&self, c: &Candidate, symbol: i64, carrier_hz: f64) -> bool {
        (0..3).any(|left| {
            let at = self.payload_at - ((left + 1) * HEADER_BITS - SYNC_AT) as i64 * symbol;
            (at - c.at).abs() <= symbol && (c.hz - carrier_hz - self.hops[3 - left] - self.off).abs() < SYMBOL_HZ
        })
    }

    // The three headers' bits are all known now: the frequency, its drift, the timing and the level from
    // every one of them that came through
    fn fit(&mut self, history: &History, cutter: &Cutter, symbol: i64, carrier_hz: f64, sync: [u8; 4]) {
        const GROUP: usize = 6;
        self.fitted = true;
        let rate = symbol as f64 * SYMBOL_HZ;
        let headers: Vec<(f64, Vec<Complex32>, Vec<u8>)> = (0..3u8)
            .map(|left| {
                let from = self.payload_at - (left as i64 + 1) * HEADER_BITS as i64 * symbol;
                let hz = carrier_hz + self.hops[3 - left as usize] + self.off;
                let samples = cutter.cut(history, from - symbol, HEADER_BITS + 2, hz, 0.0);
                let middle = from + HEADER_BITS as i64 / 2 * symbol;
                ((middle - self.when) as f64 / rate, samples, Header { left, ..self.header }.encode(sync).to_vec())
            })
            .collect();
        let bare = |late: i64| -> Vec<(f64, Vec<Complex32>, f32)> {
            headers
                .iter()
                .map(|(t, samples, bits)| {
                    let at = (PER_SYMBOL as i64 + late) as usize;
                    let x = demod::strip(&demod::tones(&samples[at..][..HEADER_BITS * PER_SYMBOL]), bits);
                    let power = x.iter().map(|x| x.norm_sqr()).sum::<f32>() / HEADER_BITS as f32;
                    (*t, x.chunks(GROUP).map(|g| g.iter().sum()).collect(), power.max(f32::MIN_POSITIVE))
                })
                .collect()
        };
        // each header's share is over its own power, so one hit by another board counts for little
        let fits = |bare: &[(f64, Vec<Complex32>, f32)], off: f64, drift: f64| -> f32 {
            bare.iter().map(|(t, x, power)| demod::line_up(x, GROUP as f64, off + drift * t, drift) / power).sum()
        };
        let on_time = bare(0);
        let search = |offs: (f64, f64), drifts: (f64, f64)| {
            (-7..=7)
                .flat_map(|o| (-10..=10).map(move |d| (offs.0 + offs.1 * o as f64, drifts.0 + drifts.1 * d as f64)))
                .map(|(o, d)| (o, d, fits(&on_time, o, d)))
                .max_by(|a, b| a.2.total_cmp(&b.2))
                .unwrap()
        };
        let (off, drift, _) = search((0.0, 1.5), (0.0, 12.0));
        let (off, drift, best) = search((off, 0.25), (drift, 1.5));
        let late = demod::peak(fits(&bare(-1), off, drift), best, fits(&bare(1), off, drift));
        self.payload_at += (late * (symbol / PER_SYMBOL as i64) as f64).round() as i64;
        self.off += off;
        self.drift = drift;
        self.spread = [0.5, 0.0, 9.0];
        let measured = on_time.iter().map(|(t, x, power)| {
            let level = demod::line_up(x, GROUP as f64, off + drift * t, drift) / (HEADER_BITS * HEADER_BITS) as f32;
            (level.sqrt(), (power - level).max(1e-4 * power))
        });
        (self.level, self.noise) = measured.max_by(|a, b| (a.0 * a.0 / a.1).total_cmp(&(b.0 * b.0 / b.1))).unwrap();
    }

    // The next hop's soft bits. The radio changes frequency a symbol into each block, so a hop runs from a
    // block's second zero to the next one's first
    fn hop(&mut self, history: &History, cutter: &Cutter, symbol: i64, carrier_hz: f64) {
        if self.llr.is_empty() {
            self.llr.push(0.0);
        }
        let first = self.llr.len();
        let bits = (self.header.payload_bits() - first).min(BLOCK_BITS);
        let from = self.payload_at + first as i64 * symbol;
        let seconds = |samples: i64| samples as f64 / (symbol as f64 * SYMBOL_HZ);
        let off = self.off + self.drift * seconds(from - self.when);
        let hz = carrier_hz + self.hops[4 + first / BLOCK_BITS] + off;
        let samples = cutter.cut(history, from, bits, hz, self.drift);
        let tones = demod::tones(&samples);
        // what is there beyond the board's own level, over a few symbols: the noise, or another board
        let power: Vec<f32> = samples.chunks(PER_SYMBOL).map(|s| s.iter().map(|x| x.norm_sqr()).sum::<f32>() / PER_SYMBOL as f32).collect();
        let noise: Vec<f32> = (0..bits)
            .map(|i| {
                let near = &power[i.saturating_sub(3)..(i + 4).min(bits)];
                (near.iter().sum::<f32>() / near.len() as f32 - self.level * self.level).max(self.noise)
            })
            .collect();
        let known: Vec<f32> = (first..first + bits).map(|i| if i % BLOCK_BITS < 2 { -CERTAIN } else { 0.0 }).collect();
        let mut soft = demod::soft_bits(&tones, &known, self.level, &noise);
        // noise alone reads as bits as sure as the headers were strong, so a hop that was never sent is
        // told by how little of it lines up, and says nothing. One in a fade is still above the noise
        let read: Vec<u8> = soft.llr.iter().map(|l| (*l > 0.0) as u8).collect();
        let there = demod::line_up(&demod::strip(&tones, &read), 1.0, soft.off_hz, 0.0) / (bits * bits) as f32;
        let silent = there < 0.25 * self.level * self.level && there < 1.5 * self.around;
        if silent {
            soft.llr.fill(0.0);
        }
        self.unsure.push(silent || soft.sure < 0.35);
        self.llr.extend(soft.llr);
        // the frequency and drift follow each hop as far as it can be trusted
        let middle = from + bits as i64 / 2 * symbol;
        let step = seconds(middle - self.when);
        let [a, b, c] = self.spread;
        self.off += self.drift * step;
        self.when = middle;
        self.spread = [a + 2.0 * step * b + step * step * c + 0.02, b + step * c, c + 0.5];
        if !silent && soft.sure > 0.5 && bits > BLOCK_BITS / 2 {
            let [a, b, c] = self.spread;
            let gain = 1.0 / (a + 1.0);
            self.off += a * gain * soft.off_hz;
            self.drift += b * gain * soft.off_hz;
            self.spread = [a - a * a * gain, b - a * b * gain, c - b * b * gain];
        }
    }

    // Hops with no carrier to be made out and, once the payload is known, those with too many bits wrong
    fn lost(&self, payload: Option<&Vec<u8>>) -> usize {
        let sent = payload.map(|p| self.header.encode_payload(p));
        let wrong = |hop: usize, sent: &[u8]| {
            let at = hop * BLOCK_BITS..((hop + 1) * BLOCK_BITS).min(sent.len());
            3 * self.llr[at.clone()].iter().zip(&sent[at.clone()]).filter(|(l, b)| (**l > 0.0) != (**b == 1)).count() > at.len()
        };
        (0..self.unsure.len()).filter(|hop| self.unsure[*hop] || sent.as_ref().is_some_and(|s| wrong(*hop, s))).count()
    }
}
