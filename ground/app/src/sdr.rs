// The built-in SDR: what ground/sdr/sdr_rx.py does, inside the app, so that a release needs no
// Python, and LR-FHSS beside it. rtl_sdr runs at 2 MS/s tuned 100 kHz above 915.0 MHz: that takes in
// every hop of the widest LR-FHSS band, and keeps the dongle's DC notch out of LoRa's 125 kHz. For LoRa
// the channel is moved to 0 Hz, cut to 250 kS/s and written to one rxx_lora file_lora per spreading
// factor on its stdin. The lrfhss crate takes the samples as they came, on a thread of its own. What
// they decode is printed as the receiver lines of docs/sdr-receiver.md.
//
// rtl_sdr and file_lora are the bundle the release carries (ground/sdr/build-tools.sh, embedded by
// build.rs), unpacked into the data folder the first time the SDR is turned on. They are started
// directly, never through a shell. rtl_sdr gets a process group of its own so command.rs can end
// it alone; the decoders then see the end of their stdin and finish. If the app dies, rtl_sdr's
// next write fails and it exits, and the decoders follow it the same way. A decoder that exits, or
// stops taking samples, while rtl_sdr runs ends the whole run, and command.rs starts it again. One
// still there 5 s after rtl_sdr has ended is killed.
use crate::decode;
use crate::json::{bool_field, int_field, num_field, str_field};
use nusb::MaybeFuture;
use sha2::{Digest, Sha256};
use std::io::{BufRead, BufReader, Read, Write};
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::mpsc::{self, RecvTimeoutError, SyncSender, TrySendError};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

include!(concat!(env!("OUT_DIR"), "/sdr_bundle.rs"));

// SF7 for a parked board's ground packet copies (fsw CHIPSAT_PARKED_BURST), the rest for flight
const SFS: [u32; 4] = [7, 10, 11, 12];
const CHANNEL_HZ: u32 = 915_000_000;
const TUNED_HZ: u32 = CHANNEL_HZ + 100_000;
const RATE: u32 = 2_000_000;
const CHANNEL_RATE: u32 = 250_000;   // what file_lora takes with -o 2
const QUEUED: usize = 64;            // chunks of 125 ms waiting for one decoder, 8 s
// A decoder whose queue has stayed full this long has stopped taking samples. On 2026-12-19 all four
// stopped decoding at once and hung for hours before they exited
const STALLED: Duration = Duration::from_secs(30);
const LAST_WORDS: usize = 5;    // lines of a decoder's stderr kept for when it ends

// The RTL2832U sticks rtl-sdr 2.0.3 knows (known_devices in librtlsdr.c), by USB vendor and product.
const DONGLES: &[(u16, u16)] = &[
    (0x0bda, 0x2832), (0x0bda, 0x2838), (0x0413, 0x6680), (0x0413, 0x6f0f), (0x0458, 0x707f),
    (0x0ccd, 0x00a9), (0x0ccd, 0x00b3), (0x0ccd, 0x00b4), (0x0ccd, 0x00b5), (0x0ccd, 0x00b7),
    (0x0ccd, 0x00b8), (0x0ccd, 0x00b9), (0x0ccd, 0x00c0), (0x0ccd, 0x00c6), (0x0ccd, 0x00d3),
    (0x0ccd, 0x00d7), (0x0ccd, 0x00e0), (0x1554, 0x5020), (0x15f4, 0x0131), (0x15f4, 0x0133),
    (0x185b, 0x0620), (0x185b, 0x0650), (0x185b, 0x0680), (0x1b80, 0xd393), (0x1b80, 0xd394),
    (0x1b80, 0xd395), (0x1b80, 0xd397), (0x1b80, 0xd398), (0x1b80, 0xd39d), (0x1b80, 0xd3a4),
    (0x1b80, 0xd3a8), (0x1b80, 0xd3af), (0x1b80, 0xd3b0), (0x1d19, 0x1101), (0x1d19, 0x1102),
    (0x1d19, 0x1103), (0x1d19, 0x1104), (0x1f4d, 0xa803), (0x1f4d, 0xb803), (0x1f4d, 0xc803),
    (0x1f4d, 0xd286), (0x1f4d, 0xd803),
];

pub const NO_DONGLE: &str = "No RTL-SDR plugged in";
const ZADIG: &str = "Windows has no WinUSB driver on the RTL-SDR. Install it once with Zadig (zadig.akeo.ie): \
Options, List All Devices, pick \"Bulk-In, Interface (Interface 0)\", WinUSB, Replace Driver; then unplug the RTL-SDR and plug it back in";
const UDEV: &str = "This user may not open the RTL-SDR. Once, run: echo 'SUBSYSTEM==\"usb\", ATTRS{idVendor}==\"0bda\", \
ATTRS{idProduct}==\"2838\", MODE=\"0666\"' | sudo tee /etc/udev/rules.d/20-rtlsdr.rules; then unplug the RTL-SDR and plug it back in";
const BLACKLIST: &str = "The kernel's TV driver holds the RTL-SDR. Once, run: echo blacklist dvb_usb_rtl28xxu | \
sudo tee /etc/modprobe.d/blacklist-rtlsdr.conf; then sudo modprobe -r dvb_usb_rtl28xxu";
const HELD: &str = "The RTL-SDR is held by another program";
// libusb's access error, which on Windows means a program such as SDR# has the dongle open
const NO_ACCESS: &str = if cfg!(windows) { "The RTL-SDR is held by another program, such as SDR#: close it" } else { UDEV };
const GONE: &str = "The RTL-SDR went away (unplugged, or the USB hub dropped)";

// rtl_sdr's last words, as the FATAL code and what to tell the operator. The first that matches wins.
const DONGLE_FAILURES: [(&str, u8, &str); 8] = [
    ("usb_open error -12", 3, ZADIG),
    ("Please fix the device permissions", 3, NO_ACCESS),
    ("Detaching kernel driver failed", 3, BLACKLIST),
    ("usb_claim_interface error", 3, HELD),
    ("No supported devices found", 2, NO_DONGLE),
    ("Failed to open rtlsdr device", 3, "The RTL-SDR could not be opened: held by another program, or no permission"),
    ("Library error", 4, GONE),
    ("samples lost, exiting", 4, GONE),
];

const DECODER_GONE: &str = "A decoder stopped or stopped taking samples, so the SDR starts again";

// What file_lora warns about once it has a LoRa header, as the spec's ERR codes
const DECODER_WARNINGS: [(&str, i32); 2] = [("header checksum invalid", -24), ("frame ended after", -1)];

pub enum Input<'a> {
    Dongle { gain: Option<&'a str>, record: Option<&'a Path> },
    File { path: &'a Path, rate: u32, tuned_hz: u32 },   // a rtl_sdr recording, played in real time
}

pub enum Out {
    Line(String),   // what sdr_rx.py prints on stdout
    Said(String),   // and on stderr
}

pub fn carried() -> bool {
    !FILES.is_empty()
}

pub fn folder(data: &Path) -> PathBuf {
    data.join("sdr").join(BUNDLE_ID)
}

fn program(tools: &Path, name: &str) -> PathBuf {
    tools.join(format!("{}{}", name, std::env::consts::EXE_SUFFIX))
}

pub fn unpack(data: &Path) -> Result<PathBuf, String> {
    unpack_into(&data.join("sdr"), BUNDLE_ID, FILES)
}

// Once per bundle, written under another name and renamed, so a half-written folder is never taken
// for a whole one and one already there is used as it is. The other bundles there go.
fn unpack_into(parent: &Path, id: &str, files: &[(&str, bool, &[u8])]) -> Result<PathBuf, String> {
    let at = parent.join(id);
    if at.is_dir() {
        return Ok(at);
    }
    let part = parent.join(format!("{}.part{}", id, std::process::id()));
    let fail = |e: std::io::Error| format!("cannot unpack the SDR programs into {}: {}", parent.display(), e);
    for (name, exec, bytes) in files {
        let p = part.join(name);
        std::fs::create_dir_all(p.parent().unwrap()).map_err(fail)?;
        std::fs::write(&p, bytes).map_err(fail)?;
        #[cfg(unix)]
        if *exec {
            use std::os::unix::fs::PermissionsExt;
            std::fs::set_permissions(&p, std::fs::Permissions::from_mode(0o755)).map_err(fail)?;
        }
        #[cfg(not(unix))]
        let _ = exec;
    }
    std::fs::rename(&part, &at).map_err(fail)?;
    for e in std::fs::read_dir(parent).map_err(fail)?.flatten() {
        if e.path() != at {
            if let Err(err) = std::fs::remove_dir_all(e.path()) {
                println!("could not remove the older SDR programs in {}: {}", e.path().display(), err);
            }
        }
    }
    Ok(at)
}

pub fn dongle_present() -> Result<bool, String> {
    let mut all = nusb::list_devices().wait().map_err(|e| format!("cannot list the USB devices: {}", e))?;
    Ok(all.any(|d| DONGLES.contains(&(d.vendor_id(), d.product_id()))))
}

// Whether Windows says interface 0 of the dongle has a driver other than WinUSB, which is what
// rtl_sdr needs there. Only asked once rtl_sdr has failed to open it, so a driver this cannot
// tell apart from a wrong one (libusbK) never stops a dongle that works.
#[cfg(windows)]
fn without_winusb() -> bool {
    let Ok(mut all) = nusb::list_devices().wait() else { return false };
    let Some(d) = all.find(|d| DONGLES.contains(&(d.vendor_id(), d.product_id()))) else { return false };
    match d.open().wait() {
        Ok(dev) => dev.claim_interface(0).wait().is_err_and(|e| {
            let e = e.to_string();
            e.contains("incompatible driver") || e.contains("could not determine driver")
        }),
        Err(_) => false,
    }
}

#[cfg(not(windows))]
fn without_winusb() -> bool {
    false
}

// The id in the header, kept in the file sdr_rx.py keeps it in, so the same computer's SDR keeps
// its name whichever of the two runs it.
pub fn receiver_id(home: &Path) -> Result<String, String> {
    let path = home.join(".config").join("descent").join("sdr_rx_id");
    if let Ok(text) = std::fs::read_to_string(&path) {
        // an empty or damaged file gets a new id: no header with it would be read
        if let Some(id) = crate::receivers::an_id(text.trim()) {
            return Ok(id);
        }
    }
    let seed = format!("{:?} {}", std::time::SystemTime::now(), std::process::id());
    let id: String = Sha256::digest(seed.as_bytes()).iter().take(3).map(|b| format!("{:02X}", b)).collect();
    std::fs::create_dir_all(path.parent().unwrap())
        .and_then(|()| std::fs::write(&path, format!("{}\n", id)))
        .map_err(|e| format!("cannot keep the SDR's id in {}: {}", path.display(), e))?;
    Ok(id)
}

fn lowpass(cutoff: f64, rate: f64, taps: usize) -> Vec<f32> {
    // as numpy's sinc and hamming have it, in doubles, then summed to one
    let m = taps as f64;
    let h: Vec<f64> = (0..taps)
        .map(|i| {
            let x = std::f64::consts::PI * (2.0 * cutoff / rate * (i as f64 - (m - 1.0) / 2.0));
            let window = 0.54 + 0.46 * (std::f64::consts::PI * (2.0 * i as f64 + 1.0 - m) / (m - 1.0)).cos();
            x.sin() / x * window
        })
        .collect();
    let sum: f64 = h.iter().sum();
    h.iter().map(|v| (v / sum) as f32).collect()
}

struct FrontEnd {
    n: u64,
    turn: Vec<[f32; 2]>,      // the tone that brings the channel to 0 Hz, one whole period of it
    every: usize,             // samples in for one out
    history: Vec<[f32; 2]>,   // the last taps-1 samples, then the chunk being filtered
    taps: Vec<f32>,
}

impl FrontEnd {
    fn new(rate: u32, tuned_hz: u32) -> Result<FrontEnd, String> {
        if rate == 0 || rate % CHANNEL_RATE != 0 {
            return Err(format!("the sample rate must be a multiple of {}, not {}", CHANNEL_RATE, rate));
        }
        let up = tuned_hz as i64 - CHANNEL_HZ as i64;
        if up.unsigned_abs() + 62_500 > rate as u64 / 2 {
            return Err(format!("tuned to {} Hz at {} samples a second, a recording does not hold 915.0 MHz", tuned_hz, rate));
        }
        let period = (1..).find(|n| n * up % rate as i64 == 0).unwrap();
        let turn = (0..period).map(|n| {
            let p = 2.0 * std::f64::consts::PI * (n * up % rate as i64) as f64 / rate as f64;
            [p.cos() as f32, p.sin() as f32]
        });
        let every = (rate / CHANNEL_RATE) as usize;
        let taps = lowpass(75e3, rate as f64, 16 * every);
        Ok(FrontEnd { n: 0, turn: turn.collect(), every, history: vec![[0.0; 2]; taps.len() - 1], taps })
    }

    // u8 IQ in, the channel at 250 kS/s out as the little-endian float pairs file_lora reads, with
    // how many bytes sat on the ADC's rail and the median power of the output.
    fn push(&mut self, raw: &[u8]) -> (Vec<u8>, usize, f32) {
        let clipped = raw.iter().filter(|&&b| b == 0 || b == 255).count();
        let count = raw.len() / 2;
        let mut at = (self.n % self.turn.len() as u64) as usize;
        for iq in raw.chunks_exact(2) {
            let (i, q) = ((iq[0] as f32 - 127.5) / 127.5, (iq[1] as f32 - 127.5) / 127.5);
            let [c, s] = self.turn[at];
            self.history.push([i * c - q * s, i * s + q * c]);
            at = if at + 1 == self.turn.len() { 0 } else { at + 1 };
        }
        // every fourth or eighth sample of the whole stream, counted from the first
        let every = self.every as u64;
        let first = ((every - self.n % every) % every) as usize;
        let mut out = Vec::with_capacity(count / self.every * 8 + 8);
        let mut power = Vec::with_capacity(count / self.every + 1);
        for k in (first..count).step_by(self.every) {
            let (mut re, mut im) = (0f32, 0f32);
            for (s, t) in self.history[k..k + self.taps.len()].iter().zip(self.taps.iter().rev()) {
                re += s[0] * t;
                im += s[1] * t;
            }
            out.extend_from_slice(&re.to_le_bytes());
            out.extend_from_slice(&im.to_le_bytes());
            power.push(re.hypot(im).powi(2));
        }
        self.n += count as u64;
        self.history.drain(..count);
        (out, clipped, median(&mut power))
    }
}

fn median(v: &mut [f32]) -> f32 {
    if v.is_empty() {
        return f32::NAN;
    }
    v.sort_by(f32::total_cmp);
    let mid = v.len() / 2;
    if v.len() % 2 == 1 { v[mid] } else { (v[mid - 1] + v[mid]) / 2.0 }
}

#[derive(Default)]
struct Counts {
    received: u64,   // samples
    dropped: u64,    // samples a decoder's queue had no room for
    late: u64,
    first: Option<Instant>,
    clipped: u64,
    bytes: u64,
    floors: Vec<f32>,
}

enum Heard {
    Frame(u32, String),
    Warning(u32, i32),
    Hopped(lrfhss::Packet),
    Ended(String, Vec<String>),   // a decoder by name, with the last lines of its stderr
    Said(String),      // a line rtl_sdr wrote on stderr
    Recording(String), // why the recording stopped or has a hole
}

fn decode_base64(text: &str) -> Option<Vec<u8>> {
    let mut out = Vec::new();
    let (mut acc, mut bits) = (0u32, 0);
    for c in text.bytes().take_while(|&c| c != b'=') {
        let v = match c {
            b'A'..=b'Z' => c - b'A',
            b'a'..=b'z' => c - b'a' + 26,
            b'0'..=b'9' => c - b'0' + 52,
            b'+' => 62,
            b'/' => 63,
            _ => return None,
        };
        acc = (acc << 6) | v as u32;
        bits += 6;
        if bits >= 8 {
            bits -= 8;
            out.push((acc >> bits) as u8);
        }
    }
    Some(out)
}

// A frame file_lora printed, as the line sdr_rx.py makes of it
fn frame_line(sf: u32, frame: &str) -> Option<String> {
    let data: String = decode_base64(&str_field(frame, "packet")?)?.iter().map(|b| format!("{:02X}", b)).collect();
    let snr = format!("{:.2}", num_field(frame, "snr_db")?);
    let crc_present = bool_field(frame, "crc_present")?;
    if crc_present && bool_field(frame, "crc_valid") == Some(true) {
        let cfo = num_field(frame, "cfo_hz")?.round_ties_even();
        return Some(format!("PKT,{},{},,{},{},sf={}", int_field(frame, "len")?, data, snr, cfo, sf));
    }
    Some(format!("ERR,{},,{},sf={},hex={}", if crc_present { -7 } else { -1 }, snr, sf, data))
}

fn hopped_line(p: &lrfhss::Packet) -> String {
    let hex = decode::bytes_to_hex(&p.payload);
    let fields = format!(
        "mod=lrfhss,cr={},grid={:.1},hop={},lost={}",
        p.header.coding.name(),
        p.header.grid_hz() / 1000.0,
        p.header.hop_id,
        p.lost
    );
    if !p.crc_ok {
        return format!("ERR,-7,,{:.2},{},hex={}", p.snr_db, fields, hex);
    }
    format!("PKT,{},{},,{:.2},{:.0},{}", p.payload.len(), hex, p.snr_db, p.off_hz + own_offset_hz(p), fields)
}

// How far below its hop plan a board on the 25.4 kHz grid sends on purpose, to keep off the others:
// ((CSID x 23) mod 52) - 26 steps of 488.28125 Hz. The rest is its crystal's error and the dongle's.
// Nothing on air says whether a board has its offset on, so it is taken as on when that leaves the smaller
// error. On the 3.9 kHz grid it is 2 kHz at most, as small as those errors, and stays in
fn own_offset_hz(p: &lrfhss::Packet) -> f64 {
    let csid = decode::decode_ground(&p.payload)
        .map(|g| g.csid)
        .or_else(|| decode::decode(&p.payload).ok().filter(|d| d.crc_ok).map(|d| d.csid()));
    match csid {
        Some(csid) if !p.header.narrow => {
            let own = ((csid as i32 * 23) % 52 - 26) as f64 * 488.28125;
            if (p.off_hz + own).abs() < p.off_hz.abs() { own } else { 0.0 }
        }
        _ => 0.0,
    }
}

fn level_fields(c: &mut Counts) -> String {
    let clip = if c.bytes > 0 { 100.0 * c.clipped as f64 / c.bytes as f64 } else { 0.0 };
    // A packet outlasts a chunk, so the quietest chunk stands for the floor. A board sending
    // back to back for the whole 5 s raises it to that board's level.
    let floor = c.floors.iter().copied().reduce(f32::min).map(|f| 10.0 * (f as f64).log10());
    c.clipped = 0;
    c.bytes = 0;
    c.floors.clear();
    // sat=1 is this program's own flag: at least one sample sat on the ADC's rail since the last HB
    format!(",clip={:.2},sat={}", clip, (clip > 0.0) as u8) + &floor.map_or(String::new(), |f| format!(",floor={:.1}", f))
}

// Reads until buf is full or the stream ends, so every chunk but the last is whole and IQ pairs
// never split across two.
fn fill(r: &mut impl Read, buf: &mut [u8]) -> usize {
    let mut n = 0;
    while n < buf.len() {
        match r.read(&mut buf[n..]) {
            Ok(0) | Err(_) => break,
            Ok(k) => n += k,
        }
    }
    n
}

fn spawn_decoder(tools: &Path, sf: u32, heard: &mpsc::Sender<Heard>) -> Result<(Child, SyncSender<Arc<Vec<u8>>>), String> {
    let path = program(tools, "file_lora");
    let mut child = Command::new(&path)
        .args(["-s", &sf.to_string(), "-o", "2", "-w", "0x12", "--report-bad", "-q", "1"])
        .args(["--center-freq", &CHANNEL_HZ.to_string(), "--bw", "125e3", "-"])
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .map_err(|e| format!("could not start {}: {}", path.display(), e))?;
    let (out, err, mut stdin) = (child.stdout.take().unwrap(), child.stderr.take().unwrap(), child.stdin.take().unwrap());
    let tx = heard.clone();
    let said = std::thread::spawn(move || {
        let mut last = std::collections::VecDeque::new();
        for raw in BufReader::new(err).split(b'\n').map_while(Result::ok) {
            let line = String::from_utf8_lossy(&raw).trim_end().to_string();
            let warning = DECODER_WARNINGS.iter().find(|(text, _)| line.contains(text));
            match warning {
                Some(&(_, code)) => {
                    let _ = tx.send(Heard::Warning(sf, code));
                }
                None if !line.is_empty() => {
                    if last.len() == LAST_WORDS {
                        last.pop_front();
                    }
                    last.push_back(line);
                }
                None => {}
            }
        }
        Vec::from(last)
    });
    let tx = heard.clone();
    std::thread::spawn(move || {
        for line in BufReader::new(out).lines().map_while(Result::ok) {
            let _ = tx.send(Heard::Frame(sf, line));
        }
        let _ = tx.send(Heard::Ended(format!("file_lora at SF{}", sf), said.join().unwrap_or_default()));
    });
    // One writer each, so a decoder that falls behind loses its own samples and holds up no other.
    let (queue, chunks) = mpsc::sync_channel::<Arc<Vec<u8>>>(QUEUED);
    std::thread::spawn(move || {
        for chunk in chunks {
            if stdin.write_all(&chunk).is_err() {
                break;
            }
        }
    });
    Ok((child, queue))
}

// Each chunk comes with the bytes lost before it. They go in as silence: with the time still right, a
// packet on air loses the hops that were in them and not the rest. A panic in it ends the run like a
// file_lora that dies, so it is caught here and said
fn spawn_hopper(mut rx: lrfhss::Receiver, heard: &mpsc::Sender<Heard>) -> SyncSender<(usize, Arc<Vec<u8>>)> {
    let (queue, chunks) = mpsc::sync_channel::<(usize, Arc<Vec<u8>>)>(QUEUED);
    let tx = heard.clone();
    std::thread::spawn(move || {
        let ran = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
            // the decoder looks a little past a packet, which may end with the recording
            let quiet = vec![127; RATE as usize];
            for (missed, chunk) in chunks.into_iter().chain([(0, Arc::new(quiet.clone()))]) {
                let silence = (0..missed).step_by(quiet.len()).map(|at| &quiet[..quiet.len().min(missed - at)]);
                for piece in silence.chain([&chunk[..]]) {
                    for p in rx.push(piece) {
                        let _ = tx.send(Heard::Hopped(p));
                    }
                }
            }
        }));
        let why = ran.err().map(|e| match (e.downcast_ref::<String>(), e.downcast_ref::<&str>()) {
            (Some(text), _) => text.clone(),
            (_, Some(text)) => text.to_string(),
            _ => String::from("panicked"),
        });
        let _ = tx.send(Heard::Ended(String::from("the LR-FHSS decoder"), why.into_iter().collect()));
    });
    queue
}

// True if it had no room. A recording waits for it instead, there is no more of it coming
fn hand<T>(queue: &SyncSender<T>, live: bool, chunk: T) -> bool {
    if live {
        return matches!(queue.try_send(chunk), Err(TrySendError::Full(_)));
    }
    let _ = queue.send(chunk);
    false
}

// On a thread of its own: a disk that stalls leaves a hole in the recording, not in what is decoded
fn spawn_recorder(path: &Path, heard: &mpsc::Sender<Heard>) -> Result<(SyncSender<Arc<Vec<u8>>>, JoinHandle<()>), String> {
    let mut file = std::fs::File::create_new(path).map_err(|e| format!("cannot record to {}: {}", path.display(), e))?;
    let (queue, chunks) = mpsc::sync_channel::<Arc<Vec<u8>>>(QUEUED);
    let tx = heard.clone();
    let writer = std::thread::spawn(move || {
        for chunk in chunks {
            if let Err(e) = file.write_all(&chunk) {
                let _ = tx.send(Heard::Recording(format!("the recording has stopped: {}", e)));
                break;
            }
        }
    });
    Ok((queue, writer))
}

fn spawn_dongle(tools: &Path, gain: Option<&str>, heard: &mpsc::Sender<Heard>) -> Result<Child, String> {
    let path = program(tools, "rtl_sdr");
    let mut cmd = Command::new(&path);
    cmd.args(["-f", &TUNED_HZ.to_string(), "-s", &RATE.to_string()]);
    if let Some(g) = gain.filter(|g| *g != "auto") {
        cmd.args(["-g", g]);
    }
    #[cfg(unix)]
    std::os::unix::process::CommandExt::process_group(&mut cmd, 0);
    let mut child = cmd
        .arg("-")
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .map_err(|e| format!("could not start {}: {}", path.display(), e))?;
    let err = child.stderr.take().unwrap();
    let tx = heard.clone();
    std::thread::spawn(move || {
        for raw in BufReader::new(err).split(b'\n').map_while(Result::ok) {
            let line = String::from_utf8_lossy(&raw).trim_end().to_string();
            if !line.is_empty() {
                let _ = tx.send(Heard::Said(line));
            }
        }
    });
    Ok(child)
}

// Until the samples end: rtl_sdr stops or is stopped, or the file has been played. started is
// told rtl_sdr's process id once it runs, so it can be ended from outside. The answer is, for the
// dongle, the FATAL code and the words for why it ended, which sdr_rx.py would print next; the
// caller prints them unless it ended the run itself. Err when it could not start.
pub fn run(tools: &Path, input: Input, id: &str, started: impl FnOnce(u32), out: &mut dyn FnMut(Out)) -> Result<Option<(u8, &'static str)>, String> {
    let gain = match &input {
        Input::Dongle { gain, .. } => gain.unwrap_or("auto"),
        Input::File { .. } => "auto",
    };
    let (rate, tuned_hz) = match input {
        Input::Dongle { .. } => (RATE, TUNED_HZ),
        Input::File { rate, tuned_hz, .. } => (rate, tuned_hz),
    };
    let mut front = FrontEnd::new(rate, tuned_hz)?;
    let hopper = lrfhss::Receiver::new(lrfhss::Config {
        rate,
        carrier_hz: CHANNEL_HZ as f64 - tuned_hz as f64,
        sync: lrfhss::SYNC,
    })?;
    let header = format!(
        "#DG,RX,v1,id={},f=915.0,bw=125.0,cr=7,sync=0x12,pre=8,kind=sdr,sfs={},mods=lora+lrfhss,gain={},fw={}",
        id,
        SFS.map(|sf| sf.to_string()).join("+"),
        gain,
        env!("CARGO_PKG_VERSION")
    );
    let began = Instant::now();
    let (tx, heard) = mpsc::channel();
    let live = matches!(input, Input::Dongle { .. });
    let (mut recorder, mut writer) = (None, None);
    let (mut reader, mut rtl): (Box<dyn Read + Send>, Option<Child>) = match input {
        Input::Dongle { gain, record } => {
            (recorder, writer) = record.map(|path| spawn_recorder(path, &tx)).transpose()?.unzip();
            let mut child = spawn_dongle(tools, gain, &tx)?;
            (Box::new(child.stdout.take().unwrap()), Some(child))
        }
        Input::File { path, .. } => {
            let f = std::fs::File::open(path).map_err(|e| format!("cannot read {}: {}", path.display(), e))?;
            (Box::new(f), None)
        }
    };
    let mut children = Vec::new();
    let mut queues = Vec::new();
    for sf in SFS {
        match spawn_decoder(tools, sf, &tx) {
            Ok((child, queue)) => {
                children.push(child);
                queues.push(queue);
            }
            Err(e) => {
                for c in rtl.iter_mut().chain(&mut children) {
                    let _ = c.kill();
                    let _ = c.wait();
                }
                return Err(e);
            }
        }
    }
    let hopping = spawn_hopper(hopper, &tx);
    if let Some(c) = &rtl {
        started(c.id());
    }

    let counts = Arc::new(Mutex::new(Counts::default()));
    // set by the reader: the samples have ended, so a decoder ending now is the end of the run; and a
    // decoder has stopped taking them
    let samples_ended = Arc::new(AtomicBool::new(false));
    let stalled = Arc::new(AtomicBool::new(false));
    std::thread::spawn({
        let (counts, samples_ended, stalled) = (counts.clone(), samples_ended.clone(), stalled.clone());
        move || {
            let mut full_since = vec![None; queues.len() + 1];
            let mut missed = 0;   // bytes the LR-FHSS decoder had no room for since the last it took
            loop {
                let mut raw = vec![0u8; rate as usize / 4];
                let n = fill(&mut reader, &mut raw) & !1;
                if n == 0 {
                    break;
                }
                raw.truncate(n);
                let (iq, clipped, floor) = front.push(&raw);
                let (iq, raw) = (Arc::new(iq), Arc::new(raw));
                if recorder.as_ref().is_some_and(|q| matches!(q.try_send(raw.clone()), Err(TrySendError::Full(_)))) {
                    let _ = tx.send(Heard::Recording(format!("the disk is too slow: {} samples are missing from the recording", n / 2)));
                }
                let mut lost = false;
                let hopping_full = hand(&hopping, live, (missed, raw));
                missed = if hopping_full { missed + n } else { 0 };
                let full = queues.iter().map(|q| hand(q, live, iq.clone())).chain([hopping_full]);
                for (full, since) in full.zip(&mut full_since) {
                    lost |= full;
                    if !full {
                        *since = None;
                    } else if since.get_or_insert_with(Instant::now).elapsed() >= STALLED {
                        stalled.store(true, Ordering::Relaxed);
                    }
                }
                let received = {
                    let mut c = counts.lock().unwrap();
                    c.first.get_or_insert_with(Instant::now);
                    c.received += n as u64 / 2;
                    if lost {
                        c.dropped += n as u64 / 2;
                    }
                    c.clipped += clipped as u64;
                    c.bytes += n as u64;
                    c.floors.push(floor);
                    c.received
                };
                // paced to real time, so the HB, the header and the app see what a dongle would give them
                if !live {
                    let ahead = received as f64 / rate as f64 - began.elapsed().as_secs_f64();
                    if ahead > 0.0 {
                        std::thread::sleep(Duration::from_secs_f64(ahead));
                    }
                }
            }
            samples_ended.store(true, Ordering::Relaxed);
        }
    });

    let (mut ok, mut errors) = (0u32, 0u32);
    let mut fatal: Option<(u8, &str)> = None;
    let mut open = SFS.len() + 1;
    let mut decoder_gone = false;
    let mut ended_at: Option<Instant> = None;
    let mut cut_off = false;
    let mut next_header = began;
    let mut next_hb = began;
    let heartbeat = |ok: u32, errors: u32, out: &mut dyn FnMut(Out)| {
        let mut c = counts.lock().unwrap();
        if let (true, Some(first)) = (live, c.first) {
            // rtl_sdr loses samples without saying so; count what the clock says should
            // have come, less half a second of buffering, and never let the count go down
            let late = (first.elapsed().as_secs_f64() - 0.5) * rate as f64 - c.received as f64;
            c.late = c.late.max(late.max(0.0) as u64);
        }
        let ovf = c.dropped + if live { c.late } else { 0 };
        out(Out::Line(format!("HB,{},{},{},ovf={},drop=0{}", began.elapsed().as_millis(), ok, errors, ovf, level_fields(&mut c))));
    };
    while open > 0 {
        // a decoder gone while the samples still come: end the whole run, so the app starts it again
        // instead of running deaf with rtl_sdr blocked on a pipe nobody reads
        if stalled.load(Ordering::Relaxed) && !decoder_gone {
            decoder_gone = true;
            for c in rtl.iter_mut().chain(&mut children) {
                let _ = c.kill();
            }
        }
        let now = Instant::now();
        // The decoders finish on the end of their stdin, which one that has hung never reads to. Not
        // for a recording, whose last seconds they may still be working on
        if live && samples_ended.load(Ordering::Relaxed) && !cut_off
            && now.duration_since(*ended_at.get_or_insert(now)) >= Duration::from_secs(5)
        {
            cut_off = true;
            out(Out::Said(String::from("a decoder did not finish after rtl_sdr ended, so it was stopped")));
            for c in &mut children {
                let _ = c.kill();
            }
        }
        // a hung LR-FHSS decoder is a thread, which nothing can end from outside: it is left behind
        if cut_off && ended_at.is_some_and(|t| now.duration_since(t) >= Duration::from_secs(7)) {
            break;
        }
        if now >= next_header {
            out(Out::Line(header.clone()));
            next_header = now + Duration::from_secs(30);
        }
        if now >= next_hb {
            heartbeat(ok, errors, out);
            next_hb = now + Duration::from_secs(5);
        }
        let line = match heard.recv_timeout(Duration::from_millis(500)) {
            Ok(Heard::Frame(sf, frame)) => match frame_line(sf, &frame) {
                Some(line) => line,
                None => {
                    out(Out::Said(format!("file_lora at SF{} printed what is not a frame: {}", sf, frame)));
                    continue;
                }
            },
            Ok(Heard::Hopped(p)) => hopped_line(&p),
            Ok(Heard::Warning(sf, code)) => format!("ERR,{},,,sf={}", code, sf),
            Ok(Heard::Ended(who, last)) => {
                open -= 1;
                if live && !samples_ended.load(Ordering::Relaxed) || stalled.load(Ordering::Relaxed) {
                    for text in last {
                        out(Out::Said(format!("{}: {}", who, text)));
                    }
                    if !decoder_gone {
                        decoder_gone = true;
                        for c in rtl.iter_mut().chain(&mut children) {
                            let _ = c.kill();
                        }
                    }
                }
                continue;
            }
            Ok(Heard::Said(text)) => {
                if fatal.is_none() {
                    fatal = DONGLE_FAILURES.iter().find(|(t, _, _)| text.contains(t)).map(|&(_, code, why)| (code, why));
                }
                out(Out::Said(format!("rtl_sdr: {}", text)));
                continue;
            }
            Ok(Heard::Recording(text)) => {
                out(Out::Said(text));
                continue;
            }
            Err(RecvTimeoutError::Timeout) => continue,
            Err(RecvTimeoutError::Disconnected) => break,
        };
        if line.starts_with("PKT") {
            ok += 1;
        } else {
            errors += 1;
        }
        out(Out::Line(line));
    }
    heartbeat(ok, errors, out);
    if let Some(w) = writer {
        let _ = w.join();
    }
    for mut c in children {
        let _ = c.wait();
    }
    let Some(mut rtl) = rtl.take() else {
        return Ok(None);
    };
    let _ = rtl.wait();
    // what rtl_sdr said on its way out can still be in the channel
    while let Ok(Heard::Said(text)) = heard.try_recv() {
        if fatal.is_none() {
            fatal = DONGLE_FAILURES.iter().find(|(t, _, _)| text.contains(t)).map(|&(_, code, why)| (code, why));
        }
        out(Out::Said(format!("rtl_sdr: {}", text)));
    }
    Ok(Some(match fatal {
        Some((3, _)) if without_winusb() => (3, ZADIG),
        Some(f) => f,
        None if decoder_gone => (1, DECODER_GONE),
        None => (1, "rtl_sdr stopped without saying why"),
    }))
}

const HELP: &str = "\
Usage: descent-ground sdr [--gain DB|auto] [--record FILE] [--tools DIR]
       descent-ground sdr --cu8 FILE [--rate N] [--tuned HZ] [--tools DIR]

Runs the built-in SDR on its own and prints its receiver lines (docs/sdr-receiver.md) on stdout,
what rtl_sdr says on stderr. --record also keeps what the dongle sends, 4 MB a second, in a new FILE.
--cu8 plays such a recording in real time instead of reading the dongle. Without --rate and --tuned it
is taken as made by --record: 2000000 samples a second, tuned to 915100000 Hz. One made by an app
before LR-FHSS wants --rate 1000000 --tuned 915250000.
--tools is a folder holding rtl_sdr and file_lora; without it the app's own are unpacked beside the
program, as when the page turns the SDR on.
";

fn number(option: &str, text: &str) -> Result<u32, String> {
    text.parse().map_err(|_| format!("{} wants a whole number, not {}", option, text))
}

pub fn cli(args: &[String]) -> i32 {
    let (mut gain, mut cu8, mut record, mut tools) = (None, None, None, None);
    let (mut rate, mut tuned_hz) = (None, None);
    let mut rest = args.iter();
    while let Some(a) = rest.next() {
        let mut value = || rest.next().cloned().ok_or_else(|| format!("{} wants a value after it", a));
        let got = match a.as_str() {
            "--gain" => value().and_then(|v| crate::command::a_gain(&v)).map(|v| gain = Some(v)),
            "--cu8" => value().map(|v| cu8 = Some(PathBuf::from(v))),
            "--record" => value().map(|v| record = Some(PathBuf::from(v))),
            "--rate" => value().and_then(|v| number(a, &v)).map(|v| rate = Some(v)),
            "--tuned" => value().and_then(|v| number(a, &v)).map(|v| tuned_hz = Some(v)),
            "--tools" => value().map(|v| tools = Some(PathBuf::from(v))),
            "-h" | "--help" => {
                print!("{}", HELP);
                return 0;
            }
            _ => Err(format!("{} is not an option of descent-ground sdr", a)),
        };
        if let Err(e) = got {
            eprintln!("{}", e);
            return 2;
        }
    }
    if if cu8.is_some() { record.is_some() } else { rate.is_some() || tuned_hz.is_some() } {
        eprintln!("--record is for the dongle, --rate and --tuned for a recording played with --cu8");
        return 2;
    }
    let home = std::env::var_os("HOME").or_else(|| std::env::var_os("USERPROFILE")).map(PathBuf::from);
    let Some(home) = home else {
        eprintln!("neither HOME nor USERPROFILE is set, so there is nowhere to keep the SDR's id");
        return 1;
    };
    let tools = match tools {
        Some(t) => t,
        None if carried() => {
            let exe = std::env::current_exe().unwrap();
            match unpack(&crate::opts::data_dir(exe.parent().unwrap(), Some(&home))) {
                Ok(t) => t,
                Err(e) => {
                    eprintln!("{}", e);
                    return 1;
                }
            }
        }
        None => {
            eprintln!("this build carries no SDR programs; name a folder holding rtl_sdr and file_lora with --tools");
            return 2;
        }
    };
    let id = match receiver_id(&home) {
        Ok(id) => id,
        Err(e) => {
            eprintln!("{}", e);
            return 1;
        }
    };
    let input = match &cu8 {
        Some(path) => Input::File { path, rate: rate.unwrap_or(RATE), tuned_hz: tuned_hz.unwrap_or(TUNED_HZ) },
        None => Input::Dongle { gain: gain.as_deref(), record: record.as_deref() },
    };
    let mut print = |o: Out| match o {
        Out::Line(l) => {
            let mut stdout = std::io::stdout().lock();
            let _ = writeln!(stdout, "{}", l).and_then(|()| stdout.flush());
        }
        Out::Said(t) => eprintln!("{}", t),
    };
    match run(&tools, input, &id, |_| {}, &mut print) {
        Ok(None) => 0,
        Ok(Some((code, why))) => {
            print(Out::Line(format!("#DG,FATAL,{}", code)));
            print(Out::Said(why.to_string()));
            1
        }
        Err(e) => {
            eprintln!("{}", e);
            1
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn tone(cycles_per_sample: f64, n: usize) -> Vec<u8> {
        (0..n)
            .flat_map(|k| {
                let p = 2.0 * std::f64::consts::PI * cycles_per_sample * k as f64;
                [(127.5 + 100.0 * p.cos()).round() as u8, (127.5 + 100.0 * p.sin()).round() as u8]
            })
            .collect()
    }

    fn power(out: &[u8]) -> f64 {
        let v: Vec<f32> = out.chunks_exact(4).map(|b| f32::from_le_bytes(b.try_into().unwrap())).collect();
        v.chunks_exact(2).skip(32).map(|p| (p[0] * p[0] + p[1] * p[1]) as f64).sum::<f64>() / (v.len() / 2 - 32) as f64
    }

    #[test]
    fn the_id_is_kept_and_a_damaged_file_gets_a_new_one() {
        let home = std::env::temp_dir().join(format!("dg-sdr-id-{}", std::process::id()));
        let id = receiver_id(&home).unwrap();
        assert_eq!(receiver_id(&home).unwrap(), id);
        std::fs::write(home.join(".config/descent/sdr_rx_id"), "\n").unwrap();
        let new = receiver_id(&home).unwrap();
        assert!(crate::receivers::an_id(&new).is_some(), "{:?}", new);
        assert_eq!(receiver_id(&home).unwrap(), new);
        let _ = std::fs::remove_dir_all(&home);
    }

    // The channel is below where the dongle is tuned: a tone in it comes through, the dongle's own spike
    // at the tuned centre does not.
    #[test]
    fn the_channel_comes_through_and_the_rest_is_cut() {
        for (rate, tuned_hz) in [(RATE, TUNED_HZ), (1_000_000, CHANNEL_HZ + 250_000), (2_000_000, CHANNEL_HZ + 400_000)] {
            let at = |hz: f64| (CHANNEL_HZ as f64 + hz - tuned_hz as f64) / rate as f64;
            let through = |cycles| power(&FrontEnd::new(rate, tuned_hz).unwrap().push(&tone(cycles, 80_000)).0);
            let (channel, centre) = (through(at(10e3)), through(0.0));
            assert!(channel > 0.5, "{}", channel);
            assert!(centre < channel * 2e-3, "{} against {}", centre, channel);
        }
    }

    #[test]
    fn the_output_does_not_depend_on_how_the_samples_are_chunked() {
        let raw = tone(-0.034, 10_001);
        let (whole, clipped, _) = FrontEnd::new(RATE, TUNED_HZ).unwrap().push(&raw);
        let mut parts = FrontEnd::new(RATE, TUNED_HZ).unwrap();
        let mut pieces = Vec::new();
        for piece in [&raw[..2 * 7], &raw[2 * 7..2 * 5003], &raw[2 * 5003..]] {
            pieces.extend(parts.push(piece).0);
        }
        assert_eq!(whole.len(), (10_001 + 7) / 8 * 8);
        assert_eq!(whole, pieces);
        assert_eq!(clipped, 0);
    }

    #[test]
    fn the_filter_sums_to_one_and_is_symmetric() {
        let t = lowpass(75e3, 2e6, 128);
        assert!((t.iter().map(|&v| v as f64).sum::<f64>() - 1.0).abs() < 1e-6);
        assert!((0..128).all(|i| (t[i] - t[127 - i]).abs() < 1e-7));
    }

    #[test]
    fn frames_become_the_lines_sdr_rx_prints() {
        let good = r#"{"packet":"AAEC/w==","len":4,"snr_db":8.4,"crc_present":true,"crc_valid":true,"cfo_hz":-702.5}"#;
        assert_eq!(frame_line(12, good).unwrap(), "PKT,4,000102FF,,8.40,-702,sf=12");
        let bad = r#"{"packet":"AAEC","len":3,"snr_db":-4.0,"crc_present":true,"crc_valid":false,"cfo_hz":1.5}"#;
        assert_eq!(frame_line(10, bad).unwrap(), "ERR,-7,,-4.00,sf=10,hex=000102");
        let none = r#"{"packet":"AA==","len":1,"snr_db":1.0,"crc_present":false,"crc_valid":null,"cfo_hz":0.0}"#;
        assert_eq!(frame_line(11, none).unwrap(), "ERR,-1,,1.00,sf=11,hex=00");
        assert_eq!(frame_line(11, "decoder says hello"), None);
    }

    #[test]
    fn an_lr_fhss_packet_becomes_a_line_without_a_factor() {
        let payload = decode::hex_to_bytes("000000000000000098BDFFFF60170000FEFF030000000000FFFFFFFFEEFF9FFDEDFDA40340011B805803770B4D2758109E0009586F5CD2").unwrap();
        let header = lrfhss::Header { length: 55, coding: lrfhss::Coding(1), narrow: true, bandwidth: 6, hop_id: 256, left: 2 };
        let lead = lrfhss::Packet { at: 0, header, payload, crc_ok: true, snr_db: 31.5, off_hz: -628.1, lost: 1 };
        let line = hopped_line(&lead);
        assert!(line.starts_with("PKT,55,000000000000000098BD"), "{}", line);
        assert!(line.ends_with("5CD2,,31.50,-628,mod=lrfhss,cr=2/3,grid=3.9,hop=256,lost=1"), "{}", line);

        // board 9 sends 25 steps of 488.28 Hz below the plan on the wide preset, which is no error
        let wide = lrfhss::Header { coding: lrfhss::Coding(3), narrow: false, bandwidth: 8, hop_id: 137, ..header };
        let ours = lrfhss::Packet { header: wide, off_hz: -25.0 * 488.28125 + 1200.0, ..lead.clone() };
        assert!(hopped_line(&ours).ends_with(",,31.50,1200,mod=lrfhss,cr=1/3,grid=25.4,hop=137,lost=1"), "{}", hopped_line(&ours));
        let without = lrfhss::Packet { off_hz: 1200.0, ..ours.clone() };
        assert!(hopped_line(&without).contains(",1200,mod=lrfhss"), "{}", hopped_line(&without));

        let bad = lrfhss::Packet { payload: vec![0, 255], crc_ok: false, ..lead };
        assert_eq!(hopped_line(&bad), "ERR,-7,,31.50,mod=lrfhss,cr=2/3,grid=3.9,hop=256,lost=1,hex=00FF");
    }

    #[cfg(unix)]
    fn stand_ins(what: &str, rtl_sdr: &str, file_lora: &str) -> PathBuf {
        use std::os::unix::fs::PermissionsExt;
        let tools = std::env::temp_dir().join(format!("dg-sdr-{}-{}", what, std::process::id()));
        let _ = std::fs::remove_dir_all(&tools);
        std::fs::create_dir_all(&tools).unwrap();
        for (name, text) in [("rtl_sdr", rtl_sdr), ("file_lora", file_lora)] {
            std::fs::write(tools.join(name), text).unwrap();
            std::fs::set_permissions(tools.join(name), std::fs::Permissions::from_mode(0o755)).unwrap();
        }
        tools
    }

    // Stand-ins: rtl_sdr streams zeros at about the real rate, and every file_lora takes its samples
    // but SF10's, which says why and exits
    #[cfg(unix)]
    #[test]
    fn a_decoder_that_dies_ends_the_run_with_its_last_words() {
        let tools = stand_ins(
            "dies",
            "#!/bin/sh\nwhile :; do head -c 262144 /dev/zero || exit; sleep 0.13; done\n",
            "#!/bin/sh\ncase \"$*\" in \"-s 10 \"*) echo 'std::bad_alloc' >&2; sleep 0.3; exit 1;; esac\nexec cat >/dev/null\n",
        );
        let began = Instant::now();
        let mut said = Vec::new();
        let ran = run(&tools, Input::Dongle { gain: None, record: None }, "T", |_| {}, &mut |o| {
            if let Out::Said(text) = o {
                said.push(text);
            }
        });
        assert_eq!(ran, Ok(Some((1, DECODER_GONE))));
        assert!(began.elapsed() < Duration::from_secs(5), "took {:?}", began.elapsed());
        assert!(said.contains(&String::from("file_lora at SF10: std::bad_alloc")), "{:?}", said);
        std::fs::remove_dir_all(&tools).unwrap();
    }

    // SF10's stand-in takes no samples and never ends, and rtl_sdr ends before the queue has been
    // full long enough to say so
    #[cfg(unix)]
    #[test]
    fn a_hung_decoder_does_not_hold_the_run_open_once_rtl_sdr_has_ended() {
        let tools = stand_ins(
            "hangs",
            "#!/bin/sh\nfor i in 1 2 3 4 5 6; do head -c 262144 /dev/zero; sleep 0.13; done\necho 'Library error -5' >&2\n",
            "#!/bin/sh\ncase \"$*\" in \"-s 10 \"*) exec sleep 20;; esac\nexec cat >/dev/null\n",
        );
        let began = Instant::now();
        let ran = run(&tools, Input::Dongle { gain: None, record: None }, "T", |_| {}, &mut |_| {});
        assert_eq!(ran, Ok(Some((4, GONE))));
        assert!(began.elapsed() < Duration::from_secs(12), "took {:?}", began.elapsed());
        std::fs::remove_dir_all(&tools).unwrap();
    }

    #[test]
    fn a_bundle_unpacks_once_and_replaces_the_one_before() {
        let parent = std::env::temp_dir().join(format!("dg-sdr-unpack-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&parent);
        let old = unpack_into(&parent, "aaaa", &[("rtl_sdr", true, b"old")]).unwrap();
        let files: &[(&str, bool, &[u8])] = &[("rtl_sdr", true, b"new"), ("THIRD_PARTY/SOURCES.txt", false, b"where")];
        let new = unpack_into(&parent, "bbbb", files).unwrap();
        assert!(!old.exists());
        assert_eq!(std::fs::read(new.join("THIRD_PARTY").join("SOURCES.txt")).unwrap(), b"where");
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            assert_eq!(std::fs::metadata(new.join("rtl_sdr")).unwrap().permissions().mode() & 0o111, 0o111);
        }
        std::fs::write(new.join("rtl_sdr"), b"kept").unwrap();
        unpack_into(&parent, "bbbb", files).unwrap();
        assert_eq!(std::fs::read(new.join("rtl_sdr")).unwrap(), b"kept", "a folder already there is used as it is");
        assert_eq!(std::fs::read_dir(&parent).unwrap().count(), 1);
        std::fs::remove_dir_all(&parent).unwrap();
    }
}
