// A log opened for replay. Each has its own Model and its own sockets, so nothing done to
// it reaches the live fleet or the live stream. It plays as app.js played one: every
// 100 ms the clock goes on 100 ms times the speed and every line up to it is fed in.
// Opening one reads it to the end, as Open log did, so the page shows the whole log
// until it is asked to seek or play.
use std::collections::{HashMap, HashSet};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use crate::decode::js_num;
use crate::json::esc;
use crate::lines::{log_events, merge_files, parse_line, Kind, LogLine};
use crate::stream::{Model, ModelSettings, Stream};
use crate::ws::Socket;

pub const TICK_MS: u64 = 100;
// A replay nobody is watching or asking about is let go after this
pub const IDLE: Duration = Duration::from_secs(30 * 60);
// Uploads bigger than this are refused. The largest log in ~/DeSCENT is a few MB.
pub const MAX_BYTES: usize = 256 * 1024 * 1024;

pub struct Line {
    pub t: f64,
    pub rx: String,
    pub text: String,
}

struct Play {
    pos: usize,
    clock: f64,
    playing: bool,
    speed: f64,
    // Copies of the model along the way, so a seek back starts from the nearest one
    // instead of the start of the log (app.js checks)
    checks: Vec<(usize, Model)>,
    touched: Instant,
}

pub struct Replay {
    pub id: String,
    pub names: Vec<String>,
    files: Vec<Vec<u8>>,
    pub lines: Vec<Line>,
    every: usize,
    pub stream: Stream,
    play: Mutex<Play>,
}

// Midnight today, local: what the page dated a file with no times of its own from
pub fn local_midnight_ms() -> f64 {
    use chrono::{Local, TimeZone};
    let today = Local::now().date_naive().and_hms_opt(0, 0, 0).unwrap();
    Local.from_local_datetime(&today).earliest().map(|d| d.timestamp_millis() as f64).unwrap_or(0.0)
}

// What one key stood for in the files read so far
struct Heard {
    key: String,
    name: String,
    ids: Vec<String>,
    from_chip: bool,
    spans: Vec<(f64, f64)>,
}

impl Heard {
    // The app starts a new log now and then, so a key can go on in the next file. Without an id
    // on both sides, two files that ran at the same time are from two computers.
    fn goes_on_in(&self, next: &Heard) -> bool {
        if self.key != next.key || self.from_chip || next.from_chip {
            return false;
        }
        if !self.ids.is_empty() && !next.ids.is_empty() {
            return self.ids.iter().any(|id| next.ids.contains(id));
        }
        let (from, to) = next.spans[0];
        self.spans.iter().all(|s| to < s.0 || s.1 < from)
    }
}

// The keys are a computer's own, or a board's own in a log off its flash, so one that means
// something else in another file gets a number there: rx1, rx1-2
fn separate_receivers(files: &mut [Vec<LogLine>]) {
    if files.len() < 2 {
        return;
    }
    let mut heard: Vec<Heard> = Vec::new();
    for file in files {
        let mut here: Vec<Heard> = Vec::new();
        for l in file.iter() {
            let i = here.iter().position(|h| h.key == l.rx).unwrap_or_else(|| {
                here.push(Heard { key: l.rx.clone(), name: l.rx.clone(), ids: Vec::new(), from_chip: false, spans: vec![(l.t, l.t)] });
                here.len() - 1
            });
            let h = &mut here[i];
            h.spans[0] = (h.spans[0].0.min(l.t), h.spans[0].1.max(l.t));
            match parse_line(l.text).kind {
                Kind::Device { kind: "rxinfo", info, .. } => {
                    h.ids.extend(info.into_iter().filter(|(k, v)| k == "id" && !v.is_empty()).map(|(_, v)| v));
                }
                Kind::Device { kind: "source", .. } => h.from_chip = true,
                _ => {}
            }
        }
        let mut names = HashMap::new();
        for mut h in here {
            let key = h.key.clone();
            let same = match heard.iter().position(|o| o.goes_on_in(&h)) {
                Some(i) => {
                    heard[i].ids.append(&mut h.ids);
                    heard[i].spans.append(&mut h.spans);
                    &heard[i]
                }
                None => {
                    let mut n = 1;
                    while heard.iter().any(|o| o.name == h.name) {
                        n += 1;
                        h.name = format!("{}-{}", key, n);
                    }
                    heard.push(h);
                    &heard[heard.len() - 1]
                }
            };
            names.insert(key, same.name.clone());
        }
        for l in file {
            l.rx.clone_from(&names[&l.rx]);
        }
    }
}

// Every file's lines merged by time, as recorder.js mergeFiles did
pub fn read_lines(files: &[(String, Vec<u8>)], base_ms: f64) -> Vec<Line> {
    let texts: Vec<(String, String)> =
        files.iter().map(|(n, b)| (n.clone(), String::from_utf8_lossy(b).into_owned())).collect();
    let mut parsed: Vec<Vec<LogLine>> = texts.iter().map(|(n, c)| log_events(c, n, base_ms)).collect();
    separate_receivers(&mut parsed);
    merge_files(parsed).into_iter().map(|l| Line { t: l.t, rx: l.rx, text: l.text.to_string() }).collect()
}

// The keys that never sent a line a receiver sends. A console prints the start of its packets
// too, but not a whole one, except the first firmware's, whose log is worth its rows.
fn consoles(lines: &[Line]) -> HashSet<String> {
    let mut keys: HashSet<String> = lines.iter().map(|l| l.rx.clone()).collect();
    for l in lines {
        if keys.contains(&l.rx) && !matches!(parse_line(&l.text).kind, Kind::Other | Kind::Empty) {
            keys.remove(&l.rx);
        }
    }
    keys
}

impl Replay {
    pub fn new(id: String, files: Vec<(String, Vec<u8>)>, settings: ModelSettings, base_ms: f64) -> Result<Replay, String> {
        let lines = read_lines(&files, base_ms);
        let names: Vec<String> = files.iter().map(|(n, _)| n.clone()).collect();
        if lines.is_empty() {
            return Err(format!("no lines found in {}", names.join(", ")));
        }
        let mut model = Model::new(settings, f64::INFINITY);
        model.set_consoles(consoles(&lines));
        let every = 250.max(lines.len().div_ceil(12));
        let r = Replay {
            id,
            names,
            files: files.into_iter().map(|(_, b)| b).collect(),
            every,
            stream: Stream::new(model),
            play: Mutex::new(Play { pos: 0, clock: 0.0, playing: false, speed: 60.0, checks: Vec::new(), touched: Instant::now() }),
            lines,
        };
        {
            let mut p = r.play.lock().unwrap();
            r.feed_quietly(&mut p, r.lines.len());
        }
        Ok(r)
    }

    fn clock_at(&self, pos: usize) -> f64 {
        if pos > 0 { self.lines[pos - 1].t } else { self.lines[0].t }
    }

    fn feed_quietly(&self, p: &mut Play, to: usize) {
        self.stream.with(|m| {
            while p.pos < to {
                let l = &self.lines[p.pos];
                m.line(&l.rx, l.t, &l.text, false, false);
                p.pos += 1;
                if p.pos % self.every == 0 && !p.checks.iter().any(|c| c.0 == p.pos) {
                    p.checks.push((p.pos, m.clone()));
                }
            }
        });
        p.clock = self.clock_at(p.pos);
    }

    fn seek_locked(&self, p: &mut Play, to: usize) {
        let to = to.min(self.lines.len());
        let from = p.checks.iter().filter(|c| c.0 <= to).max_by_key(|c| c.0).map(|c| (c.0, c.1.clone()));
        // A copy keeps the settings it was taken under; the ones in force now win
        let now = self.stream.with(|m| m.settings.clone());
        let restore = |m: Model| {
            self.stream.with(|cur| {
                *cur = m;
                if cur.settings != now {
                    cur.set_settings(now.clone(), 0.0);
                }
            })
        };
        match from {
            Some((at, m)) if at > p.pos || to < p.pos => {
                restore(m);
                p.pos = at;
            }
            None if to < p.pos => {
                let m = self.stream.with(|cur| cur.fresh());
                restore(m);
                p.pos = 0;
            }
            _ => {}
        }
        self.feed_quietly(p, to);
        self.stream.resnap(p.clock);
    }

    pub fn touch(&self) {
        self.play.lock().unwrap().touched = Instant::now();
    }

    pub fn seek(&self, to: usize) {
        let mut p = self.play.lock().unwrap();
        p.touched = Instant::now();
        p.playing = false;
        self.seek_locked(&mut p, to);
    }

    pub fn set_playing(&self, on: bool) {
        let mut p = self.play.lock().unwrap();
        p.touched = Instant::now();
        if on && p.pos >= self.lines.len() {
            self.seek_locked(&mut p, 0);
        }
        p.playing = on;
    }

    pub fn set_speed(&self, speed: f64) -> Result<(), String> {
        if !(speed.is_finite() && speed > 0.0) {
            return Err("speed has to be a number above 0".into());
        }
        let mut p = self.play.lock().unwrap();
        p.touched = Instant::now();
        p.speed = speed;
        Ok(())
    }

    // One tick of a playing replay: the lines up to the new clock, sent as they go, then
    // whatever went stale or lost by that clock
    pub fn step(&self) {
        let mut p = self.play.lock().unwrap();
        if !p.playing {
            return;
        }
        p.clock += TICK_MS as f64 * p.speed;
        while p.pos < self.lines.len() && self.lines[p.pos].t <= p.clock {
            let l = &self.lines[p.pos];
            self.stream.line(&l.rx, l.t, &l.text, false);
            p.pos += 1;
            if p.pos % self.every == 0 && !p.checks.iter().any(|c| c.0 == p.pos) {
                let (pos, m) = (p.pos, self.stream.with(|m| m.clone()));
                p.checks.push((pos, m));
            }
        }
        // app.js left the clock where the last tick put it, up to 100 ms times the speed
        // past the log, and judged stale and lost there. At the end it stops at the last line.
        if p.pos >= self.lines.len() {
            p.playing = false;
            p.clock = p.clock.min(self.clock_at(p.pos));
        }
        let clock = p.clock;
        self.stream.tick(clock);
    }

    pub fn connect(&self, socket: Socket) {
        let p = self.play.lock().unwrap();
        self.stream.connect(socket, p.clock);
    }

    pub fn state_json(&self) -> String {
        let mut p = self.play.lock().unwrap();
        p.touched = Instant::now();
        let packets = self.stream.with(|m| m.packets());
        let names: Vec<String> = self.names.iter().map(|n| format!("\"{}\"", esc(n))).collect();
        format!(
            "{{\"id\":\"{}\",\"position\":{},\"lines\":{},\"packets\":{},\"from\":{},\"t\":{},\"playing\":{},\"speed\":{},\"names\":[{}]}}",
            esc(&self.id),
            p.pos,
            self.lines.len(),
            packets,
            js_num(self.lines[0].t),
            js_num(p.clock),
            p.playing,
            js_num(p.speed),
            names.join(",")
        )
    }

    pub fn set_settings(&self, s: ModelSettings) {
        let p = self.play.lock().unwrap();
        self.stream.set_settings(s, p.clock);
    }

    pub fn csv(&self) -> String {
        crate::csv::to_csv(self.lines.iter().map(|l| (l.t, l.rx.as_str(), l.text.as_str())))
    }

    // The file as it came for one file; several are merged into one log in the app's own
    // format, which opens again as the same replay
    pub fn log(&self) -> Vec<u8> {
        if self.files.len() == 1 {
            return self.files[0].clone();
        }
        let mut out = String::from("# descent-ground log v1 merged from ");
        out.push_str(&self.names.join(", "));
        out.push('\n');
        for l in &self.lines {
            out.push_str(&format!("{}\t{}\t{}\n", js_num(l.t), l.rx, l.text));
        }
        out.into_bytes()
    }

    fn idle(&self) -> bool {
        let p = self.play.lock().unwrap();
        self.stream.out.count() == 0 && p.touched.elapsed() > IDLE
    }

    fn close(&self) {
        self.stream.out.close_all();
    }
}

pub struct Replays {
    open: Mutex<HashMap<String, Arc<Replay>>>,
    next: AtomicU64,
}

pub type Shared = Arc<Replays>;

impl Replays {
    // With the thread that plays them and lets idle ones go
    pub fn start() -> Shared {
        let r = Arc::new(Replays { open: Mutex::new(HashMap::new()), next: AtomicU64::new(1) });
        let run = r.clone();
        std::thread::spawn(move || loop {
            std::thread::sleep(Duration::from_millis(TICK_MS));
            run.tick();
        });
        r
    }

    #[cfg(test)]
    pub fn idle_only() -> Shared {
        Arc::new(Replays { open: Mutex::new(HashMap::new()), next: AtomicU64::new(1) })
    }

    pub fn tick(&self) {
        let all: Vec<Arc<Replay>> = self.open.lock().unwrap().values().cloned().collect();
        for r in all {
            if r.idle() {
                self.close(&r.id);
            } else {
                r.step();
            }
        }
    }

    pub fn open(&self, files: Vec<(String, Vec<u8>)>, settings: ModelSettings, base_ms: f64) -> Result<Arc<Replay>, String> {
        let id = self.next.fetch_add(1, Ordering::Relaxed).to_string();
        let r = Arc::new(Replay::new(id.clone(), files, settings, base_ms)?);
        self.open.lock().unwrap().insert(id, r.clone());
        Ok(r)
    }

    pub fn get(&self, id: &str) -> Option<Arc<Replay>> {
        self.open.lock().unwrap().get(id).cloned()
    }

    pub fn close(&self, id: &str) -> bool {
        let r = self.open.lock().unwrap().remove(id);
        if let Some(r) = &r {
            r.close();
        }
        r.is_some()
    }

    pub fn all(&self) -> Vec<Arc<Replay>> {
        self.open.lock().unwrap().values().cloned().collect()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    // Every computer calls its first T-Beam rx1
    #[test]
    fn a_key_two_files_share_is_one_receiver_only_when_it_is_one() {
        let opened = |files: &[&str]| -> Vec<String> {
            let files: Vec<(String, Vec<u8>)> = files
                .iter()
                .enumerate()
                .map(|(i, l)| (format!("{}.log", i), format!("# descent-ground log v1 started x\n{}", l).into_bytes()))
                .collect();
            read_lines(&files, 0.0).into_iter().map(|l| format!("{} {}", l.rx, l.t)).collect()
        };
        let (a, b) = ("#DG,RX,v1,id=72E53C,sf=12", "#DG,RX,v1,id=73C434,sf=12");
        // two T-Beams, one after the other
        assert_eq!(opened(&[&format!("1\trx1\t{}\n", a), &format!("2\trx1\t{}\n", b)]), ["rx1 1", "rx1-2 2"]);
        // one log and the one the app went on in
        assert_eq!(opened(&[&format!("1\trx1\t{}\n2\trx1\tx\n", a), &format!("3\trx1\t{}\n", a)]), ["rx1 1", "rx1 2", "rx1 3"]);
        // no header: only two computers can have written at the same time
        assert_eq!(opened(&["1\trx1\tx\n2\trx1\tx\n", "3\trx1\tx\n"]), ["rx1 1", "rx1 2", "rx1 3"]);
        assert_eq!(opened(&["1\trx1\tx\n3\trx1\tx\n", "2\trx1\tx\n"]), ["rx1 1", "rx1-2 2", "rx1 3"]);
        // one of the files a saved merge, with a rx1-2 of its own
        assert_eq!(
            opened(&[&format!("1\trx1\t{}\n2\trx1-2\t{}\n", a, b), "3\trx1\t#DG,RX,v1,id=0A0B0C,sf=12\n"]),
            ["rx1 1", "rx1-2 2", "rx1-3 3"]
        );
        // the logs pulled off two boards
        let src = |t: u32, n: u32| format!("{}\tflash-boot3\t#DG,SRC,v1,kind=flash,boot=3,packets={}\n", t, n);
        assert_eq!(opened(&[&src(1, 40), &src(2, 50)]), ["flash-boot3 1", "flash-boot3-2 2"]);
    }

    #[test]
    fn a_console_in_a_log_is_no_receiver_wherever_the_replay_is() {
        let hex = "1D 00 09 53 6F 2A 2A 00 ".repeat(7);
        let log = [
            "# descent-ground log v1 started x",
            "1\trx1\tI BOOT 0 c0: start log=4 mhz=915.000",
            "2\trx2\t\u{fffd}noise before its header",
            "3\trx1\t1D 00 09 53 6F 2A 2A",
            "4\trx2\t#DG,RX,v1,id=72E53C,sf=12",
            // a console of the first firmware, whose packets came in this way only
            &format!("5\trx3\t{}", &hex[..55 * 3 - 1]),
        ]
        .join("\n");
        let r = Replay::new("1".into(), vec![("a.log".into(), log.into_bytes())], ModelSettings::default(), 0.0).unwrap();
        let receivers = || r.stream.with(|m| m.fleet.receivers(0.0).iter().map(|r| r.key.clone()).collect::<Vec<_>>());
        assert_eq!(receivers(), ["rx2", "rx3"]);
        r.seek(0);
        r.seek(3);
        assert_eq!(receivers(), ["rx2"]);
    }
}
