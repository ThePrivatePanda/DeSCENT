// LR-FHSS: what a packet's format can be, how it goes in a settings block, and the presets the page
// fills its boxes from. A board is only ever given the values, never a preset's name.
//
// The firmware refuses a block whose values it cannot send, and then runs what it was built with, so
// what this lets through has to be what ChipSatSettings::usable lets through.
use crate::chips::write_whole;
use crate::json::esc;
use std::path::Path;

pub const FILE: &str = "descent-ground-presets.txt";
const CODING: [&str; 4] = ["5/6", "2/3", "1/2", "1/3"];
const CODED_BITS: [u32; 4] = [555, 693, 924, 1386];
// By bandwidth code: the carriers 488.28 Hz apart in it, and what it is called
const CARRIERS: [u32; 10] = [80, 176, 280, 376, 688, 792, 1480, 1584, 3120, 3224];
const KHZ: [&str; 10] = ["39.1", "85.9", "136.7", "183.6", "335.9", "386.7", "722.7", "773.4", "1523.4", "1574.2"];
// kSlotMarginMs in the firmware's config.h, which refuses a period without it
const SLOT_MARGIN_MS: u32 = 100;
const NAME_MAX: usize = 40;

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Fhss {
    pub coding: u8,         // index in CODING
    pub headers: u8,
    pub narrow: bool,       // the 3.9 kHz grid, else 25.4
    pub bandwidth: u8,      // index in CARRIERS
    pub hop: Option<u16>,   // None: a new hop ID every packet
    pub offset: bool,       // the device offset
    pub boards: u8,         // per period, 0 the default (100)
    pub period_ms: u16,     // 0 the default (8000)
}

// The values as the page and the preset file write them, and what a refusal calls them
pub const KEYS: [(&str, &str); 8] = [
    ("cr", "coding rate"),
    ("headers", "number of headers"),
    ("grid", "grid"),
    ("bw", "bandwidth"),
    ("hop", "hop ID"),
    ("devoff", "device offset"),
    ("slotboards", "boards per period"),
    ("slotms", "period"),
];

impl Fhss {
    // The values in the order of KEYS
    pub fn parse(v: [&str; 8]) -> Result<Fhss, String> {
        let number = |n: usize, low: u32, high: u32| {
            let bad = || format!("the {} has to be {} to {}, and {:?} is not", KEYS[n].1, low, high, v[n]);
            v[n].parse::<u32>().ok().filter(|x| (low..=high).contains(x)).ok_or_else(bad)
        };
        let one_of = |n: usize, list: &[&str]| {
            let bad = || format!("the {} has to be one of {}, and {:?} is not", KEYS[n].1, list.join(", "), v[n]);
            list.iter().position(|x| *x == v[n]).ok_or_else(bad)
        };
        let f = Fhss {
            coding: one_of(0, &CODING)? as u8,
            headers: number(1, 1, 4)? as u8,
            narrow: one_of(2, &["25.4", "3.9"])? == 1,
            bandwidth: number(3, 0, 9)? as u8,
            hop: if v[4] == "rotate" { None } else { Some(number(4, 0, 511)? as u16) },
            offset: number(5, 0, 1)? == 1,
            boards: number(6, 0, 255)? as u8,
            period_ms: number(7, 0, 65_535)? as u16,
        };
        f.trouble().map_or(Ok(f), Err)
    }

    fn cell(&self) -> u32 {
        if self.narrow { 8 } else { 52 }
    }

    fn positions(&self) -> u32 {
        CARRIERS[self.bandwidth as usize] / self.cell()
    }

    // A 55-byte packet's, in ms, rounded down as the firmware does. A bit is 2.048 ms
    pub fn air_ms(&self) -> u32 {
        let coded = CODED_BITS[self.coding as usize];
        (self.headers as u32 * 114 + coded + 2 * coded.div_ceil(48)) * 256 / 125
    }

    // How far from the carrier it can send, in Hz: the outermost position, the device offset, the half
    // step a header is shifted and one for the hop's own width
    fn reach_hz(&self) -> u32 {
        let half_steps = (self.positions() - 1) * self.cell() + if self.offset { self.cell() } else { 0 } + 3;
        (half_steps * 15_625).div_ceil(64)
    }

    // The carriers, in tenths of a MHz, that keep every hop between 902 and 928 MHz
    pub fn carriers(&self) -> std::ops::RangeInclusive<u16> {
        let in_by = self.reach_hz().div_ceil(100_000) as u16;
        9020 + in_by..=9280 - in_by
    }

    // Why the values do not go together
    fn trouble(&self) -> Option<String> {
        if !self.narrow && self.bandwidth < 6 {
            return Some(format!("a bandwidth of {} kHz has no 25.4 kHz grid, which starts at {} kHz", KHZ[self.bandwidth as usize], KHZ[6]));
        }
        let most = if self.positions() <= 62 { 383 } else { 511 };
        if let Some(hop) = self.hop.filter(|h| *h > most) {
            return Some(format!("a hop ID of {}, which has to be 0 to {} with {} positions", hop, most, self.positions()));
        }
        let least = self.air_ms() + SLOT_MARGIN_MS;
        if self.period_ms != 0 && (self.period_ms as u32) < least {
            return Some(format!(
                "a period of {} ms, which has to be 0 or {} to 65535: a packet is {} ms on air and needs {} ms to spare",
                self.period_ms, least, self.air_ms(), SLOT_MARGIN_MS
            ));
        }
        None
    }

    // Bytes 152 to 157 of an LR-FHSS image's block
    pub fn from_block(b: [u8; 6]) -> Result<Fhss, String> {
        if b[0] & 0x80 != 0 || b[4] & 0xE0 != 0 {
            return Err(String::from("LR-FHSS bits set that have no meaning"));
        }
        if b[4] & 0x0F > 9 {
            return Err(format!("LR-FHSS bandwidth code {}, which has to be 0 to 9", b[4] & 0x0F));
        }
        let hop = (b[4] as u16 >> 4) << 8 | b[5] as u16;
        let rotate = b[0] & 0x20 != 0;
        if rotate && hop != 0 {
            return Err(format!("a rotating LR-FHSS hop ID and a fixed one, {}", hop));
        }
        let f = Fhss {
            coding: b[0] & 3,
            headers: (b[0] >> 2 & 3) + 1,
            narrow: b[0] & 0x10 != 0,
            bandwidth: b[4] & 0x0F,
            hop: (!rotate).then_some(hop),
            offset: b[0] & 0x40 != 0,
            boards: b[1],
            period_ms: u16::from_le_bytes([b[2], b[3]]),
        };
        f.trouble().map_or(Ok(f), Err)
    }

    pub fn block(&self) -> [u8; 6] {
        let [low, high] = self.period_ms.to_le_bytes();
        let hop = self.hop.unwrap_or(0);
        let flags = (self.narrow as u8) << 4 | (self.hop.is_none() as u8) << 5 | (self.offset as u8) << 6;
        [self.coding | (self.headers - 1) << 2 | flags, self.boards, low, high, self.bandwidth | ((hop >> 8) as u8) << 4, hop as u8]
    }

    // Each value in words, in the order of KEYS
    fn said(&self) -> [String; 8] {
        [
            CODING[self.coding as usize].to_string(),
            self.headers.to_string(),
            String::from(if self.narrow { "3.9" } else { "25.4" }),
            self.bandwidth.to_string(),
            self.hop.map_or_else(|| String::from("rotate"), |h| h.to_string()),
            (self.offset as u8).to_string(),
            self.boards.to_string(),
            self.period_ms.to_string(),
        ]
    }

    pub fn words(&self) -> String {
        format!(
            "LR-FHSS {}, {} header{}, {} kHz grid over {} kHz, {}, device offset {}, {} boards per {} s",
            CODING[self.coding as usize],
            self.headers,
            if self.headers == 1 { "" } else { "s" },
            if self.narrow { "3.9" } else { "25.4" },
            KHZ[self.bandwidth as usize],
            self.hop.map_or_else(|| String::from("a rotating hop ID"), |h| format!("hop ID {}", h)),
            if self.offset { "on" } else { "off" },
            if self.boards == 0 { 100 } else { self.boards },
            if self.period_ms == 0 { 8.0 } else { self.period_ms as f64 / 1000.0 }
        )
    }

    pub fn differences(&self, other: &Fhss) -> Vec<String> {
        let (a, b) = (self.said(), other.said());
        KEYS.iter().enumerate().filter(|(n, _)| a[*n] != b[*n]).map(|(_, (_, word))| format!("LR-FHSS {}", word)).collect()
    }

    // The fields of it in the page's JSON, without the hop ID, which a preset has two of
    fn fields(&self) -> String {
        let [cr, headers, grid, bw, _, devoff, boards, ms] = self.said();
        format!(
            "\"cr\":\"{}\",\"headers\":{},\"grid\":\"{}\",\"bw\":{},\"devoff\":{},\"slotBoards\":{},\"slotMs\":{}",
            cr, headers, grid, bw, devoff, boards, ms
        )
    }

    pub fn json(&self) -> String {
        format!("{},\"hop\":{}", self.fields(), self.hop.map_or_else(|| String::from("\"rotate\""), |h| h.to_string()))
    }
}

// A preset has two fixed hop IDs, for even and for odd board ids, and a board gets the one for its own
#[derive(Debug, Clone, PartialEq)]
pub struct Preset {
    pub name: String,
    pub even: Fhss,
    pub odd: Fhss,   // the same but for the hop ID
}

const HEADER: &str = "# The LR-FHSS presets of the ChipSats page. Written by DeSCENT Ground.\n\
# preset <coding rate> <headers> <grid, kHz> <bandwidth code 0-9> <hop ID for even/odd board ids, or rotate> <device offset 0|1> <boards per period> <period, ms> <name>\n";
// No file yet: the lab lead's settings, then the one with the most to spare
const FIRST: &str = "preset 2/3 3 3.9 6 256/299 0 100 8000 Preset A\n\
preset 1/3 3 25.4 8 rotate 1 100 8000 Preset B\n";

// The lines of a preset file, which is also how the page sends the list to be saved
pub fn parse(text: &str) -> Result<Vec<Preset>, String> {
    let mut out: Vec<Preset> = Vec::new();
    for (n, line) in text.lines().enumerate().filter(|(_, l)| !l.trim().is_empty() && !l.starts_with('#')) {
        let one = || -> Result<Preset, String> {
            let mut rest = line.trim();
            let mut words = [""; 9];
            for w in &mut words {
                let (word, after) = rest.split_once(' ').ok_or("it is cut short")?;
                (*w, rest) = (word, after);
            }
            let [kind, cr, headers, grid, bw, hop, devoff, boards, ms] = words;
            if kind != "preset" {
                return Err(format!("{:?} is not a preset", kind));
            }
            let name = rest.trim();
            if name.is_empty() || name.chars().count() > NAME_MAX || name.chars().any(char::is_control) {
                return Err(format!("a preset's name has to be 1 to {} characters", NAME_MAX));
            }
            if out.iter().any(|p| p.name == name) {
                return Err(format!("two presets are called {}", name));
            }
            let (even, odd) = hop.split_once('/').unwrap_or((hop, hop));
            let with = |hop| Fhss::parse([cr, headers, grid, bw, hop, devoff, boards, ms]);
            let (even, odd) = (with(even)?, with(odd)?);
            if even.hop.is_none() != odd.hop.is_none() {
                return Err(String::from("its hop ID rotates for one half of the boards only"));
            }
            Ok(Preset { name: name.to_string(), even, odd })
        };
        let preset = one().map_err(|e| format!("line {}: {}", n + 1, e))?;
        out.push(preset);
    }
    if out.len() != 2 {
        return Err(format!("there have to be two presets, and it has {}", out.len()));
    }
    Ok(out)
}

fn text(presets: &[Preset]) -> String {
    let mut out = String::from(HEADER);
    for p in presets {
        let [cr, headers, grid, bw, even, devoff, boards, ms] = p.even.said();
        let hop = match p.odd.hop {
            Some(odd) => format!("{}/{}", even, odd),
            None => even,
        };
        out += &format!("preset {} {} {} {} {} {} {} {} {}\n", cr, headers, grid, bw, hop, devoff, boards, ms, p.name);
    }
    out
}

fn load(dir: &Path) -> Result<Vec<Preset>, String> {
    match std::fs::read_to_string(dir.join(FILE)) {
        Ok(t) => parse(&t).map_err(|e| format!("{} does not read: {}. It is left as it is; mend it or delete it", FILE, e)),
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => parse(FIRST),
        Err(e) => Err(format!("cannot read {}: {}", FILE, e)),
    }
}

// The list for the page. With a file that does not read, the two a new one starts with, and why
pub fn list_json(dir: &Path) -> String {
    let (presets, error) = match load(dir) {
        Ok(p) => (p, String::from("null")),
        Err(e) => (parse(FIRST).unwrap_or_default(), format!("\"{}\"", esc(&e))),
    };
    let id = |f: &Fhss| f.hop.map_or_else(|| String::from("null"), |h| h.to_string());
    let items: Vec<String> = presets
        .iter()
        .map(|p| format!("{{\"name\":\"{}\",{},\"hopEven\":{},\"hopOdd\":{}}}", esc(&p.name), p.even.fields(), id(&p.even), id(&p.odd)))
        .collect();
    format!("{{\"ok\":true,\"presets\":[{}],\"error\":{}}}", items.join(","), error)
}

// The whole list from the page. A file that does not read is somebody's list, so it is not written over
pub fn save(dir: &Path, list: &str) -> Result<(), String> {
    static ONE: std::sync::Mutex<()> = std::sync::Mutex::new(());
    let _one = ONE.lock().unwrap();
    load(dir)?;
    write_whole(&dir.join(FILE), &text(&parse(list)?))
}

#[cfg(test)]
mod tests {
    use super::*;

    const A: [&str; 8] = ["2/3", "3", "3.9", "6", "256", "0", "100", "8000"];
    const B: [&str; 8] = ["1/3", "3", "25.4", "8", "rotate", "1", "100", "8000"];

    fn with(base: [&'static str; 8], n: usize, v: &'static str) -> Result<Fhss, String> {
        let mut values = base;
        values[n] = v;
        Fhss::parse(values)
    }

    #[test]
    fn time_on_air_positions_and_carriers_come_out_of_the_values() {
        let (a, b) = (Fhss::parse(A).unwrap(), Fhss::parse(B).unwrap());
        assert_eq!((a.air_ms(), a.positions(), a.reach_hz(), a.carriers()), (2181, 185, 360_108, 9024..=9276));
        assert_eq!((b.air_ms(), b.positions(), b.reach_hz(), b.carriers()), (3657, 60, 762_452, 9028..=9272));
        assert_eq!(with(A, 0, "5/6").unwrap().air_ms(), (342 + 555 + 24) * 2048 / 1000);
        assert_eq!(with(A, 0, "1/2").unwrap().air_ms(), (342 + 924 + 40) * 2048 / 1000);
        let positions = |grid, bw| Fhss::parse(["2/3", "1", grid, bw, "0", "0", "0", "0"]).map(|f| f.positions());
        let narrow = ["0", "1", "2", "3", "4", "5", "6", "7", "8", "9"].map(|bw| positions("3.9", bw).unwrap());
        assert_eq!(narrow, [10, 22, 35, 47, 86, 99, 185, 198, 390, 403]);
        assert_eq!(["6", "7", "8", "9"].map(|bw| positions("25.4", bw).unwrap()), [28, 30, 60, 62]);
        assert!(positions("25.4", "5").unwrap_err().contains("386.7 kHz has no 25.4 kHz grid"));
    }

    #[test]
    fn a_value_outside_its_list_is_refused_by_name() {
        for (n, v, says) in [
            (0, "4/5", "coding rate has to be one of 5/6, 2/3, 1/2, 1/3"),
            (1, "0", "number of headers has to be 1 to 4"),
            (1, "5", "number of headers"),
            (2, "3.90", "grid has to be one of"),
            (3, "10", "bandwidth has to be 0 to 9"),
            (4, "-1", "hop ID"),
            (4, "512", "hop ID has to be 0 to 511"),
            (5, "on", "device offset"),
            (6, "256", "boards per period"),
            (7, "2280", "a period of 2280 ms, which has to be 0 or 2281 to 65535"),
            (7, "65536", "period has to be 0 to 65535"),
            (7, "", "period"),
        ] {
            let e = with(A, n, v).unwrap_err();
            assert!(e.contains(says), "{}", e);
        }
        assert!(with(A, 4, "511").is_ok() && with(A, 7, "0").is_ok() && with(A, 7, "2281").is_ok());
        assert!(with(B, 4, "383").is_ok());
        assert!(with(B, 4, "384").unwrap_err().contains("0 to 383 with 60 positions"));
    }

    #[test]
    fn every_format_goes_through_the_block_bytes_and_back() {
        assert_eq!(Fhss::parse(A).unwrap().block(), [0x19, 100, 0x40, 0x1F, 0x16, 0x00]);
        assert_eq!(with(B, 6, "0").unwrap().block(), [0x6B, 0, 0x40, 0x1F, 0x08, 0x00]);
        for cr in CODING {
            for headers in ["1", "2", "3", "4"] {
                for (grid, bw) in [("3.9", "0"), ("3.9", "9"), ("25.4", "6"), ("25.4", "9")] {
                    for hop in ["rotate", "0", "255", "256", "383"] {
                        for devoff in ["0", "1"] {
                            let f = Fhss::parse([cr, headers, grid, bw, hop, devoff, "7", "65535"]).unwrap();
                            assert_eq!(Fhss::from_block(f.block()), Ok(f));
                        }
                    }
                }
            }
        }
        for (at, bits) in [(0, 0x80), (0, 0x20), (4, 0x20), (4, 0x80), (4, 0x0F)] {
            let mut b = Fhss::parse(A).unwrap().block();
            b[at] |= bits;
            assert!(Fhss::from_block(b).is_err());
        }
    }

    fn folder(name: &str) -> std::path::PathBuf {
        let dir = std::env::temp_dir().join(format!("dg-presets-{}-{}", name, std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        dir
    }

    #[test]
    fn the_presets_start_as_a_and_b_and_are_kept_as_saved() {
        let dir = folder("kept");
        assert!(list_json(&dir).starts_with(
            "{\"ok\":true,\"presets\":[{\"name\":\"Preset A\",\"cr\":\"2/3\",\"headers\":3,\"grid\":\"3.9\",\"bw\":6,\"devoff\":0,\"slotBoards\":100,\"slotMs\":8000,\"hopEven\":256,\"hopOdd\":299},"
        ));
        assert!(!dir.join(FILE).exists(), "looking does not write it");
        let list = "preset 5/6 1 3.9 0 7/7 1 40 2500 Büro \"1/3\", {x}\npreset 1/3 3 25.4 8 rotate 1 100 8000 Preset B\n";
        save(&dir, list).unwrap();
        assert_eq!(text(&load(&dir).unwrap()), format!("{}{}", HEADER, list));
        assert!(list_json(&dir).contains("{\"name\":\"Büro \\\"1/3\\\", {x}\",\"cr\":\"5/6\""), "{}", list_json(&dir));
        assert!(list_json(&dir).ends_with("\"hopEven\":null,\"hopOdd\":null}],\"error\":null}"));

        let kept = std::fs::read(dir.join(FILE)).unwrap();
        let long = format!("preset 2/3 3 3.9 6 256/299 0 100 8000 {}", "x".repeat(41));
        for (bad, says) in [
            ("", "two presets, and it has 0"),
            (&FIRST[..42], "two presets, and it has 1"),
            (&format!("{}preset 2/3 3 3.9 6 7/7 0 100 8000 Third\n", FIRST), "two presets, and it has 3"),
            (&format!("{}{}", FIRST, FIRST), "line 3: two presets are called Preset A"),
            (&long, "1 to 40 characters"),
            ("preset 2/3 3 3.9 6 256/299 0 100 8000", "cut short"),
            ("preset 2/3 3 3.9 6 256/299 0 100 8000  ", "cut short"),
            ("preset 2/3 3 3.9 6 256/rotate 0 100 8000 x", "one half of the boards"),
            ("preset 2/3 3 3.9 6 256/600 0 100 8000 x", "hop ID"),
        ] {
            let e = save(&dir, bad).unwrap_err();
            assert!(e.contains(says), "{}", e);
        }
        assert_eq!(std::fs::read(dir.join(FILE)).unwrap(), kept);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_preset_file_that_does_not_read_is_said_and_left_alone() {
        let dir = folder("broken");
        let broken = format!("{}preset 2/3 nine\n", FIRST);
        std::fs::write(dir.join(FILE), &broken).unwrap();
        let said = list_json(&dir);
        assert!(said.contains("Preset A") && said.contains("\"error\":\"descent-ground-presets.txt does not read: line 3: it is cut short"), "{}", said);
        assert!(save(&dir, FIRST).unwrap_err().contains("mend it or delete it"));
        assert_eq!(std::fs::read_to_string(dir.join(FILE)).unwrap(), broken);
        let _ = std::fs::remove_dir_all(&dir);
    }
}
