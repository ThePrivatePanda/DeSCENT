use super::*;
use std::f64::consts::PI;

struct Sent {
    header: Header,          // the first
    own_hz: f64,             // the board's own offset from the plan, which is in `hops`
    payload: Vec<u8>,
    frame: Vec<u8>,          // a bit each
    hops: Vec<(usize, f64)>, // symbols, Hz from the carrier
}

fn unhex(s: &str) -> Vec<u8> {
    (0..s.len()).step_by(2).map(|i| u8::from_str_radix(&s[i..i + 2], 16).unwrap()).collect()
}

fn radiolib() -> Vec<Sent> {
    let lines: Vec<&str> = include_str!("radiolib.txt").lines().skip(1).collect();
    lines
        .chunks(4)
        .map(|four| {
            // cr, headers, narrow, bandwidth, hop_id, offset, bits
            let n: Vec<i32> = four[0].split(' ').skip(1).step_by(2).map(|w| w.parse().unwrap()).collect();
            let mut frame = code::bits(&unhex(&four[2][6..]));
            frame.truncate(n[6] as usize);
            Sent {
                header: Header {
                    length: 55,
                    coding: Coding(n[0] as u8),
                    narrow: n[2] == 1,
                    bandwidth: n[3] as u8,
                    hop_id: n[4] as u16,
                    left: n[1] as u8 - 1,
                },
                own_hz: -n[5] as f64 * SYMBOL_HZ,
                payload: unhex(&four[1][8..]),
                frame,
                hops: four[3][5..]
                    .split(' ')
                    .map(|h| h.split_once(':').unwrap())
                    .map(|(n, steps)| (n.parse().unwrap(), steps.parse::<f64>().unwrap() * 32e6 / (1u64 << 25) as f64))
                    .collect(),
            }
        })
        .collect()
}

const RATE: u32 = 2_000_000;
const TUNED_HZ: f64 = 100_000.0;   // above the carrier

// Noise, and the packets put into it. Levels are in dB over the noise in 488 Hz
struct Band {
    iq: Vec<[f32; 2]>,
}

impl Band {
    fn new(seconds: f64) -> Band {
        let mut x = 0x9E3779B97F4A7C15u64;
        let mut random = move || {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            ((x >> 11) as f64 / (1u64 << 53) as f64) as f32
        };
        let iq = (0..(seconds * RATE as f64) as usize).map(|_| {
            let (r, a) = ((-2.0 * random().max(1e-9).ln()).sqrt() * 2.0, 2.0 * std::f32::consts::PI * random());
            [r * a.cos(), r * a.sin()]
        });
        Band { iq: iq.collect() }
    }

    // The first `symbols` of a packet, off_hz from where it should be and moving by drift Hz a second
    fn add(&mut self, s: &Sent, seconds: f64, db: f64, off_hz: f64, drift: f64, symbols: usize) {
        let per = RATE as usize * 256 / 125_000;
        let level = (8.0 * SYMBOL_HZ / RATE as f64).sqrt() * 10f64.powf(db / 20.0);
        let hops: Vec<f64> = s.hops.iter().flat_map(|(n, hz)| std::iter::repeat_n(*hz, *n)).collect();
        let bit = |i: i64| s.frame[i.clamp(0, s.frame.len() as i64 - 1) as usize] as f64 * 2.0 - 1.0;
        let start = (seconds * RATE as f64) as usize;
        let mut phase = 0.0f64;
        for k in 0..symbols.min(s.frame.len()) * per {
            let at = k as f64 / per as f64;
            // a Gaussian of BT 1 rounds each change of bit over about half a symbol
            let (now, into) = (at as i64, at.fract());
            let (other, away) = if into < 0.5 { (now - 1, into) } else { (now + 1, 1.0 - into) };
            let shaped = bit(now) + (bit(other) - bit(now)) * 0.5 * (1.0 - (away * 4.0).min(1.0)).powi(2);
            let hz = hops[now as usize] - TUNED_HZ + off_hz + drift * k as f64 / RATE as f64 + shaped * SYMBOL_HZ / 4.0;
            phase = (phase + 2.0 * PI * hz / RATE as f64) % (2.0 * PI);
            let [i, q] = &mut self.iq[start + k];
            *i += (level * phase.cos()) as f32;
            *q += (level * phase.sin()) as f32;
        }
    }

    fn bytes(&self) -> Vec<u8> {
        self.iq.iter().flatten().map(|x| (x + 127.5).round().clamp(0.0, 255.0) as u8).collect()
    }

    fn heard(&self, piece: usize) -> Vec<Packet> {
        let mut rx = receiver();
        self.bytes().chunks(piece).flat_map(|p| rx.push(p)).collect()
    }
}

fn receiver() -> Receiver {
    Receiver::new(Config { rate: RATE, carrier_hz: -TUNED_HZ, sync: SYNC }).unwrap()
}

#[test]
fn frames_and_hops_are_radiolibs() {
    for s in radiolib() {
        let mut frame: Vec<u8> = (0..=s.header.left).rev().flat_map(|left| Header { left, ..s.header }.encode(SYNC)).collect();
        frame.extend(s.header.encode_payload(&s.payload));
        assert_eq!(frame, s.frame);
        let plan = s.header.hops().unwrap();
        assert_eq!(plan.len(), s.hops.len() + 3 - s.header.left as usize);
        for (hz, (_, sent)) in plan[3 - s.header.left as usize..].iter().zip(&s.hops) {
            assert!((hz + s.own_hz - sent).abs() < 0.01, "{} {}", hz, sent);
        }

        let soft: Vec<f32> = s.frame.iter().map(|b| *b as f32 * 2.0 - 1.0).collect();
        for (left, bits) in (0..=s.header.left).rev().zip(soft.chunks(HEADER_BITS)) {
            assert_eq!(Header::decode(bits), Some(Header { left, ..s.header }));
        }
        let mut after = soft[(s.header.left as usize + 1) * HEADER_BITS..].to_vec();
        assert_eq!(s.header.decode_payload(&after), (s.payload.clone(), true));
        // hops that brought nothing: a twelfth of them at 5/6, a sixth at 2/3, a quarter at 1/2, half at 1/3
        let every = [12, 6, 4, 2][s.header.coding.0 as usize];
        after.chunks_mut(BLOCK_BITS).step_by(every).for_each(|hop| hop.fill(0.0));
        assert_eq!(s.header.decode_payload(&after), (s.payload, true));
    }
}

#[test]
fn a_damaged_header_is_no_header() {
    let s = &radiolib()[0];
    let mut soft: Vec<f32> = s.frame[..HEADER_BITS].iter().map(|b| *b as f32 * 2.0 - 1.0).collect();
    soft[2..6].iter_mut().for_each(|x| *x = -*x);
    assert_eq!(Header::decode(&soft), Some(s.header));
    soft[2..32].iter_mut().for_each(|x| *x = -*x);
    assert_eq!(Header::decode(&soft), None);
}

#[test]
fn one_packet_of_each_preset_with_its_carrier_off_and_moving() {
    for (s, db) in radiolib().iter().take(4).skip(1).step_by(2).zip([7.0, 5.0]) {
        let mut band = Band::new(4.3);
        band.add(s, 0.1003, db, 3100.0, -60.0, usize::MAX);
        let heard = band.heard(1 << 17);
        assert_eq!(heard.len(), 1, "{:?}", heard);
        let p = &heard[0];
        assert!(p.crc_ok && p.payload == s.payload && p.lost == 0, "{:?}", p);
        let sent = 3100.0 - 60.0 * s.frame.len() as f64 / SYMBOL_HZ;
        assert!((p.off_hz - s.own_hz - sent).abs() < 15.0, "{} for {}", p.off_hz - s.own_hz, sent);
        assert!((p.snr_db as f64 - db).abs() < 1.5, "{}", p.snr_db);
        assert_eq!(band.heard(77_778), heard);
    }
}

#[test]
fn boards_on_every_format_at_once() {
    let sent = radiolib();
    let mut band = Band::new(8.0);
    for (i, s) in sent.iter().enumerate() {
        band.add(s, 0.1 + 0.23 * i as f64, 12.0 + (i * 7 % 16) as f64, 200.0 * i as f64 - 1500.0, 0.0, usize::MAX);
    }
    let heard = band.heard(1 << 18);
    assert_eq!(heard.len(), sent.len(), "{:?}", heard);
    for s in &sent {
        let same = |p: &&Packet| p.crc_ok && p.payload == s.payload && Header { left: s.header.left, ..p.header } == s.header;
        assert!(heard.iter().any(|p| same(&p)), "not heard: {:?}", s.header);
    }
}

#[test]
fn a_packet_that_stops_after_its_headers_fails_and_noise_is_silent() {
    let s = &radiolib()[0];
    let mut band = Band::new(3.0);
    assert_eq!(band.heard(1 << 18), []);
    band.add(s, 0.1, 15.0, 0.0, 0.0, 5 * HEADER_BITS);
    let heard = band.heard(1 << 18);
    assert_eq!(heard.len(), 1);
    assert!(!heard[0].crc_ok && heard[0].header.hop_id == s.header.hop_id && heard[0].lost >= 10, "{:?}", heard[0]);
}

// One of the packet's headers misread makes a second track of it, which ends before or after the good one
// by the length it read, and stands before or after it in the list
#[test]
fn a_packet_with_a_misread_header_is_still_sent_once() {
    let s = &radiolib()[0];
    let mut band = Band::new(3.6);
    band.add(s, 0.1, 15.0, 0.0, 0.0, usize::MAX);
    let bytes = band.bytes();
    for length in [30, 90] {
        for first in [true, false] {
            let mut rx = receiver();
            let mut heard = Vec::new();
            let mut added = false;
            for piece in bytes.chunks(1 << 17) {
                heard.extend(rx.push(piece));
                if !added && !rx.tracks.is_empty() {
                    added = true;
                    let mut twin = rx.tracks[0].clone();
                    twin.header.length = length;
                    twin.hops = twin.header.hops().unwrap();
                    rx.tracks.insert(if first { 0 } else { 1 }, twin);
                }
            }
            let good: Vec<bool> = heard.iter().map(|p| p.crc_ok && p.payload == s.payload).collect();
            assert_eq!(good, [true], "a twin of {} bytes, {}: {:?}", length, if first { "first" } else { "second" }, heard);
        }
    }
}

// The recordings of real boards, too big to keep here. LRFHSS_IQ is the folder they are in:
//   LRFHSS_IQ=.../radio/iq/bench cargo test --release -p lrfhss -- --ignored
fn recording(name: &str, rate: u32, carrier_hz: f64) -> Vec<Packet> {
    use std::io::Read;
    let folder = std::env::var("LRFHSS_IQ").expect("LRFHSS_IQ, the folder of the recordings");
    let mut file = std::fs::File::open(std::path::Path::new(&folder).join(name)).unwrap();
    let mut rx = Receiver::new(Config { rate, carrier_hz, sync: SYNC }).unwrap();
    let mut chunk = vec![0; 1 << 18];
    let mut heard = Vec::new();
    loop {
        match file.read(&mut chunk).unwrap() {
            0 => break,
            n => heard.extend(rx.push(&chunk[..n])),
        }
    }
    heard.extend(rx.push(&vec![127; rate as usize]));
    heard
}

// A ChipSat on the bench, 2026-09-21, on the "lead" preset: 18 packets, numbered in their fifth byte
#[test]
#[ignore]
fn the_bench_recording() {
    let heard = recording("2026-09-21_153813.cu8", 2_000_000, -400_000.0);
    assert!(heard.iter().all(|p| p.crc_ok && p.header.hop_id == 256));
    assert_eq!(heard.iter().map(|p| p.payload[4]).collect::<Vec<_>>(), (12..30).collect::<Vec<_>>());
}

// Mark Lohatepanont's 30s_lrfhss_test.iq: two whole packets, and one the end of the file cuts short
#[test]
#[ignore]
fn the_leads_recording() {
    let heard = recording("30s_lrfhss_test.iq", 1_000_000, 0.0);
    assert_eq!(heard.iter().map(|p| (p.crc_ok, p.payload.len())).collect::<Vec<_>>(), [(true, 55), (true, 55)]);
}
