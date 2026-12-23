// The dashboard, and the few calls it makes back. Bound to 127.0.0.1 only: this is
// the operator's own laptop, not a service.
use crate::json::{esc, int_field};
use crate::logfile::Log;
use crate::serial::{Board, Hub, PortInfo};
use crate::ws::{Broadcast, Socket};
use crate::{assets, flash, logfile, urlfile};
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex};
use std::time::Duration;
use tiny_http::{Header, Request, Response, Server};
use tungstenite::protocol::Role;

// Fixed, not ephemeral: the dashboard keeps its settings in localStorage and its
// crash autosave in IndexedDB, and the browser keys both to the origin. A new port
// every launch would hand the operator a blank dashboard and no recovered session.
pub const FIRST_PORT: u16 = 8765;
pub const LAST_PORT: u16 = 8774;

// rxId is the id a receiver prints in its header line, null until one has arrived. rxKind is
// sdr for a program the app starts (command.rs), whose port is its command line and usb empty.
// rxName is what the board says it is called, rxFw the firmware it says it runs (1.2.1
// was the first to say), and the last name is what this computer calls that id. A board already has a "name", the one kept against its USB serial, so
// in "boards" the name kept against the id is "rxLocalName".
// role is receiver, console (a ChipSat's) or unknown, and a board can also be the
// flight-controller. csid is the board a console last said it is. A board's error is why it
// is not being read when it should be.
pub fn ports_json(ports: &[PortInfo], boards: &[Board], log: Option<&str>) -> String {
    let or_null = |v: Option<&String>| match v {
        Some(s) => format!("\"{}\"", esc(s)),
        None => String::from("null"),
    };
    let csid = |c: Option<u8>| c.map(|c| c.to_string()).unwrap_or_else(|| String::from("null"));
    let items: Vec<String> = ports
        .iter()
        .map(|p| {
            format!(
                "{{\"key\":\"{}\",\"port\":\"{}\",\"usb\":\"{}\",\"status\":\"{}\",\"error\":{},\"rxId\":{},\"rxName\":{},\"rxFw\":{},\"rxKind\":{},\"name\":{},\"role\":\"{}\",\"csid\":{}}}",
                esc(&p.key),
                esc(&p.port),
                esc(&p.usb),
                esc(&p.status),
                or_null(p.error.as_ref()),
                or_null(p.rx_id.as_ref()),
                or_null(p.rx_name.as_ref()),
                or_null(p.rx_fw.as_ref()),
                or_null(p.rx_kind.as_ref()),
                or_null(p.name.as_ref()),
                p.role.as_str(),
                csid(p.csid),
            )
        })
        .collect();
    let rest: Vec<String> = boards
        .iter()
        .map(|b| {
            let read = ports.iter().find(|p| p.port == b.port);
            format!(
                "{{\"port\":\"{}\",\"usb\":\"{}\",\"label\":\"{}\",\"serial\":\"{}\",\"state\":\"{}\",\"name\":\"{}\",\"rxId\":{},\"rxName\":{},\"rxFw\":{},\"rxLocalName\":{},\"role\":\"{}\",\"csid\":{},\"error\":{}}}",
                esc(&b.port),
                esc(&b.usb),
                esc(&b.label),
                esc(&b.serial),
                esc(&b.state),
                esc(&b.name),
                or_null(read.and_then(|p| p.rx_id.as_ref())),
                or_null(read.and_then(|p| p.rx_name.as_ref())),
                or_null(read.and_then(|p| p.rx_fw.as_ref())),
                or_null(read.and_then(|p| p.name.as_ref())),
                // a board being read has its role from the port, which has heard it since the last scan
                read.map(|p| p.role.as_str()).unwrap_or(b.role),
                csid(read.and_then(|p| p.csid)),
                if b.error.is_empty() { String::from("null") } else { format!("\"{}\"", esc(&b.error)) },
            )
        })
        .collect();
    format!(
        "{{\"ports\":[{}],\"boards\":[{}],\"log\":{}}}",
        items.join(","),
        rest.join(","),
        match log {
            Some(l) => format!("\"{}\"", esc(l)),
            None => String::from("null"),
        }
    )
}

// Every program the app starts (command.rs), each with what the live fleet counted for it.
// sdrLine is whether descent-ground.conf has an sdr = line, so the page can say how to add one.
fn programs_json(ctx: &Ctx) -> String {
    let items: Vec<String> = ctx
        .programs
        .iter()
        .map(|p| {
            let stats = ctx.live.with(|m| m.fleet.receivers(0.0).iter().find(|r| r.key == p.key()).map(|r| r.sdr_json()));
            let own = p.json();
            format!("{},\"stats\":{}}}", &own[..own.len() - 1], stats.as_deref().unwrap_or("null"))
        })
        .collect();
    format!(
        "{{\"sdrLine\":{},\"programs\":[{}]}}",
        ctx.programs.iter().any(|p| p.key() == crate::command::SDR_KEY),
        items.join(",")
    )
}

// What a launcher polls to know we are up. Built from numbers rather than read off a
// running server, so it can be checked without one.
// Whether the program file has been written since this copy of it started. Every build
// says the same version, and building again does nothing to a copy that is already
// running, so without this an operator can test a fix for an hour on a build from before
// it. A file that has gone, or cannot be asked, is not known to be newer.
pub fn newer_on_disk(started: std::time::SystemTime, modified: Option<std::time::SystemTime>) -> bool {
    modified.map(|m| m > started).unwrap_or(false)
}

pub fn health_json(version: &str, port: u16, log: Option<&str>, boards: usize, receivers: usize, built: u64, newer: bool, fsw: bool) -> String {
    // The dump firmware has no version of its own and does change, so the build says
    // which copy it is carrying rather than leaving a stale one to be guessed at. The id
    // is the first 16 characters of the image's sha256, which the flight repo publishes
    // in full. The flight images are listed the same way, each with the module it is for.
    let flight = crate::flight::carried();
    format!(
        "{{\"ok\":true,\"version\":\"{}\",\"built\":{},\"newerOnDisk\":{},\"port\":{},\"dumpFirmware\":\"{}\",\"flightImages\":{},\"flightBuild\":{},\"fswTree\":{},\"log\":{},\"boards\":{},\"receivers\":{}}}",
        esc(version),
        built,
        newer,
        port,
        esc(crate::flash::CHIPSAT_DUMP_ID),
        flight.images_json(),
        flight.build_json(),
        fsw,
        match log {
            Some(l) => format!("\"{}\"", esc(l)),
            None => String::from("null"),
        },
        boards,
        receivers
    )
}

fn header(name: &str, value: &str) -> Header {
    Header::from_bytes(name.as_bytes(), value.as_bytes()).expect("static header")
}

// Try our ports in order. A bind that fails on a port where our own /api/ports
// answers means a second double-click, which the caller turns into "open the
// browser at the one already running".
pub enum Bound {
    Ours(Server, u16),
    AlreadyRunning(String, u16),   // where it answers
}

// A port that was asked for is the only one tried: a script that said 8900 and quietly
// got 8765 has no way to notice. Our own copy already on it is still worth reporting as
// that rather than as a failure.
//
// host is 0.0.0.0, every interface, unless --host says otherwise (the user's choice,
// 2026-12-19, knowing the cost): this app flashes boards and writes files, so anything on the
// network that can reach it can do both without asking. --host 127.0.0.1 keeps it to this machine.
pub fn bind(dir: &Path, host: &str, want: Option<u16>) -> Result<Bound, String> {
    // A copy on one address leaves its port free on the others
    if let Some((h, port)) = urlfile::address(dir).filter(|(h, _)| is_here(h)) {
        if want.map_or((FIRST_PORT..=LAST_PORT).contains(&port), |w| w == port) && ours_is_listening(&h, port) {
            return Ok(Bound::AlreadyRunning(h, port));
        }
    }
    let here = crate::opts::url_host(host);
    if let Some(port) = want {
        return match Server::http((host, port)) {
            Ok(s) => Ok(Bound::Ours(s, port)),
            Err(e) => {
                if ours_is_listening(&here, port) {
                    Ok(Bound::AlreadyRunning(here, port))
                } else {
                    Err(format!("port {} is taken: {}", port, e))
                }
            }
        };
    }
    let mut last = String::new();
    for port in FIRST_PORT..=LAST_PORT {
        match Server::http((host, port)) {
            Ok(s) => return Ok(Bound::Ours(s, port)),
            Err(e) => {
                last = e.to_string();
                if ours_is_listening(&here, port) {
                    return Ok(Bound::AlreadyRunning(here, port));
                }
            }
        }
    }
    Err(last)
}

// Whether this computer still has the address. A kill leaves the url file behind, and on another
// network the address in it is nobody's, or another computer's with its own copy running
fn is_here(host: &str) -> bool {
    std::net::TcpListener::bind(format!("{}:0", host)).is_ok()
}

// One request, one answer, from outside the running app. HTTP/1.0 so the other end
// closes and the read ends.
fn ask(host: &str, port: u16, request: &str) -> Option<String> {
    use std::io::{Read, Write};
    let mut s = std::net::TcpStream::connect(format!("{}:{}", host, port)).ok()?;
    let _ = s.set_read_timeout(Some(Duration::from_millis(500)));
    s.write_all(request.as_bytes()).ok()?;
    let mut buf = String::new();
    let _ = s.take(2048).read_to_string(&mut buf);
    Some(buf)
}

fn ours_is_listening(host: &str, port: u16) -> bool {
    match ask(host, port, "GET /api/ports HTTP/1.0\r\n\r\n") {
        Some(buf) => buf.contains("\"ports\""),
        None => false,
    }
}

fn health_answers(host: &str, port: u16) -> bool {
    match ask(host, port, "GET /api/health HTTP/1.0\r\n\r\n") {
        Some(buf) => buf.contains("\"receivers\":"),
        None => false,
    }
}

// Where the running copy is, for --stop. The url file names the address when one was
// written, and our ports are walked on host when it was not. Either way it has to answer
// /api/health first: a kill leaves the file behind, and an older build answers
// /api/ports without knowing how to stop.
pub fn running_port(dir: &Path, host: &str, want: Option<u16>) -> Option<(String, u16)> {
    let here = crate::opts::url_host(host);
    let written = urlfile::address(dir).filter(|(h, p)| is_here(h) && want.is_none_or(|w| w == *p));
    let ports = want.map_or(FIRST_PORT..=LAST_PORT, |w| w..=w);
    written.into_iter().chain(ports.map(|p| (here.clone(), p))).find(|(h, p)| health_answers(h, *p))
}

// Ask, then wait for the port to go quiet. "It said yes" is not "it is gone", and a
// script that starts another copy straight after needs the port free.
pub fn quit(host: &str, port: u16) -> Result<(), String> {
    let mut answer = String::new();
    // Refused for as long as a job runs. An open page looks at the probe every 2 s, which is over in a moment
    for _ in 0..10 {
        answer = ask(host, port, "POST /api/quit HTTP/1.0\r\nContent-Length: 0\r\n\r\n")
            .ok_or_else(|| format!("port {} stopped answering before it replied", port))?;
        if !answer.contains("\"ok\":false") {
            break;
        }
        std::thread::sleep(Duration::from_millis(300));
    }
    if !answer.contains("\"ok\":true") {
        let why = answer.split_once("\"error\":\"").and_then(|(_, rest)| rest.split_once('"')).map(|(why, _)| why);
        return Err(format!("port {} would not stop: {}", port, why.unwrap_or("it did not say why")));
    }
    for _ in 0..30 {
        std::thread::sleep(Duration::from_millis(100));
        if std::net::TcpStream::connect(format!("{}:{}", host, port)).is_err() {
            return Ok(());
        }
    }
    Err(format!("port {} still answers three seconds after agreeing to stop", port))
}

fn modified_secs(meta: &std::fs::Metadata) -> u64 {
    meta.modified()
        .ok()
        .and_then(|t| t.duration_since(std::time::UNIX_EPOCH).ok())
        .map(|d| d.as_secs())
        .unwrap_or(0)
}

// Every log in the data folder, so they can be opened or saved from the page. Someone who
// pulled a chip should not have to go looking in a directory for what they just read. A
// pull keeps its log in a folder of its own, and is listed by the name /api/log takes.
//
// Firmware read off a ChipSat is listed with them as kind "image", so it can be found and
// put back from the page too. Its "uid" is the board it came off, and is left out when the
// name does not say. An older name only carries the end of the id, so the whole id is given
// when exactly one board this laptop has read ends that way, and the end alone when not. A
// pull is given the board of the image saved beside its log.
pub fn logs_json(dir: &Path, chips: &crate::chips::Registry) -> String {
    let mut rows: Vec<(u64, String, u64, &str, Option<String>)> = Vec::new();
    let mut add = |name: String, meta: Option<std::fs::Metadata>, kind: &'static str, board: Option<String>| {
        let size = meta.as_ref().map(|m| m.len()).unwrap_or(0);
        let when = meta.as_ref().map(modified_secs).unwrap_or(0);
        let board = board.map(|tail| chips.whole_uid(&tail).unwrap_or(tail));
        rows.push((when, name, size, kind, board));
    };
    // board from board.txt, else the image in the folder, else (older pulls) a list name in the folder name
    let pull_folder = |name: &str, path: &Path, add: &mut dyn FnMut(String, Option<std::fs::Metadata>, &'static str, Option<String>)| {
        let mut board = crate::layout::board_in(path);
        for inside in std::fs::read_dir(path).into_iter().flatten().flatten() {
            let file = format!("{}/{}", name, inside.file_name().to_string_lossy());
            if is_image(&file) {
                let off = crate::stm32::uid_in_name(&file);
                board = board.or(off.clone());
                add(file, inside.metadata().ok(), "image", off);
            }
        }
        let leaf = name.rsplit('/').next().unwrap_or("");
        let board = board.or_else(|| {
            crate::layout::board_of_folder(leaf).and_then(|w| chips.named(w))
        });
        // a pull that read nothing has no log but may still have saved an image
        if let Ok(meta) = std::fs::metadata(path.join("ground.log")) {
            add(format!("{}/ground.log", name), Some(meta), "pull", board);
        }
    };
    let entries = |d: &Path| std::fs::read_dir(d).into_iter().flatten().flatten().map(|e| (e.file_name().to_string_lossy().to_string(), e));
    for (name, e) in entries(dir) {
        if crate::layout::is_day(&name) {
            // day folder (layout.rs). Clears have no log to open
            for (file, f) in entries(&e.path().join(crate::layout::LOGS)) {
                if file.ends_with(".log") {
                    add(format!("{}/{}/{}", name, crate::layout::LOGS, file), f.metadata().ok(), "session", None);
                }
            }
            // a clear's image can still be a board's newest
            for kind in [crate::layout::PULLS, crate::layout::CLEARS] {
                for (folder, f) in entries(&e.path().join(kind)) {
                    pull_folder(&format!("{}/{}/{}", name, kind, folder), &f.path(), &mut add);
                }
            }
            for (file, f) in entries(&e.path().join(crate::layout::IMAGES)) {
                let rel = format!("{}/{}/{}", name, crate::layout::IMAGES, file);
                if is_image(&rel) {
                    let off = crate::stm32::uid_in_name(&rel);
                    add(rel, f.metadata().ok(), "image", off);
                }
            }
        } else if name.ends_with(".log") {
            add(name, e.metadata().ok(), "session", None);
        } else if name.starts_with(PULL_FOLDER) {
            pull_folder(&name, &e.path(), &mut add);
        } else if is_image(&name) {
            let off = crate::stm32::uid_in_name(&name);
            add(name, e.metadata().ok(), "image", off);
        }
    }
    rows.sort_by(|a, b| b.0.cmp(&a.0));   // newest first: it is the one just written
    let items: Vec<String> = rows
        .iter()
        .map(|(when, name, size, kind, board)| {
            let uid = match board {
                Some(uid) => format!(",\"uid\":\"{}\"", esc(uid)),
                None => String::new(),
            };
            format!(
                "{{\"name\":\"{}\",\"bytes\":{},\"when\":{},\"kind\":\"{}\"{}}}",
                esc(name),
                size,
                when,
                kind,
                uid
            )
        })
        .collect();
    format!("{{\"logs\":[{}]}}", items.join(","))
}

// Every pull folder, newest first. /api/logs names a pull by its ground.log, and a pull that read
// nothing has none, so this is how the page finds the empty and failed ones too
pub fn pulls_json(dir: &Path) -> String {
    let mut folders: Vec<(String, PathBuf)> = Vec::new();
    for e in std::fs::read_dir(dir).into_iter().flatten().flatten() {
        let name = e.file_name().to_string_lossy().to_string();
        if crate::layout::is_day(&name) {
            for p in std::fs::read_dir(e.path().join(crate::layout::PULLS)).into_iter().flatten().flatten() {
                folders.push((format!("{}/{}/{}", name, crate::layout::PULLS, p.file_name().to_string_lossy()), p.path()));
            }
        } else if name.starts_with(PULL_FOLDER) {
            folders.push((name, e.path()));
        }
    }
    let mut rows: Vec<(u64, String)> = folders
        .iter()
        .filter(|(_, path)| path.is_dir())
        .map(|(name, path)| {
            let dump = std::fs::metadata(path.join("dump.txt")).ok();
            let when = dump.as_ref().map(modified_secs).or_else(|| std::fs::metadata(path).ok().map(|m| modified_secs(&m))).unwrap_or(0);
            let uid = crate::layout::board_in(path).map_or(String::from("null"), |u| format!("\"{}\"", esc(&u)));
            let row = format!(
                "{{\"name\":\"{}\",\"when\":{},\"dumpBytes\":{},\"log\":{},\"report\":{},\"uid\":{}}}",
                esc(name),
                when,
                dump.map_or(String::from("null"), |m| m.len().to_string()),
                path.join("ground.log").is_file(),
                path.join("report.json").is_file(),
                uid
            );
            (when, row)
        })
        .collect();
    rows.sort_by(|a, b| b.0.cmp(&a.0));
    format!("{{\"pulls\":[{}]}}", rows.into_iter().map(|(_, r)| r).collect::<Vec<String>>().join(","))
}

const PULL_FOLDER: &str = "descent-pull-";

// Bytes, because a name can hold anything once it is decoded and has to be whole UTF-8
// before it is looked at.
fn percent_decoded(s: &str) -> Option<String> {
    let b = s.as_bytes();
    let mut out = Vec::with_capacity(b.len());
    let mut i = 0;
    while i < b.len() {
        if b[i] == b'%' {
            let hi = (*b.get(i + 1)? as char).to_digit(16)?;
            let lo = (*b.get(i + 2)? as char).to_digit(16)?;
            out.push((hi * 16 + lo) as u8);
            i += 3;
        } else {
            out.push(b[i]);
            i += 1;
        }
    }
    String::from_utf8(out).ok()
}

// What follows the ? in a url, as the pairs it holds. A flash sends its image as the
// body, so everything else it has to say comes this way. None when an escape in it does
// not decode: half a file name is not a name to go looking for.
fn query(url: &str) -> Option<Vec<(String, String)>> {
    let Some((_, text)) = url.split_once('?') else { return Some(Vec::new()) };
    let mut pairs = Vec::new();
    for part in text.split('&').filter(|p| !p.is_empty()) {
        let (key, value) = part.split_once('=').unwrap_or((part, ""));
        // A form writes a space as +. Turned back before the escapes, so a + that was
        // sent as %2B is still one.
        pairs.push((percent_decoded(&key.replace('+', " "))?, percent_decoded(&value.replace('+', " "))?));
    }
    Some(pairs)
}

fn asked<'a>(pairs: &'a [(String, String)], key: &str) -> Option<&'a str> {
    pairs.iter().find(|(k, _)| k == key).map(|(_, v)| v.as_str())
}

// The file a /api/log/<name> request means, relative to the data folder, or None to
// refuse it. Decoded before it is checked, or %2e%2e walks straight past the check
fn log_name(asked: &str) -> Option<String> {
    let name = percent_decoded(asked.trim_start_matches('/'))?;
    if data_file(&name) { Some(name) } else { None }
}

fn data_file(name: &str) -> bool {
    // A colon is a drive (D:x replaces the base when joined) or an NTFS stream on Windows.
    if name.contains("..") || name.contains('\\') || name.contains(':') || name.chars().any(|c| c.is_control()) {
        return false;
    }
    use crate::layout::{CLEARS, IMAGES, LOGS, PULLS};
    let parts: Vec<&str> = name.split('/').collect();
    if parts.iter().any(|p| p.is_empty()) {
        return false;
    }
    match parts.as_slice() {
        [_] => true,
        [folder, _] => folder.starts_with(PULL_FOLDER),
        [day, kind, _] => crate::layout::is_day(day) && (*kind == LOGS || *kind == IMAGES),
        [day, kind, _, _] => crate::layout::is_day(day) && (*kind == PULLS || *kind == CLEARS),
        _ => false,
    }
}

// A firmware image read off a ChipSat, by the name /api/logs gives it: one a flash saved
// straight into the data folder, under its newer name or its older one, or the one a
// pull kept in its folder. A receiver's backup is a .bin in the same folder and is not
// one of these; it is an ESP32 image and must never be offered for a ChipSat.
fn is_image(name: &str) -> bool {
    if !name.ends_with(".bin") {
        return false;
    }
    let parts: Vec<&str> = name.split('/').collect();
    match parts.as_slice() {
        [file] => file.starts_with(crate::stm32::IMAGE_PREFIX) || file.starts_with(crate::stm32::OLDER_IMAGE_PREFIX),
        [folder, _] => folder.starts_with(PULL_FOLDER),
        [day, kind, _] => crate::layout::is_day(day) && *kind == crate::layout::IMAGES,
        [day, kind, _, _] => crate::layout::is_day(day) && (*kind == crate::layout::PULLS || *kind == crate::layout::CLEARS),
        _ => false,
    }
}

pub fn probes_json(probes: &[crate::stm32::Probe]) -> String {
    let items: Vec<String> = probes
        .iter()
        .map(|p| format!("{{\"serial\":\"{}\",\"kind\":\"{}\",\"access\":{}}}", esc(&p.serial), esc(&p.kind), p.access))
        .collect();
    format!("{{\"probes\":[{}]}}", items.join(","))
}

// The name a browser saves it under. Every pull's log is called ground.log, so the folder
// goes into the name, and it goes into a header, so only plain characters are let through.
fn save_name(name: &str) -> String {
    name.chars()
        .map(|c| match c {
            '/' => '-',
            '"' => '_',
            c if c.is_ascii_graphic() || c == ' ' => c,
            _ => '_',
        })
        .collect()
}

// A pull's folder also holds the firmware image that was on the board, and a browser
// handed that as text will try to show it.
fn content_type(name: &str) -> &'static str {
    if name.ends_with(".bin") {
        "application/octet-stream"
    } else if name.ends_with(".json") {
        "application/json"
    } else {
        "text/plain; charset=utf-8"
    }
}

pub struct Ctx {
    pub hub: Arc<Mutex<Hub>>,
    pub broadcast: Broadcast,
    pub log: Arc<Mutex<Option<Log>>>,
    pub dir: PathBuf,    // beside the program: settings, the url file, board names, tiles
    pub data: PathBuf,   // what the program records: session logs, pulls, firmware read off a board
    pub port: u16,
    pub pull: crate::pull::Shared,
    pub chips: crate::chips::Shared,
    pub chip: crate::chipflash::Shared,   // the last read or flash of a ChipSat
    pub gate: crate::stm32::Gate,
    pub exe: Option<PathBuf>,             // the file this process was started from
    pub started: std::time::SystemTime,
    pub local: crate::localfw::Shared,    // fsw tree on this laptop, if any
    pub live: Arc<crate::stream::Stream>,  // the receivers' fleet, what /api/stream sends
    pub replays: crate::replay::Shared,    // logs open for replay, each with its own fleet
    pub programs: Vec<crate::command::Source>,   // receivers the app starts, from descent-ground.conf
}

// The one way out, whoever asked. The log is flushed before the url file goes, because
// a file somebody else is holding open cannot be removed on Windows and that must not
// cost us the tail of the log.
pub fn shutdown(ctx: &Ctx, why: &str) -> ! {
    if let Ok(mut l) = ctx.log.lock() {
        if let Some(l) = l.as_mut() {
            l.flush();
        }
    }
    // An SDR program left running would hold the dongle against the next start
    for p in &ctx.programs {
        p.end();
    }
    if let Some(w) = urlfile::remove(&ctx.dir) {
        println!("{}", w);
    }
    println!("{}", why);
    std::process::exit(0);
}

pub fn serve(server: Server, ctx: Arc<Ctx>) {
    for request in server.incoming_requests() {
        let ctx = ctx.clone();
        std::thread::spawn(move || handle(request, ctx));
    }
}

fn is_websocket(request: &Request) -> Option<String> {
    let mut upgrade = false;
    let mut key = None;
    for h in request.headers() {
        let f = h.field.as_str().as_str().to_ascii_lowercase();
        if f == "upgrade" && h.value.as_str().to_ascii_lowercase().contains("websocket") {
            upgrade = true;
        }
        if f == "sec-websocket-key" {
            key = Some(h.value.as_str().to_string());
        }
    }
    if upgrade { key } else { None }
}

fn answer(request: Request, text: String) {
    let _ = request.respond(
        Response::from_string(text).with_header(header("Content-Type", "application/json")),
    );
}

// The drone's flight controller is on the same USB hub as the ChipSat consoles and gets picked
// by mistake. Whatever was asked of it as a console is refused by name, before anything opens it
fn flight_controller(ctx: &Ctx, port: &str) -> Option<String> {
    let is = ctx.hub.lock().unwrap().boards().iter().any(|b| b.port == port && crate::serial::is_flight_controller(&b.usb));
    is.then(|| format!("{} is the drone's flight controller (ArduPilot), not a ChipSat console: pick the board's own serial port", port))
}

// To the port by the key it was opened under, not the board's USB key that boards() carries
fn bench_write(ctx: &Ctx, port: &str, text: &str) -> String {
    let mut hub = ctx.hub.lock().unwrap();
    match hub.ports().into_iter().find(|p| p.port == port).map(|p| p.key) {
        None => failed(&format!("{:?} is not plugged in or not being read", port)),
        Some(key) => match hub.send(&key, text) {
            Ok(()) => String::from("{\"ok\":true}"),
            Err(e) => failed(&format!("{}: is the port being read? {}", port, e)),
        },
    }
}

fn failed(e: &str) -> String {
    format!("{{\"ok\":false,\"error\":\"{}\"}}", esc(e))
}

// For the calls that change a board or what is remembered about one. A link, or a
// browser fetching ahead, asks with GET and must not be able to flash anything.
fn post_only(request: Request) -> Option<Request> {
    if request.method().as_str() == "POST" {
        return Some(request);
    }
    let _ = request.respond(
        Response::from_string("{\"ok\":false,\"error\":\"POST only\"}")
            .with_status_code(405)
            .with_header(header("Content-Type", "application/json")),
    );
    None
}

// Twice the largest flash this chip family has. Enough to read a wrong file whole and
// say what is wrong with it, and not enough to fill memory with one.
const MAX_UPLOAD: u64 = 512 * 1024;

// The settings an image is to be given, when the request has them. They go together: an
// image with some of them changed and the rest as built is nobody's intent. Per slot, in the
// block's order (ground transmit, air transmit, ground log, air log): fixed0..3 in ms, follow0..3
// as 0 or 1, soc0..3 as four thresholds and socms0..3 as five intervals, comma separated.
// parkms is the parked wake interval and parkgps the parked wakes per GPS search, and airmins,
// fixfirsts, fixmores and parkfixs the four times in seconds, 0 for what the firmware was built
// with. downlink is lora, or lrfhss with the values of fhss::KEYS in place of sf. layout says
// which block the page means.
fn settings_asked(q: &[(String, String)]) -> Result<Option<crate::radio::Request>, String> {
    const TIME_KEYS: [&str; crate::settings::TIMES] = ["airmins", "fixfirsts", "fixmores", "parkfixs"];
    let mut keys: Vec<String> = ["layout", "csid", "sf", "dbm", "parkms", "parkgps", "downlink"].iter().chain(TIME_KEYS.iter()).map(|k| k.to_string()).collect();
    keys.extend(crate::fhss::KEYS.map(|(key, _)| key.to_string()));
    for key in ["fixed", "follow", "soc", "socms"] {
        keys.extend((0..crate::settings::SLOTS).map(|p| format!("{}{}", key, p)));
    }
    if keys.iter().all(|key| asked(q, key).is_none()) {
        return Ok(None);
    }
    // The slot numbers changed meaning at layout 4: 2 and 3 were transmit gaps. A page loaded
    // before that would have them written as log rates, so it is refused by what it is
    let stale = String::from(
        "the page in this tab is older than the app and asks for a different settings block: reload the page (Ctrl+Shift+R) and try again",
    );
    let layout = if asked(q, "downlink") == Some("lrfhss") { crate::settings::FHSS_LAYOUT } else { crate::settings::LAYOUT };
    if asked(q, "layout").and_then(|v| v.trim().parse::<u8>().ok()) != Some(layout) {
        return Err(stale);
    }
    let text = |key: &str, words: &str| asked(q, key).map(str::to_string).ok_or_else(|| format!("no {} given", words));
    let number = |key: &str, words: &str| -> Result<i64, String> {
        let t = text(key, words)?;
        t.trim().parse::<i64>().map_err(|_| format!("the {} has to be a whole number, and {:?} is not", words, t.trim()))
    };
    let list = |key: &str, words: &str| -> Result<Vec<i64>, String> {
        text(key, words)?
            .split(',')
            .map(|v| v.trim().parse::<i64>().map_err(|_| format!("the {} have to be whole numbers, and {:?} is not", words, v.trim())))
            .collect()
    };
    let flag = |key: &str, words: &str| -> Result<bool, String> {
        match text(key, words)?.trim() {
            "0" => Ok(false),
            "1" => Ok(true),
            other => Err(format!("the {} is 0 or 1, and {:?} is neither", words, other)),
        }
    };
    let fhss = match asked(q, "downlink") {
        None | Some("lora") => None,
        Some("lrfhss") => {
            let mut values = [""; crate::fhss::KEYS.len()];
            for (v, (key, words)) in values.iter_mut().zip(crate::fhss::KEYS) {
                *v = asked(q, key).ok_or_else(|| format!("no {} given", words))?.trim();
            }
            Some(crate::fhss::Fhss::parse(values)?)
        }
        Some(other) => return Err(format!("{:?} is not a downlink; it is lora or lrfhss", other)),
    };
    // An LR-FHSS image never sends on the block's factor, but still refuses a block without a real
    // one, so it gets the 7 every image is built with
    let sf = if fhss.is_some() { 7 } else { number("sf", "spreading factor")? };
    let (csid, dbm) = (number("csid", "board id")?, number("dbm", "transmit power")?);
    let mut rates = Vec::new();
    for (p, name) in crate::settings::SLOT_NAMES.iter().enumerate() {
        rates.push(crate::radio::RateRequest {
            fixed_ms: number(&format!("fixed{}", p), &format!("{} gap", name))?,
            follow: flag(&format!("follow{}", p), &format!("{} battery flag", name))?,
            percent: list(&format!("soc{}", p), &format!("{} battery thresholds", name))?,
            interval_ms: list(&format!("socms{}", p), &format!("{} battery intervals", name))?,
        });
    }
    // Layout 4 got the parked values, the times and the downlink without a new number, so a page from
    // before them says 4 and leaves them out. Written as zeros they would quietly be the firmware's
    // defaults, and an LR-FHSS board would quietly get LoRa.
    if ["parkms", "parkgps", "downlink"].iter().chain(TIME_KEYS.iter()).any(|key| asked(q, key).is_none()) {
        return Err(stale);
    }
    let (park_ms, park_wakes) = (number("parkms", "parked wake interval")?, number("parkgps", "parked wakes per GPS search")?);
    let mut times = [0i64; crate::settings::TIMES];
    for (t, key) in TIME_KEYS.iter().enumerate() {
        times[t] = number(key, crate::settings::TIME_WORDS[t])?;
    }
    Ok(Some(crate::radio::Request { csid, sf, dbm, rates, park_ms, park_wakes, times, fhss }))
}

// "set for board 9, SF12 at 15 dBm; ground transmit every 60 s, log every 10 s; air transmit
// every 1 s, log by battery: ...". The parked values only when one is set: 0 is what the image
// was built with, as it was before they could be set.
fn settings_words(asked: &crate::settings::Asked) -> String {
    use crate::settings::{LOG_ZERO_WORDS, TRANSMIT_ZERO_WORDS};
    // an LR-FHSS board sends only at its slot
    let transmit_zero = if asked.fhss.is_some() { "every slot" } else { TRANSMIT_ZERO_WORDS };
    let mut parts: Vec<String> = crate::settings::PHASE_WORDS
        .iter()
        .enumerate()
        .map(|(p, name)| format!("{} transmit {}, log {}", name, asked.transmit[p].words(transmit_zero), asked.log[p].words(LOG_ZERO_WORDS)))
        .collect();
    if asked.park_ms != 0 || asked.park_wakes != 0 {
        let wake = if asked.park_ms == 0 { String::from("as built") } else { format!("every {} s", asked.park_ms as f64 / 1000.0) };
        let gps = if asked.park_wakes == 0 { String::from("as built") } else { format!("every {} wakes", asked.park_wakes) };
        parts.push(format!("parked, a wake {}, a GPS search {}", wake, gps));
    }
    if asked.times.iter().any(|s| *s != 0) {
        let said: Vec<String> = crate::settings::TIME_WORDS
            .iter()
            .zip(asked.times)
            .map(|(word, s)| if s == 0 { format!("{} as built", word) } else { format!("{} {} s", word, s) })
            .collect();
        parts.push(said.join(", "));
    }
    format!("set for board {}, {} at {} dBm; {}", asked.csid, asked.downlink_words(), asked.dbm, parts.join("; "))
}

// A carried flight image with a board's settings written into its block, and the words
// for them. This is the way a board is configured when there is no flight software tree
// to build from. Checked against the radio table first, because a block the firmware
// turns down does not fail: the board flies on what the image was built with.
fn set_for(image: &[u8], module: &str, radio: &crate::radio::Radio, wanted: &crate::radio::Request) -> Result<(Vec<u8>, String), String> {
    let asked = radio.check(wanted, module)?;
    let (at, _) = crate::settings::writable(image)?;
    let patched = crate::settings::patch(image, at, &asked)?;
    Ok((patched, settings_words(&asked)))
}

// The image a flash was asked to write, what to call it in the steps, and anything about
// it worth a line there. Everything that can be refused without the probe is refused
// here, so the page hears it in the answer and not from a job that has already started.
fn chip_image(
    q: &[(String, String)],
    body: Vec<u8>,
    uid: &str,
    ctx: &Ctx,
) -> Result<(Vec<u8>, String, Option<String>), String> {
    let force = asked(q, "force") == Some("1");
    let (image, label, note) = match (asked(q, "embedded"), asked(q, "saved")) {
        (Some(_), Some(_)) => return Err(String::from("embedded and saved were both given, and a flash writes one image")),
        (Some("flight"), None) => {
            let wanted = settings_asked(q)?;
            let lrfhss = wanted.as_ref().is_some_and(|w| w.fhss.is_some());
            let built = crate::fswbuild::Options::built(lrfhss);
            if crate::fswbuild::Options::asked(asked(q, "log"), asked(q, "mhz"), built)? != built {
                return Err(format!(
                    "the log level and the frequency are compiled in, and with no flight software tree on this computer only the image this app carries can be written, at {}",
                    built.words()
                ));
            }
            let module = ctx.chips.lock().unwrap().get(uid).and_then(|c| c.module);
            let flight = crate::flight::carried();
            let image = flight.choose(module, lrfhss)?;
            let label = format!("the {} flight image {}", image.kind(), image.id());
            match wanted {
                None => (image.bytes.to_vec(), label, None),
                Some(wanted) => {
                    let (bytes, set) = set_for(image.bytes, image.module, &crate::radio::carried()?, &wanted)?;
                    (bytes, format!("{} {}", label, set), None)
                }
            }
        }
        // sensor bench: no settings block, sends as board 254 so it can't pass for a flight board
        (Some("bench"), None) => {
            let stored = ctx.chips.lock().unwrap().get(uid).and_then(|c| c.module);
            let module = asked(q, "module").and_then(crate::chips::module_word).or(stored).ok_or_else(|| {
                String::from("no radio module given and none remembered for this board: read it first, or say le or hp")
            })?;
            let bytes = crate::chipflash::bench_images()
                .into_iter()
                .find(|(m, _)| *m == module)
                .map(|(_, b)| b)
                .ok_or_else(|| format!("this build carries no {} bench firmware: fsw/tools/emit_firmware.sh makes it", module.to_uppercase()))?;
            (bytes.to_vec(), format!("the {} sensor bench firmware", module.to_uppercase()), None)
        }
        (Some(other), None) => return Err(format!("this build carries no image called {:?}", other)),
        (None, Some(name)) => {
            if !data_file(name) || !is_image(name) {
                return Err(format!("{:?} is not a saved image in the data folder", name));
            }
            let note = crate::chipflash::came_off(name, uid, force, true, &ctx.chips.lock().unwrap())?;
            let bytes = std::fs::read(ctx.data.join(name)).map_err(|e| format!("cannot read {}: {}", name, e))?;
            (bytes, name.to_string(), note)
        }
        (None, None) => {
            if body.len() as u64 > MAX_UPLOAD {
                return Err(format!("that file is over {} kB, which is more than any ChipSat holds", MAX_UPLOAD / 1024));
            }
            let name: String = asked(q, "name")
                .map(|n| n.rsplit(['/', '\\']).next().unwrap_or(""))
                .unwrap_or("")
                .chars()
                .filter(|c| !c.is_control())
                .collect();
            let note = crate::chipflash::came_off(&name, uid, force, false, &ctx.chips.lock().unwrap())?;
            let label = if name.is_empty() { String::from("the image that was sent") } else { name };
            (body, label, note)
        }
    };
    if image.is_empty() {
        return Err(String::from("there is no image to write: send the file as the request body, or name a saved or embedded one"));
    }
    Ok((image, label, note))
}

fn from_tree(ctx: &Ctx, part: &'static str, options: Option<crate::fswbuild::Options>) -> crate::chipflash::Make {
    let local = ctx.local.clone();
    Box::new(move |say: &dyn Fn(&str)| local.get_or_refuse(part, options, say))
}

// The one #SET line a /api/receiver/<key>/config body asks for: {"sf":9} or {"freq":903.5}.
// The frequency is held to the band a ChipSat can be built for, not the 137-1020 MHz a T-Beam takes
fn receiver_setting(body: &str) -> Result<String, String> {
    match (int_field(body, "sf"), crate::json::num_field(body, "freq")) {
        (Some(sf), _) if (6..=12).contains(&sf) => Ok(format!("#SET,sf,{}\n", sf)),
        (Some(sf), _) => Err(format!("spreading factor {} is not between 6 and 12", sf)),
        (None, Some(mhz)) => {
            let o = crate::fswbuild::Options::asked(None, Some(&mhz.to_string()), crate::fswbuild::Options::DEFAULT)?;
            Ok(format!("#SET,freq,{}\n", o.mhz()))
        }
        (None, None) => Err(String::from("no spreading factor or frequency in the request")),
    }
}

// The log level and the carrier to build with. LR-FHSS hops either side of the carrier, so it has to
// stay further in from the edges of the band than LoRa does.
fn build_options(q: &[(String, String)], fhss: Option<crate::fhss::Fhss>) -> Result<crate::fswbuild::Options, String> {
    let options = crate::fswbuild::Options::asked(asked(q, "log"), asked(q, "mhz"), crate::fswbuild::Options::built(fhss.is_some()))?;
    if let Some(range) = fhss.map(|f| f.carriers()).filter(|r| !r.contains(&options.tenths)) {
        return Err(format!(
            "carrier frequency {} MHz is outside {:.1} to {:.1} MHz, which keeps every hop of these LR-FHSS values in the US band",
            options.mhz(),
            *range.start() as f64 / 10.0,
            *range.end() as f64 / 10.0
        ));
    }
    Ok(options)
}

fn chip_flash(url: &str, body: Vec<u8>, ctx: &Ctx) -> Result<(), String> {
    let q = query(url).ok_or_else(|| String::from("the request's query string does not read"))?;
    let uid = asked(&q, "uid").ok_or_else(|| String::from("no uid in the request, so there is no saying which board this is for"))?;
    let uid = crate::stm32::a_uid(uid).ok_or_else(|| format!("{:?} is not a board id, which is 24 hex characters", uid))?;
    // off by default, same as receivers (decided 2026-10-21)
    let backup = asked(&q, "backup") == Some("1");
    let probe = asked(&q, "probe").filter(|p| !p.is_empty()).map(String::from);
    // The compile runs in the job, so only what can be checked without it is checked here.
    // With a tree, flight and bench images come from it too (localfw.rs)
    let embedded = asked(&q, "embedded");
    let on = ctx.local.tree().is_some();
    let (image, label, note, build) = if embedded == Some("built") || (on && embedded == Some("flight")) {
        ctx.local.tree().ok_or_else(|| {
            String::from(
                "no flight software tree beside this program. It is the folder holding build.sh and \
                 V2_6_X_Code, usually fsw/ in the same repository, or set CHIPSAT_FSW to it",
            )
        })?;
        let stored = ctx.chips.lock().unwrap().get(&uid).and_then(|c| c.module);
        let module = asked(&q, "module")
            .and_then(crate::chips::module_word)
            .or(stored)
            .ok_or_else(|| String::from("no radio module given and none remembered for this board"))?;
        // checked against the tree's own radio table before any build
        let wanted = settings_asked(&q)?.ok_or_else(|| String::from("no settings given to build with"))?;
        let options = build_options(&q, wanted.fhss)?;
        if wanted.fhss.is_some() && !ctx.local.lrfhss() {
            return Err(String::from("the flight software tree on this computer is from before LR-FHSS, so it can only build a LoRa image"));
        }
        let (radio, radio_note) = ctx.local.radio(true)?;
        let asked = radio.check(&wanted, module)?;
        // the rates are not said here: the page's tables have them, and the step list cannot hold a paragraph
        let words = format!(
            "a flight image for board {} on the {} module, {} at {} dBm, {}",
            asked.csid,
            module.to_uppercase(),
            asked.downlink_words(),
            asked.dbm,
            options.words()
        );
        let name = format!("flight-{}{}", module, if wanted.fhss.is_some() { "-fhss" } else { "" });
        let part = crate::localfw::part(&name).ok_or_else(|| format!("{:?} is not a radio module", module))?;
        let label = words.clone();
        (Vec::new(), label, radio_note, Some(crate::chipflash::BuildPlan { make: from_tree(ctx, part.name, Some(options)), asked: Some(asked), words }))
    } else if on && embedded == Some("bench") {
        let stored = ctx.chips.lock().unwrap().get(&uid).and_then(|c| c.module);
        let module = asked(&q, "module").and_then(crate::chips::module_word).or(stored).ok_or_else(|| {
            String::from("no radio module given and none remembered for this board: read it first, or say le or hp")
        })?;
        let part = crate::localfw::part_for("bench", module).ok_or_else(|| format!("{:?} is not a radio module", module))?;
        let words = format!("the {} sensor bench firmware", module.to_uppercase());
        (Vec::new(), words.clone(), None, Some(crate::chipflash::BuildPlan { make: from_tree(ctx, part.name, None), asked: None, words }))
    } else {
        let (i, l, n) = chip_image(&q, body, &uid, ctx)?;
        (i, l, n, None)
    };

    let held = ctx.gate.take(&format!("flashing board {}", uid))?;
    println!(
        "flashing {} onto board {}{}",
        label,
        uid,
        if backup { ", saving what is on it first" } else { ", NOT saving what is on it" }
    );
    crate::chipflash::start(
        crate::chipflash::Job {
            shared: ctx.chip.clone(),
            registry: ctx.chips.clone(),
            dir: ctx.data.clone(),
            probe,
            uid,
            backup,
            image,
            label,
            note,
            known: crate::chipflash::Known::with(&ctx.local),
            build,
        },
        held,
    );
    Ok(())
}

fn not_found(request: Request, what: &str) {
    let _ = request.respond(
        Response::from_string(failed(what)).with_status_code(404).with_header(header("Content-Type", "application/json")),
    );
}

fn refused(request: Request, why: &str) {
    let _ = request.respond(
        Response::from_string(failed(why)).with_status_code(400).with_header(header("Content-Type", "application/json")),
    );
}

fn history_answer(request: Request, label: &str, found: Option<String>) {
    match found {
        Some(h) => answer(request, h),
        None => not_found(request, &format!("no unit {}", label)),
    }
}

fn csv_answer(request: Request, name: &str, csv: String) {
    let file = save_name(name);
    let file = file.rsplit_once('.').map_or(file.as_str(), |(stem, _)| stem).to_string() + ".csv";
    let _ = request.respond(
        Response::from_string(csv)
            .with_header(header("Content-Type", "text/csv; charset=utf-8"))
            .with_header(header("Content-Disposition", &format!("attachment; filename=\"{}\"", file))),
    );
}

// GET gives the set; POST changes the keys it names, keeps it beside the program, and
// every viewer of the live stream and of every replay hears the new set
fn model_settings(mut request: Request, ctx: &Ctx) {
    let now = ctx.live.with(|m| m.settings.clone());
    if request.method().as_str() != "POST" {
        answer(request, now.json());
        return;
    }
    let mut body = String::new();
    let _ = std::io::Read::read_to_string(&mut request.as_reader(), &mut body);
    let s = match now.merged(&body) {
        Ok(s) => s,
        Err(e) => return refused(request, &e),
    };
    let saved = s.save(&ctx.dir);
    ctx.live.set_settings(s.clone(), logfile::now_ms() as f64);
    for r in ctx.replays.all() {
        r.set_settings(s.clone());
    }
    match saved {
        Ok(()) => answer(request, s.json()),
        // In force until the app stops, which is worth saying
        Err(e) => answer(request, format!("{},\"saved\":false,\"error\":\"{}\"}}", &s.json()[..s.json().len() - 1], esc(&e))),
    }
}

// ?path=<name in the data folder>, or ?name=a&size=n&name=b&size=m with the files one
// after the other in the body
fn replay_open(mut request: Request, url: &str, ctx: &Ctx) {
    let Some(q) = query(url) else { return refused(request, "that query does not decode") };
    let mut files = Vec::new();
    if let Some(asked) = asked(&q, "path") {
        let Some(name) = log_name(asked) else { return refused(request, &format!("{} is not a log in the data folder", asked)) };
        match std::fs::read(ctx.data.join(&name)) {
            Ok(b) => files.push((name, b)),
            Err(e) => return not_found(request, &format!("{}: {}", name, e)),
        }
    } else {
        let names: Vec<&str> = q.iter().filter(|(k, _)| k == "name").map(|(_, v)| v.as_str()).collect();
        let sizes: Vec<Option<usize>> = q.iter().filter(|(k, _)| k == "size").map(|(_, v)| v.parse().ok()).collect();
        if names.is_empty() || names.len() != sizes.len() || sizes.iter().any(|s| s.is_none()) {
            return refused(request, "give path=, or a name= and size= for each file in the body");
        }
        let mut body = Vec::new();
        let _ = std::io::Read::read_to_end(
            &mut std::io::Read::take(request.as_reader(), crate::replay::MAX_BYTES as u64 + 1),
            &mut body,
        );
        let total: usize = sizes.iter().map(|s| s.unwrap()).sum();
        if body.len() > crate::replay::MAX_BYTES {
            return refused(request, &format!("over {} MB in one go", crate::replay::MAX_BYTES >> 20));
        }
        if body.len() != total {
            return refused(request, &format!("the sizes add up to {} bytes but {} came", total, body.len()));
        }
        let mut at = 0;
        for (n, s) in names.iter().zip(&sizes) {
            let s = s.unwrap();
            files.push((n.to_string(), body[at..at + s].to_vec()));
            at += s;
        }
    }
    let settings = ctx.live.with(|m| m.settings.clone());
    match ctx.replays.open(files, settings, crate::replay::local_midnight_ms()) {
        Ok(r) => answer(request, r.state_json()),
        Err(e) => refused(request, &e),
    }
}

fn replay_call(request: Request, url: &str, rest: &str, ctx: &Ctx) {
    let (id, what) = rest.split_once('/').unwrap_or((rest, ""));
    let Some(r) = ctx.replays.get(id) else { return not_found(request, &format!("no replay {}", id)) };
    r.touch();
    if what == "stream" {
        let Some(key) = is_websocket(&request) else {
            let _ = request.respond(Response::from_string("not a websocket request").with_status_code(400));
            return;
        };
        let accept = tungstenite::handshake::derive_accept_key(key.as_bytes());
        let response = Response::empty(101)
            .with_header(header("Upgrade", "websocket"))
            .with_header(header("Connection", "Upgrade"))
            .with_header(header("Sec-WebSocket-Accept", &accept));
        let stream = request.upgrade("websocket", response);
        r.connect(tungstenite::WebSocket::from_raw_socket(stream, Role::Server, None));
        return;
    }
    match what {
        "" => answer(request, r.state_json()),
        "history" => {
            let label = query(url).and_then(|q| asked(&q, "label").map(String::from)).unwrap_or_default();
            let found = r.stream.with(|m| m.history(&label));
            history_answer(request, &label, found);
        }
        "csv" => {
            let name = r.names.first().cloned().unwrap_or_else(|| "replay".into());
            csv_answer(request, &name, r.csv());
        }
        "log" => {
            let name = if r.names.len() == 1 { save_name(&r.names[0]) } else { format!("replay-{}.log", r.id) };
            let _ = request.respond(
                Response::from_data(r.log())
                    .with_header(header("Content-Type", "text/plain; charset=utf-8"))
                    .with_header(header("Content-Disposition", &format!("attachment; filename=\"{}\"", name))),
            );
        }
        "play" | "pause" | "speed" | "seek" | "close" => {
            let Some(mut request) = post_only(request) else { return };
            let mut body = String::new();
            let _ = std::io::Read::read_to_string(&mut request.as_reader(), &mut body);
            match what {
                "play" => r.set_playing(true),
                "pause" => r.set_playing(false),
                "speed" => {
                    let speed = crate::json::num_field(&body, "speed").unwrap_or(f64::NAN);
                    if let Err(e) = r.set_speed(speed) {
                        return refused(request, &e);
                    }
                }
                "seek" => {
                    let at = crate::json::num_field(&body, "position").unwrap_or(f64::NAN);
                    if !(at.is_finite() && at >= 0.0) {
                        return refused(request, "position has to be a line number, 0 or more");
                    }
                    r.seek(at.round() as usize);
                }
                _ => {
                    ctx.replays.close(id);
                    return answer(request, "{\"ok\":true}".into());
                }
            }
            answer(request, r.state_json());
        }
        _ => not_found(request, &format!("no {} for a replay", what)),
    }
}

fn handle(mut request: Request, ctx: Arc<Ctx>) {
    let url = request.url().to_string();
    let path = url.split('?').next().unwrap_or("").to_string();

    if path == "/api/stream" {
        if let Some(key) = is_websocket(&request) {
            let accept = tungstenite::handshake::derive_accept_key(key.as_bytes());
            let response = Response::empty(101)
                .with_header(header("Upgrade", "websocket"))
                .with_header(header("Connection", "Upgrade"))
                .with_header(header("Sec-WebSocket-Accept", &accept));
            let stream = request.upgrade("websocket", response);
            let socket: Socket = tungstenite::WebSocket::from_raw_socket(stream, Role::Server, None);
            ctx.live.connect(socket, logfile::now_ms() as f64);
            return;
        }
        let _ = request.respond(Response::from_string("not a websocket request").with_status_code(400));
        return;
    }

    if path == "/api/model-settings" {
        model_settings(request, &ctx);
        return;
    }

    // The two LR-FHSS presets. They come back to be saved as the lines of their file
    if path == "/api/presets" {
        if request.method().as_str() == "POST" {
            let mut body = String::new();
            let _ = std::io::Read::read_to_string(&mut request.as_reader(), &mut body);
            if let Err(e) = crate::fhss::save(&ctx.dir, &body) {
                return refused(request, &e);
            }
        }
        return answer(request, crate::fhss::list_json(&ctx.dir));
    }

    if path == "/api/history" {
        let label = query(&url).and_then(|q| asked(&q, "label").map(String::from)).unwrap_or_default();
        let found = ctx.live.with(|m| m.history(&label));
        history_answer(request, &label, found);
        return;
    }

    if let Some(asked) = path.strip_prefix("/api/csv/") {
        let Some(name) = log_name(asked) else {
            let _ = request.respond(Response::from_string("no").with_status_code(400));
            return;
        };
        match std::fs::read(ctx.data.join(&name)) {
            Ok(body) => {
                let lines = crate::replay::read_lines(&[(name.clone(), body)], crate::replay::local_midnight_ms());
                let csv = crate::csv::to_csv(lines.iter().map(|l| (l.t, l.rx.as_str(), l.text.as_str())));
                csv_answer(request, &name, csv);
            }
            Err(e) => {
                let _ = request.respond(Response::from_string(failed(&format!("{}: {}", name, e))).with_status_code(404));
            }
        }
        return;
    }

    // What `descent-ground check` prints, as JSON, by the name /api/log takes. Read-only.
    if let Some(asked) = path.strip_prefix("/api/check/") {
        let Some(name) = log_name(asked) else {
            let _ = request.respond(Response::from_string("no").with_status_code(400));
            return;
        };
        match crate::check::check_path(&ctx.data.join(&name)) {
            Ok(check) => {
                let _ = request.respond(
                    Response::from_string(check.json()).with_header(header("Content-Type", "application/json")),
                );
            }
            Err(e) => {
                let _ = request.respond(Response::from_string(failed(&format!("{}: {}", name, e))).with_status_code(404));
            }
        }
        return;
    }

    if path == "/api/replay/open" {
        let Some(request) = post_only(request) else { return };
        replay_open(request, &url, &ctx);
        return;
    }

    if let Some(rest) = path.strip_prefix("/api/replay/") {
        replay_call(request, &url, rest, &ctx);
        return;
    }

    // What a launcher polls until the app is up, and the one place it can read the
    // version it is talking to.
    if path == "/api/health" {
        let (boards, receivers) = match ctx.hub.lock() {
            Ok(h) => (h.boards().len(), h.ports().iter().filter(|p| p.role != crate::serial::Role::Console).count()),
            Err(_) => (0, 0),
        };
        let log = ctx
            .log
            .lock()
            .ok()
            .and_then(|l| l.as_ref().map(|l| l.path().display().to_string()));
        let modified = ctx.exe.as_ref().and_then(|p| std::fs::metadata(p).ok()).and_then(|m| m.modified().ok());
        let body = health_json(
            env!("CARGO_PKG_VERSION"),
            ctx.port,
            log.as_deref(),
            boards,
            receivers,
            crate::opts::built(),
            newer_on_disk(ctx.started, modified),
            // decides build-and-flash vs patching the carried image
            ctx.local.tree().is_some(),
        );
        let _ = request.respond(
            Response::from_string(body).with_header(header("Content-Type", "application/json")),
        );
        return;
    }

    // How a launcher stops us without keeping a pid. Anything that reaches the listener can call
    // it, from another machine too unless --host 127.0.0.1.
    if path == "/api/quit" {
        if request.method().as_str() != "POST" {
            let _ = request.respond(
                Response::from_string("{\"ok\":false,\"error\":\"POST only\"}")
                    .with_status_code(405)
                    .with_header(header("Content-Type", "application/json")),
            );
            return;
        }
        // Leaving in the middle of a write is a board with half an image on it
        let flashing = ctx.hub.lock().ok().and_then(|h| h.flashing().cloned());
        let free = match flashing {
            Some(p) => Err(format!("{} is being flashed or read, so wait for that to finish", p)),
            None => ctx.gate.take("while the app stops"),
        };
        let _held = match free {
            Ok(held) => held,
            Err(e) => {
                let _ = request.respond(
                    Response::from_string(format!("{{\"ok\":false,\"error\":\"{}\"}}", esc(&e)))
                        .with_status_code(409)
                        .with_header(header("Content-Type", "application/json")),
                );
                return;
            }
        };
        let _ = request.respond(
            Response::from_string("{\"ok\":true}").with_header(header("Content-Type", "application/json")),
        );
        // respond() has written the answer, but the other end still has to read it off
        // the socket before we close everything by leaving.
        std::thread::sleep(Duration::from_millis(100));
        shutdown(&ctx, "stopping: asked to over /api/quit");
    }

    if path == "/api/ports" {
        let (ports, boards) = match ctx.hub.lock() {
            Ok(h) => (h.ports(), h.boards()),
            Err(_) => (Vec::new(), Vec::new()),
        };
        // Asked of the log itself rather than remembered, so a rotation shows up here.
        let log = ctx
            .log
            .lock()
            .ok()
            .and_then(|l| l.as_ref().map(|l| l.path().display().to_string()));
        let body = ports_json(&ports, &boards, log.as_deref());
        let _ = request.respond(
            Response::from_string(body).with_header(header("Content-Type", "application/json")),
        );
        return;
    }

    if path == "/api/programs" {
        return answer(request, programs_json(&ctx));
    }

    // Turn a program the app starts off or on, start it again, or set the sdr = program's gain.
    // gone says whether everything the program had started has stopped.
    if let Some(action) = path.strip_prefix("/api/program/") {
        let Some(mut request) = post_only(request) else { return };
        let mut body = String::new();
        let _ = std::io::Read::read_to_string(&mut request.as_reader(), &mut body);
        let key = crate::json::str_field(&body, "key").unwrap_or_default();
        let done = match ctx.programs.iter().find(|p| p.key() == key) {
            None => Err(format!("no program {:?} is started by this app", key)),
            Some(p) => match action {
                "on" => p.turn(true),
                "off" => p.turn(false),
                "restart" => p.restart(),
                "gain" => match crate::json::str_field(&body, "gain") {
                    Some(g) => p.set_gain(&g),
                    None => Err(String::from("no gain in the request")),
                },
                other => Err(format!("no such action: {}", other)),
            },
        };
        let text = match done {
            Ok(gone) => format!("{{\"ok\":true,\"gone\":{}}}", gone),
            Err(e) => failed(&e),
        };
        return answer(request, text);
    }

    // What this computer calls a receiver, against the id it prints and not the port it
    // is on today. A receiver whose firmware takes a name is told it as well, and
    // "onBoard" says whether that happened.
    if path == "/api/receiver/name" {
        let Some(mut request) = post_only(request) else { return };
        let mut body = String::new();
        let _ = std::io::Read::read_to_string(&mut request.as_reader(), &mut body);
        let done = match (crate::json::str_field(&body, "id"), crate::json::text_field(&body, "name")) {
            (None, _) => Err(String::from("no id in the request")),
            (_, None) => Err(String::from("no name in the request")),
            (Some(id), Some(name)) => ctx.hub.lock().unwrap().set_receiver_name(&id, &name),
        };
        let text = match done {
            Ok(on_board) => format!("{{\"ok\":true,\"onBoard\":{}}}", on_board),
            Err(e) => failed(&e),
        };
        return answer(request, text);
    }

    if let Some(rest) = path.strip_prefix("/api/receiver/") {
        let mut it = rest.splitn(2, '/');
        let key = it.next().unwrap_or("").to_string();
        let action = it.next().unwrap_or("");
        let mut body = String::new();
        let _ = std::io::Read::read_to_string(&mut request.as_reader(), &mut body);
        let result = match action {
            "get" => ctx.hub.lock().unwrap().send(&key, "#GET\n"),
            "close" => {
                ctx.hub.lock().unwrap().dismiss(&key);
                Ok(())
            }
            "config" => receiver_setting(&body).and_then(|line| ctx.hub.lock().unwrap().send(&key, &line)),
            other => Err(format!("no such action: {}", other)),
        };
        let (code, text) = match result {
            Ok(()) => (200, String::from("{\"ok\":true}")),
            Err(e) => (400, format!("{{\"ok\":false,\"error\":\"{}\"}}", esc(&e))),
        };
        let _ = request.respond(
            Response::from_string(text)
                .with_status_code(code)
                .with_header(header("Content-Type", "application/json")),
        );
        return;
    }

    // The operator saying what a board is. Nothing is opened before this, because
    // opening a port pulses DTR and can reset the board on the other end.
    if path == "/api/board/receiver" || path == "/api/board/ignore" {
        let receiver = path.ends_with("receiver");
        let mut body = String::new();
        let _ = std::io::Read::read_to_string(&mut request.as_reader(), &mut body);
        let text = match crate::json::str_field(&body, "port") {
            Some(p) => {
                let mut hub = ctx.hub.lock().unwrap();
                let r = if receiver { hub.approve(&p) } else { hub.ignore(&p) };
                match r {
                    Ok(()) => {
                        println!("{} is {}", p, if receiver { "a receiver" } else { "left alone" });
                        String::from("{\"ok\":true}")
                    }
                    Err(e) => format!("{{\"ok\":false,\"error\":\"{}\"}}", esc(&e)),
                }
            }
            None => String::from("{\"ok\":false,\"error\":\"no port in the request\"}"),
        };
        let _ = request.respond(
            Response::from_string(text).with_header(header("Content-Type", "application/json")),
        );
        return;
    }

    // Forgetting a board is forgetting what this computer keeps about it. Nothing is sent
    // to the board.
    if path == "/api/board/forget" {
        let Some(mut request) = post_only(request) else { return };
        let mut body = String::new();
        let _ = std::io::Read::read_to_string(&mut request.as_reader(), &mut body);
        let done = match crate::json::str_field(&body, "port") {
            None => Err(String::from("no port in the request")),
            Some(p) => ctx.hub.lock().unwrap().forget(&p).map(|()| println!("{} is forgotten", p)),
        };
        let text = match done {
            Ok(()) => String::from("{\"ok\":true}"),
            Err(e) => failed(&e),
        };
        return answer(request, text);
    }

    // A name the operator can read, against the board and not the port. An empty name
    // clears it.
    if path == "/api/board/name" {
        let mut body = String::new();
        let _ = std::io::Read::read_to_string(&mut request.as_reader(), &mut body);
        let text = match (crate::json::str_field(&body, "port"), crate::json::str_field(&body, "name")) {
            (Some(p), Some(name)) => {
                match ctx.hub.lock().unwrap().set_name(&p, &name) {
                    Ok(()) => {
                        println!("{} is {}", p, if name.trim().is_empty() { "nameless again" } else { name.trim() });
                        String::from("{\"ok\":true}")
                    }
                    Err(e) => format!("{{\"ok\":false,\"error\":\"{}\"}}", esc(&e)),
                }
            }
            (None, _) => String::from("{\"ok\":false,\"error\":\"no port in the request\"}"),
            (_, None) => String::from("{\"ok\":false,\"error\":\"no name in the request\"}"),
        };
        let _ = request.respond(
            Response::from_string(text).with_header(header("Content-Type", "application/json")),
        );
        return;
    }

    if path == "/api/board/identify/stop" {
        let Some(request) = post_only(request) else { return };
        ctx.hub.lock().unwrap().identify_stop();
        return answer(request, String::from("{\"ok\":true}"));
    }

    // Which board is which, without touching any of them: the operator unplugs the one
    // they mean and plugs it back in, and discovery sees it go and come back. POST
    // starts a watch, GET asks how it is going, and both answer the same shape.
    if path == "/api/board/identify" {
        let start = request.method().as_str() == "POST";
        let (watching, found, left) = {
            let mut hub = ctx.hub.lock().unwrap();
            if start {
                hub.identify_start();
                println!("identify: unplug the board you mean, then plug it back in");
            }
            hub.identify_state()
        };
        let body = format!(
            "{{\"watching\":{},\"found\":{},\"seconds_left\":{}}}",
            watching,
            match &found {
                Some(p) => format!("\"{}\"", esc(p)),
                None => String::from("null"),
            },
            left
        );
        let _ = request.respond(
            Response::from_string(body).with_header(header("Content-Type", "application/json")),
        );
        return;
    }

    // Five seconds of listening to an unknown board. Nothing is sent to it, not even
    // #GET: this is the call for a board nobody has vouched for yet. It blocks for
    // those five seconds, which is fine because every request has its own thread.
    if path == "/api/board/test" {
        let mut body = String::new();
        let _ = std::io::Read::read_to_string(&mut request.as_reader(), &mut body);
        let text = match crate::json::str_field(&body, "port") {
            None => String::from("{\"ok\":false,\"error\":\"no port in the request\"}"),
            Some(p) if flight_controller(&ctx, &p).is_some() => failed(&flight_controller(&ctx, &p).unwrap()),
            Some(p) => {
                // The hub lock is let go before the read, or poll() stops for five seconds.
                let held = ctx.hub.lock().unwrap().begin_probe(&p);
                match held {
                    Err(e) => format!("{{\"ok\":false,\"error\":\"{}\"}}", esc(&e)),
                    Ok(()) => {
                        let heard = crate::serial::probe(&p);
                        ctx.hub.lock().unwrap().end_probe(&p);
                        match heard {
                            Ok((lines, bytes)) => {
                                // Judged on everything it said, shown a readable slice of it.
                                let what = crate::serial::looks_like(&lines, bytes);
                                println!("{} sounds like {} ({} lines)", p, what, lines.len());
                                let items: Vec<String> = lines
                                    .iter()
                                    .take(crate::serial::PROBE_LINES)
                                    .map(|l| format!("\"{}\"", esc(&crate::serial::clip(l, crate::serial::PROBE_CHARS))))
                                    .collect();
                                format!(
                                    "{{\"ok\":true,\"lines\":[{}],\"looks_like\":\"{}\"}}",
                                    items.join(","),
                                    what
                                )
                            }
                            Err(e) => format!("{{\"ok\":false,\"error\":\"{}\"}}", esc(&e)),
                        }
                    }
                }
            }
        };
        let _ = request.respond(
            Response::from_string(text).with_header(header("Content-Type", "application/json")),
        );
        return;
    }

    // Start a new log without restarting the app, for a second drop on the same day.
    // Map tiles the browser saved while it had a connection.
    if path.starts_with("/tiles/") {
        match crate::tiles::parse(&path) {
            Some(t) => match crate::tiles::read(&ctx.dir, &t) {
                Some((bytes, kind)) => {
                    let _ = request.respond(
                        Response::from_data(bytes)
                            .with_header(header("Content-Type", kind))
                            .with_header(header("Cache-Control", "max-age=604800")),
                    );
                }
                // Missing is ordinary: the page fetches it, or draws its grid and carries on.
                None => {
                    let _ = request.respond(Response::from_string("no tile").with_status_code(404));
                }
            },
            None => {
                let _ = request.respond(Response::from_string("not a tile").with_status_code(400));
            }
        }
        return;
    }

    if path.starts_with("/api/tile/") {
        let as_tile = path.replacen("/api/tile/", "/tiles/", 1);
        let tile = match crate::tiles::parse(&as_tile) {
            Some(t) => t,
            None => {
                let _ = request.respond(Response::from_string("not a tile").with_status_code(400));
                return;
            }
        };
        let mut bytes = Vec::new();
        let _ = std::io::Read::read_to_end(&mut request.as_reader(), &mut bytes);
        let body = match crate::tiles::write(&ctx.dir, &tile, &bytes) {
            Ok(()) => String::from("{\"ok\":true}"),
            Err(e) => format!("{{\"ok\":false,\"error\":\"{}\"}}", esc(&e)),
        };
        let _ = request.respond(
            Response::from_string(body).with_header(header("Content-Type", "application/json")),
        );
        return;
    }

    if path == "/api/tiles" {
        let ((count, bytes), layers) = crate::tiles::stored(&ctx.dir);
        let layers: Vec<String> =
            layers.iter().map(|(l, n, b)| format!("\"{}\":{{\"tiles\":{},\"bytes\":{}}}", l, n, b)).collect();
        let _ = request.respond(
            Response::from_string(format!(
                "{{\"tiles\":{},\"bytes\":{},\"dir\":\"{}\",\"layers\":{{{}}}}}",
                count,
                bytes,
                esc(&crate::tiles::dir(&ctx.dir).to_string_lossy()),
                layers.join(",")
            ))
            .with_header(header("Content-Type", "application/json")),
        );
        return;
    }

    if path == "/api/logs" {
        let _ = request.respond(
            Response::from_string(logs_json(&ctx.data, &ctx.chips.lock().unwrap()))
                .with_header(header("Content-Type", "application/json")),
        );
        return;
    }

    if path == "/api/pulls" {
        let _ = request.respond(Response::from_string(pulls_json(&ctx.data)).with_header(header("Content-Type", "application/json")));
        return;
    }

    // A log off the data folder, so the page can replay what was written there without
    // anyone standing up a second web server to hand it over. Read-only, that folder and
    // the pull folders in it only, no walking out of it.
    if let Some(asked) = path.strip_prefix("/api/log/").filter(|n| *n != "rotate") {
        let Some(name) = log_name(asked) else {
            let _ = request.respond(Response::from_string("no").with_status_code(400));
            return;
        };
        match std::fs::read(ctx.data.join(&name)) {
            Ok(body) => {
                let _ = request.respond(
                    Response::from_data(body)
                        .with_header(header("Content-Type", content_type(&name)))
                        .with_header(header(
                            "Content-Disposition",
                            &format!("inline; filename=\"{}\"", save_name(&name)),
                        )),
                );
            }
            Err(e) => {
                let _ = request.respond(
                    Response::from_string(format!("{}: {}", name, e)).with_status_code(404),
                );
            }
        }
        return;
    }

    if path == "/api/log/rotate" {
        let Some(request) = post_only(request) else { return };
        let text = match logfile::rotate(&ctx.log, &ctx.data) {
            Ok(p) => {
                println!("logging every line to {}", p.display());
                format!("{{\"ok\":true,\"log\":\"{}\"}}", esc(&p.to_string_lossy()))
            }
            Err(e) => format!("{{\"ok\":false,\"error\":\"{}\"}}", esc(&e)),
        };
        let _ = request.respond(
            Response::from_string(text).with_header(header("Content-Type", "application/json")),
        );
        return;
    }

    // Pull a flight log off a ChipSat, or clear its chip with wipe=1. The probe is driven from
    // here, and the dump firmware is the tree's when there is one, else the carried copy.
    if path == "/api/pull" {
        let mut body = String::new();
        let _ = std::io::Read::read_to_string(&mut request.as_reader(), &mut body);
        let board = crate::json::str_field(&body, "port").unwrap_or_default();
        let wipe = crate::json::int_field(&body, "wipe").unwrap_or(0) != 0;
        // unticked by default, nothing is saved unless asked
        let keep_fsw = crate::json::int_field(&body, "keepFsw").unwrap_or(0) != 0;
        let probe = crate::json::str_field(&body, "probe").filter(|p| !p.is_empty());
        // anyConsole is Pull anyway
        let check_console = crate::json::int_field(&body, "anyConsole").unwrap_or(0) == 0;
        // the dump firmware's console, 115200 unless asked
        let baud = match crate::json::int_field(&body, "baud") {
            None if !body.contains("\"baud\"") => 115200,
            Some(b) if crate::pull::BAUDS.iter().any(|&x| i64::from(x) == b) => b as u32,
            Some(b) => return answer(request, failed(&crate::pull::baud_refused(b))),
            None => return answer(request, failed("baud has to be a number")),
        };
        // board the page thinks is on the probe. The pull checks it and names saves after it
        let asked_uid = crate::json::str_field(&body, "uid").filter(|u| !u.is_empty());
        let uid = asked_uid.as_deref().and_then(crate::stm32::a_uid);
        let name = uid
            .as_ref()
            .and_then(|u| ctx.chips.lock().unwrap().get(u).map(|c| c.name.clone()))
            .filter(|n| !n.is_empty());

        // tree's dump is fetched inside the job, it may need building
        let on = ctx.local.tree().is_some();
        let dump = if on { Some(&[][..]) } else { crate::flash::CHIPSAT_DUMP };
        let text = match dump {
            None => String::from("{\"ok\":false,\"error\":\"this build carries no dump firmware\"}"),
            Some(_) if board.is_empty() => String::from("{\"ok\":false,\"error\":\"no board in the request\"}"),
            Some(_) if flight_controller(&ctx, &board).is_some() => failed(&flight_controller(&ctx, &board).unwrap()),
            Some(_) if asked_uid.is_some() && uid.is_none() => {
                failed(&format!("{:?} is not a board id, which is 24 hex characters", asked_uid.unwrap_or_default()))
            }
            Some(image) => match ctx.gate.take(&format!("{} {}", if wipe { "clearing the flash log on" } else { "pulling the log from" }, board)) {
                Err(e) => failed(&e),
                Ok(held) => {
                    // The board is taken off discovery the same way a flash takes it, so
                    // nothing else opens the port while the probe is resetting it.
                    let released = ctx.hub.lock().unwrap().release_for_flash(&board);
                    let claimed = released.is_ok();
                    match released.and_then(|()| {
                        crate::pull::start(
                            crate::pull::Job {
                                shared: ctx.pull.clone(),
                                broadcast: ctx.broadcast.clone(),
                                dir: ctx.data.clone(),
                                port_name: board.clone(),
                                probe,
                                wipe,
                                keep_fsw,
                                dump_image: image.to_vec(),
                                dump_from: if on { String::new() } else { ctx.local.use_json(&crate::localfw::Use::Carried(image, None), "flash_dump") },
                                prepare: on.then(|| {
                                    let local = ctx.local.clone();
                                    Box::new(move |say: &dyn Fn(&str)| {
                                        let u = local.pick("flash_dump", true, say)?;
                                        let note = match &u {
                                            crate::localfw::Use::Carried(_, why) => why.clone(),
                                            crate::localfw::Use::Tree(_, id) => Some(format!("using the {}", id.words((crate::logfile::now_ms() / 1000) as u64))),
                                        };
                                        Ok((u.bytes().to_vec(), local.use_json(&u, "flash_dump"), note))
                                    }) as crate::pull::Prepare
                                }),
                                known: Some(crate::chipflash::Known::with(&ctx.local)),
                                uid,
                                name,
                                chips: ctx.chips.clone(),
                                check_console,
                                baud,
                            },
                            held,
                        )
                    }) {
                        Ok(()) => {
                            let hub = ctx.hub.clone();
                            let pull = ctx.pull.clone();
                            let board2 = board.clone();
                            std::thread::spawn(move || {
                                loop {
                                    std::thread::sleep(std::time::Duration::from_millis(500));
                                    if !pull.lock().map(|p| p.running).unwrap_or(false) {
                                        break;
                                    }
                                }
                                hub.lock().unwrap().take_back(&board2);
                            });
                            println!("{} {}{}", if wipe { "clearing" } else { "pulling from" }, board, if keep_fsw { ", keeping the flight software" } else { ", NOT keeping the flight software" });
                            String::from("{\"ok\":true}")
                        }
                        Err(e) => {
                            if claimed {
                                ctx.hub.lock().unwrap().take_back(&board);
                            }
                            format!("{{\"ok\":false,\"error\":\"{}\"}}", esc(&e))
                        }
                    }
                }
            },
        };
        let _ = request.respond(
            Response::from_string(text).with_header(header("Content-Type", "application/json")),
        );
        return;
    }

    // R toggles the sensor bench radio. Only ever sends that one byte
    if path == "/api/bench/radio" {
        let Some(request) = post_only(request) else { return };
        let port = query(&url).and_then(|q| asked(&q, "port").map(String::from)).unwrap_or_default();
        return answer(request, bench_write(&ctx, &port, "R"));
    }

    // One command line to the sensor bench, the newline added here. 40 printable characters at
    // most, the longest line the sketch takes
    if path == "/api/bench/send" {
        let Some(request) = post_only(request) else { return };
        let pairs = query(&url).unwrap_or_default();
        let port = asked(&pairs, "port").unwrap_or_default();
        let line = asked(&pairs, "line").unwrap_or_default().trim();
        let text = if line.is_empty() || line.len() > 40 || !line.bytes().all(|b| (b' '..=b'~').contains(&b)) {
            failed("a bench command is 1 to 40 printable characters, help lists them")
        } else if let Some(e) = flight_controller(&ctx, port) {
            failed(&e)
        } else {
            bench_write(&ctx, port, &format!("{}\n", line))
        };
        return answer(request, text);
    }

    // ends like a failed pull. A pull told not to keep the flight software stays on the dump firmware
    if path == "/api/pull/stop" {
        let Some(request) = post_only(request) else { return };
        let text = match crate::pull::stop(&ctx.pull) {
            Ok(()) => {
                println!("stop asked for on the pull from {}", ctx.pull.lock().unwrap().board);
                String::from("{\"ok\":true}")
            }
            Err(e) => failed(&e),
        };
        return answer(request, text);
    }

    // Asked for, not pushed: a reloaded page or a reopened panel picks the job back up.
    if path == "/api/pull/state" {
        let body = {
            let p = ctx.pull.lock().unwrap();
            crate::pull::state_json(&p, crate::logfile::now_ms())
        };
        let _ = request.respond(
            Response::from_string(body).with_header(header("Content-Type", "application/json")),
        );
        return;
    }

    if path == "/api/flash/candidates" {
        let body = {
            let hub = ctx.hub.lock().unwrap();
            flash::candidates_json(&hub)
        };
        let _ = request.respond(
            Response::from_string(body).with_header(header("Content-Type", "application/json")),
        );
        return;
    }

    if path == "/api/flash" {
        let mut body = String::new();
        let _ = std::io::Read::read_to_string(&mut request.as_reader(), &mut body);
        let text = match crate::json::str_field(&body, "port").and_then(|p| flight_controller(&ctx, &p)) {
            Some(e) => failed(&e),
            None => flash::handle_request(&body, &ctx),
        };
        let _ = request.respond(
            Response::from_string(text).with_header(header("Content-Type", "application/json")),
        );
        return;
    }

    // Debug probes on USB. Only what the bus says about them: nothing is opened, so
    // asking does not disturb a board that is on one.
    if path == "/api/chip/probes" {
        return answer(request, probes_json(&crate::stm32::probes()));
    }

    if path == "/api/chips" {
        let body = ctx.chips.lock().unwrap().json();
        return answer(request, body);
    }

    // What the operator calls a ChipSat, and which module is soldered to it. Neither can
    // be read off the board, so both are kept against its id.
    if path == "/api/chip/name" || path == "/api/chip/module" {
        let Some(mut request) = post_only(request) else { return };
        let mut body = String::new();
        let _ = std::io::Read::read_to_string(&mut request.as_reader(), &mut body);
        let what = if path.ends_with("name") { "name" } else { "module" };
        let value = if what == "name" { crate::json::text_field(&body, what) } else { crate::json::str_field(&body, what) };
        let done = match (crate::json::str_field(&body, "uid"), value) {
            (None, _) => Err(String::from("no uid in the request")),
            (_, None) => Err(format!("no {} in the request", what)),
            (Some(uid), Some(value)) => {
                let mut chips = ctx.chips.lock().unwrap();
                if what == "name" { chips.set_name(&uid, &value) } else { chips.set_module(&uid, &value) }
            }
        };
        let text = match done {
            Ok(()) => String::from("{\"ok\":true}"),
            Err(e) => failed(&e),
        };
        return answer(request, text);
    }

    // Drops a ChipSat from the list. The board is not touched and neither are the images
    // and logs saved off it.
    if path == "/api/chip/forget" {
        let Some(mut request) = post_only(request) else { return };
        let mut body = String::new();
        let _ = std::io::Read::read_to_string(&mut request.as_reader(), &mut body);
        let done = match crate::json::str_field(&body, "uid") {
            None => Err(String::from("no uid in the request")),
            Some(uid) => ctx.chips.lock().unwrap().forget(&uid),
        };
        let text = match done {
            Ok(()) => String::from("{\"ok\":true}"),
            Err(e) => failed(&e),
        };
        return answer(request, text);
    }

    // Which board is on the probe. It answers when the board has been read, a few
    // seconds, which is fine because every request has its own thread.
    if path == "/api/chip/read" {
        let Some(mut request) = post_only(request) else { return };
        let mut body = String::new();
        let _ = std::io::Read::read_to_string(&mut request.as_reader(), &mut body);
        let probe = crate::json::str_field(&body, "probe").filter(|p| !p.is_empty());
        let text = match ctx.gate.take("reading a board") {
            Err(e) => failed(&e),
            Ok(_held) => crate::chipflash::read(
                &ctx.chip,
                &ctx.chips,
                &crate::chipflash::StLink { probe: probe.as_deref() },
                &crate::chipflash::Known::with(&ctx.local),
            ),
        };
        return answer(request, text);
    }

    // Which board is under the clip, asked without the reset a read can fall back to, so
    // the page can ask every couple of seconds. uid is null when nothing answered, and
    // when a job has the probe.
    if path == "/api/chip/peek" {
        let Some(mut request) = post_only(request) else { return };
        let mut body = String::new();
        let _ = std::io::Read::read_to_string(&mut request.as_reader(), &mut body);
        let probe = crate::json::str_field(&body, "probe").filter(|p| !p.is_empty());
        let uid = match ctx.gate.take("looking at which board is on the probe") {
            Err(_) => None,
            Ok(_held) => crate::stm32::peek(probe.as_deref()),
        };
        let uid = uid.map(|u| format!("\"{}\"", esc(&u))).unwrap_or_else(|| String::from("null"));
        return answer(request, format!("{{\"ok\":true,\"uid\":{}}}", uid));
    }

    if path == "/api/chip/flash" {
        let Some(mut request) = post_only(request) else { return };
        let mut body = Vec::new();
        let _ = std::io::Read::read_to_end(&mut std::io::Read::take(request.as_reader(), MAX_UPLOAD + 1), &mut body);
        let text = match chip_flash(&url, body, &ctx) {
            Ok(()) => String::from("{\"ok\":true}"),
            Err(e) => failed(&e),
        };
        return answer(request, text);
    }

    // Asked for, not pushed, like the pull's: a reloaded page picks the job back up.
    if path == "/api/chip/job" {
        let body = {
            let s = ctx.chip.lock().unwrap();
            crate::chipflash::state_json(&s, crate::logfile::now_ms())
        };
        return answer(request, body);
    }

    // What the flight software will accept for a radio, as its own build wrote it down.
    // tree's table when there is a tree
    if path == "/api/radio" {
        match ctx.local.radio_text(true) {
            Ok((table, _)) => answer(request, table),
            Err(e) => {
                let _ = request.respond(Response::from_string(e).with_status_code(404));
            }
        }
        return;
    }

    if path == "/api/fsw" {
        return answer(request, ctx.local.state_json());
    }

    match assets::get(&path) {
        Some((body, ct)) => {
            // Revalidated on every load, so a restarted app never serves a page that a tab
            // cached from the build before it. Local and small: the cost is nothing
            let _ = request.respond(
                Response::from_data(body)
                    .with_header(header("Content-Type", ct))
                    .with_header(header("Cache-Control", "no-cache")),
            );
        }
        None => {
            let _ = request.respond(Response::from_string("not found").with_status_code(404));
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::assets;

    #[test]
    fn the_dashboard_is_embedded_with_the_right_content_types() {
        let (body, ct) = assets::get("/").unwrap();
        assert!(String::from_utf8_lossy(body).contains("DeSCENT"));
        assert_eq!(ct, "text/html; charset=utf-8");
        assert_eq!(assets::get("/js/app.js").unwrap().1, "text/javascript");
        assert_eq!(assets::get("/css/style.css").unwrap().1, "text/css");
        assert_eq!(
            assets::get("/vendor/fonts/ibm-plex-mono-latin-400-normal.woff2").unwrap().1,
            "font/woff2"
        );
        assert!(assets::get("/../Cargo.toml").is_none());
        assert!(assets::get("/nope.js").is_none());
    }

    #[test]
    fn ports_json_is_shaped_the_way_the_page_expects() {
        let ports = vec![PortInfo {
            key: "rx1".into(),
            port: "/dev/ttyUSB0".into(),
            usb: "10c4:ea60".into(),
            status: "open".into(),
            error: None,
            rx_id: None,
            rx_name: None,
            rx_fw: None,
            rx_kind: None,
            name: None,
            role: crate::serial::Role::Unknown,
            csid: None,
        }];
        let boards = vec![Board {
            port: "/dev/ttyACM0".into(),
            usb: "1a86:55d4".into(),
            label: "CH9102".into(),
            serial: "58A1".into(),
            key: "1a86:55d4:58A1".into(),
            state: "waiting".into(),
            name: "Left T-Beam".into(),
            role: "unknown",
            error: String::new(),
        }];
        let json = ports_json(&ports, &boards, Some("/tmp/a.log"));
        assert_eq!(json, "{\"ports\":[{\"key\":\"rx1\",\"port\":\"/dev/ttyUSB0\",\"usb\":\"10c4:ea60\",\"status\":\"open\",\"error\":null,\"rxId\":null,\"rxName\":null,\"rxFw\":null,\"rxKind\":null,\"name\":null,\"role\":\"unknown\",\"csid\":null}],\"boards\":[{\"port\":\"/dev/ttyACM0\",\"usb\":\"1a86:55d4\",\"label\":\"CH9102\",\"serial\":\"58A1\",\"state\":\"waiting\",\"name\":\"Left T-Beam\",\"rxId\":null,\"rxName\":null,\"rxFw\":null,\"rxLocalName\":null,\"role\":\"unknown\",\"csid\":null,\"error\":null}],\"log\":\"/tmp/a.log\"}");
    }

    #[test]
    fn a_port_being_read_says_which_receiver_is_on_it_and_what_it_is_called() {
        let ports = vec![PortInfo {
            key: "rx2".into(),
            port: "/dev/ttyUSB0".into(),
            usb: "10c4:ea60".into(),
            status: "open".into(),
            error: None,
            rx_id: Some("A4C1F3".into()),
            rx_name: Some("on the \"board\"".into()),
            rx_fw: Some("1.2.1".into()),
            rx_kind: None,
            name: Some("01".into()),
            role: crate::serial::Role::Receiver,
            csid: None,
        }];
        let board = |port: &str, name: &str| Board {
            port: port.into(),
            usb: "10c4:ea60".into(),
            label: "CP2102".into(),
            serial: "0001".into(),
            key: "10c4:ea60:0001".into(),
            state: "receiver".into(),
            name: name.into(),
            role: "receiver",
            error: String::new(),
        };
        let json = ports_json(&ports, &[board("/dev/ttyUSB0", "Left T-Beam"), board("/dev/ttyUSB1", "")], None);
        assert!(
            json.contains("{\"key\":\"rx2\",\"port\":\"/dev/ttyUSB0\",\"usb\":\"10c4:ea60\",\"status\":\"open\",\"error\":null,\"rxId\":\"A4C1F3\",\"rxName\":\"on the \\\"board\\\"\",\"rxFw\":\"1.2.1\",\"rxKind\":null,\"name\":\"01\",\"role\":\"receiver\",\"csid\":null}"),
            "{}",
            json
        );
        // The board on that port is the same receiver. What it was already called by its
        // USB serial stays under "name", so the name kept against the id has its own key.
        assert!(
            json.contains("\"state\":\"receiver\",\"name\":\"Left T-Beam\",\"rxId\":\"A4C1F3\",\"rxName\":\"on the \\\"board\\\"\",\"rxFw\":\"1.2.1\",\"rxLocalName\":\"01\",\"role\":\"receiver\""),
            "{}",
            json
        );
        // A board nobody is reading has said nothing about itself.
        assert!(json.contains("\"port\":\"/dev/ttyUSB1\",\"usb\":\"10c4:ea60\",\"label\":\"CP2102\",\"serial\":\"0001\",\"state\":\"receiver\",\"name\":\"\",\"rxId\":null,\"rxName\":null,\"rxFw\":null,\"rxLocalName\":null,\"role\":\"receiver\",\"csid\":null,\"error\":null}"), "{}", json);
    }

    fn pairs(v: &[(&str, &str)]) -> Vec<(String, String)> {
        v.iter().map(|(k, x)| (k.to_string(), x.to_string())).collect()
    }

    #[test]
    fn a_receiver_is_told_one_setting_and_its_frequency_only_inside_the_band() {
        assert_eq!(receiver_setting("{\"sf\":9}").unwrap(), "#SET,sf,9\n");
        assert_eq!(receiver_setting("{\"freq\":903.5}").unwrap(), "#SET,freq,903.5\n");
        assert_eq!(receiver_setting("{\"freq\":915}").unwrap(), "#SET,freq,915.0\n");
        assert!(receiver_setting("{\"sf\":13}").unwrap_err().contains("between 6 and 12"));
        assert!(receiver_setting("{\"freq\":868.1}").unwrap_err().contains("US band"));
        assert!(receiver_setting("{}").unwrap_err().contains("no spreading factor or frequency"));
    }

    #[test]
    fn the_settings_for_a_carried_image_come_all_or_not_at_all() {
        assert_eq!(settings_asked(&pairs(&[("uid", "x"), ("embedded", "flight")])).unwrap(), None);
        let mut all: Vec<(&str, &str)> = vec![("layout", "4"), ("csid", "9"), ("sf", "12"), ("dbm", "15"), ("downlink", "lora")];
        let per = [("fixed0", "60000"), ("follow0", "0"), ("soc0", "75,50,35,20"), ("socms0", "10000,30000,60000,120000,180000"),
            ("fixed1", "0"), ("follow1", "1"), ("soc1", "90, 60,30,5"), ("socms1", "1,2,3,4,5"),
            ("fixed2", "10000"), ("follow2", "0"), ("soc2", "75,50,35,20"), ("socms2", "10000,10000,10000,10000,10000"),
            ("fixed3", "50"), ("follow3", "0"), ("soc3", "75,50,35,20"), ("socms3", "50,50,50,50,50"),
            ("parkms", "120000"), ("parkgps", "0"), ("airmins", "60"), ("fixfirsts", "0"), ("fixmores", "420"), ("parkfixs", "90")];
        all.extend_from_slice(&per);
        let got = settings_asked(&pairs(&all)).unwrap().unwrap();
        assert_eq!((got.csid, got.sf, got.dbm, got.rates.len()), (9, 12, 15, 4));
        assert_eq!((got.park_ms, got.park_wakes, got.times), (120_000, 0, [60, 0, 420, 90]));
        assert_eq!(got.rates[1], crate::radio::RateRequest { fixed_ms: 0, follow: true, percent: vec![90, 60, 30, 5], interval_ms: vec![1, 2, 3, 4, 5] });
        assert_eq!(got.rates[0].fixed_ms, 60000);
        assert_eq!(got.rates[3].interval_ms, vec![50; 5]);
        let e = settings_asked(&pairs(&all[..all.len() - 7])).unwrap_err();
        assert!(e.contains("no air log battery intervals"), "{}", e);
        // LR-FHSS has no spreading factor to give, and its own values go together. A LoRa request
        // that carries them anyway writes none of them.
        assert_eq!(got.fhss, None);
        let ours = [("downlink", "lrfhss"), ("cr", "1/3"), ("headers", "2"), ("grid", "25.4"), ("bw", "8"), ("hop", "17"),
            ("devoff", "1"), ("slotboards", "40"), ("slotms", "12000")];
        let mut fhss: Vec<(&str, &str)> = vec![("layout", "6")];
        fhss.extend(all.iter().filter(|(k, _)| !["layout", "sf", "downlink"].contains(k)));
        fhss.extend_from_slice(&ours);
        let set = crate::fhss::Fhss::parse(["1/3", "2", "25.4", "8", "17", "1", "40", "12000"]).unwrap();
        assert_eq!(settings_asked(&pairs(&fhss)).unwrap().unwrap().fhss, Some(set));
        for (key, words) in crate::fhss::KEYS {
            let less: Vec<(&str, &str)> = fhss.iter().filter(|(k, _)| *k != key).copied().collect();
            assert_eq!(settings_asked(&pairs(&less)).unwrap_err(), format!("no {} given", words));
            let odd: Vec<(&str, &str)> = fhss.iter().map(|(k, v)| (*k, if *k == key { "x" } else { *v })).collect();
            assert!(settings_asked(&pairs(&odd)).unwrap_err().starts_with(&format!("the {} has to be", words)));
        }
        // the page from before the values sent a preset's number, with layout 4
        fhss[0].1 = "4";
        assert!(settings_asked(&pairs(&fhss)).unwrap_err().contains("reload"));
        let lora: Vec<(&str, &str)> = all.iter().chain(&ours[1..]).copied().collect();
        assert_eq!(settings_asked(&pairs(&lora)).unwrap().unwrap().fhss, None);
        let mut bad = all.clone();
        bad[4] = ("downlink", "fsk");
        let e = settings_asked(&pairs(&bad)).unwrap_err();
        assert!(e.contains("lora or lrfhss"), "{}", e);

        // LR-FHSS keeps its hops in the band, LoRa keeps the whole of it
        let a = crate::fhss::Fhss::parse(["2/3", "3", "3.9", "6", "256", "0", "0", "0"]).unwrap();
        let b = crate::fhss::Fhss::parse(["1/3", "3", "25.4", "8", "rotate", "1", "0", "0"]).unwrap();
        for (fhss, low, high, under, over) in [(a, "902.4", "927.6", "902.3", "927.7"), (b, "902.8", "927.2", "902.7", "927.3")] {
            for mhz in [low, high, "915.0"] {
                assert_eq!(build_options(&pairs(&[("mhz", mhz)]), Some(fhss)).unwrap().mhz(), mhz);
            }
            for mhz in [under, over, "902.0", "928.0"] {
                let e = build_options(&pairs(&[("mhz", mhz)]), Some(fhss)).unwrap_err();
                assert!(e.contains(&format!("{} MHz is outside {} to {} MHz", mhz, low, high)), "{}", e);
            }
        }
        for mhz in ["902.0", "928.0"] {
            assert_eq!(build_options(&pairs(&[("mhz", mhz)]), None).unwrap().mhz(), mhz);
        }
        // A page from before the parked values or the times still says layout 4: it is told to
        // reload, not given the firmware's defaults behind its back.
        for cut in [1, 4, 5, 6] {
            let e = settings_asked(&pairs(&all[..all.len() - cut])).unwrap_err();
            assert!(e.contains("older than the app") && e.contains("reload"), "{}", e);
        }
        // nor one from before the downlink, whose board may be on LR-FHSS
        let mut before = all.clone();
        before.remove(4);
        let e = settings_asked(&pairs(&before)).unwrap_err();
        assert!(e.contains("older than the app") && e.contains("reload"), "{}", e);
        let mut bad = all.clone();
        let last = bad.len() - 1;
        bad[last - 4] = ("parkgps", "1.5");
        assert!(settings_asked(&pairs(&bad)).unwrap_err().contains("parked wakes per GPS search has to be a whole number"));
        let mut bad = all.clone();
        bad[last] = ("parkfixs", "1 min");
        assert!(settings_asked(&pairs(&bad)).unwrap_err().contains("parked GPS search has to be a whole number"));
        // A tab from before layout 4 would have its transmit slots written as log rates. With
        // no layout or an older one it is told to reload.
        for stale in [&all[1..], &all[1..5]] {
            let e = settings_asked(&pairs(stale)).unwrap_err();
            assert!(e.contains("older than the app") && e.contains("reload"), "{}", e);
        }
        let mut old = all.clone();
        old[0] = ("layout", "3");
        assert!(settings_asked(&pairs(&old)).unwrap_err().contains("reload"));
        // Half a form is a missing field, named.
        let e = settings_asked(&pairs(&all[..9])).unwrap_err();
        assert!(e.contains("no air transmit gap"), "{}", e);
        let mut bad = all.clone();
        bad[1] = ("csid", "");
        let e = settings_asked(&pairs(&bad)).unwrap_err();
        assert!(e.contains("board id") && e.contains("whole number"), "{}", e);
        let mut bad = all.clone();
        bad[10] = ("follow1", "yes");
        assert!(settings_asked(&pairs(&bad)).unwrap_err().contains("air transmit battery flag is 0 or 1"));
        // the page's own words, not the slots' old ones
        let mut bad = all.clone();
        bad[6] = ("follow0", "2");
        let e = settings_asked(&pairs(&bad)).unwrap_err();
        assert!(e.contains("ground transmit battery flag") && !e.contains("waiting"), "{}", e);
        let mut bad = all.clone();
        bad[11] = ("soc1", "90,6x,30,5");
        assert!(settings_asked(&pairs(&bad)).unwrap_err().contains("whole numbers"));
    }

    #[test]
    fn an_lr_fhss_boards_settings_are_said_by_their_values() {
        let Ok(radio) = crate::radio::carried() else { return };
        let flat = |ms: i64| crate::radio::RateRequest { fixed_ms: ms, follow: false, percent: vec![75, 50, 35, 20], interval_ms: vec![ms; 5] };
        let fhss = crate::fhss::Fhss::parse(["1/3", "3", "25.4", "8", "rotate", "1", "40", "12000"]).unwrap();
        let wanted = crate::radio::Request {
            csid: 9, sf: 7, dbm: 14, rates: vec![flat(60_000), flat(0), flat(1000), flat(50)], park_ms: 0, park_wakes: 0, times: [0; 4], fhss: Some(fhss),
        };
        let words = settings_words(&radio.check(&wanted, "hp").unwrap());
        assert!(
            words.starts_with("set for board 9, LR-FHSS 1/3, 3 headers, 25.4 kHz grid over 1523.4 kHz, a rotating hop ID, device offset on, 40 boards per 12 s at 14 dBm; "),
            "{}",
            words
        );
        assert!(words.contains("air transmit every slot,") && !words.contains("back to back"), "{}", words);
    }

    #[test]
    fn a_carried_image_is_given_a_boards_settings_and_is_still_that_image() {
        // Whatever fsw/firmware held at build time. With no images there is nothing to try.
        let flight = crate::flight::carried();
        let Ok(radio) = crate::radio::carried() else { return };
        let known = crate::chipflash::Known::carried();
        let rr = |fixed_ms: i64| crate::radio::RateRequest { fixed_ms, follow: false, percent: vec![75, 50, 35, 20], interval_ms: vec![10_000, 30_000, 60_000, 120_000, 180_000] };
        let flat = |ms: i64| crate::radio::RateRequest { interval_ms: vec![ms; 5], ..rr(ms) };
        for image in flight.usable().into_iter().filter(|i| !i.lrfhss) {
            let power = if image.module == "hp" { 22 } else { 15 };
            let wanted = crate::radio::Request { csid: 9, sf: 12, dbm: power, rates: vec![rr(60_000), rr(500), flat(1000), flat(50)], park_ms: 0, park_wakes: 0, times: [0; 4], fhss: None };
            let (bytes, words) = set_for(image.bytes, image.module, &radio, &wanted).unwrap();
            assert_eq!(words, format!("set for board 9, SF12 at {} dBm; ground transmit every 60 s, log every 1 s; air transmit every 0.5 s, log every 0.05 s", power));
            assert_eq!(bytes.len(), image.bytes.len());
            match crate::settings::find_at(&bytes).unwrap() {
                (crate::settings::Found::Block(s), Some(_)) => {
                    assert_eq!((s.csid, s.module, s.sf, s.dbm as i64, s.set_by, s.tx_interval_ms), (9, image.module, 12, power, "tool", 500));
                }
                other => panic!("{}: {:?}", image.file, other),
            }
            // With a phase on the battery, the words say what that phase will follow.
            let mut on = wanted.clone();
            on.rates[0].follow = true;
            on.rates[3].follow = true;
            assert_eq!(
                set_for(image.bytes, image.module, &radio, &on).unwrap().1,
                format!("set for board 9, SF12 at {} dBm; ground transmit by battery: 10 s above 75 %, 30 s to 50 %, 60 s to 35 %, 120 s to 20 %, then 180 s (60 s when the gauge cannot be read), log every 1 s; air transmit every 0.5 s, log by battery: 0.05 s above 75 %, 0.05 s to 50 %, 0.05 s to 35 %, 0.05 s to 20 %, then 0.05 s (0.05 s when the gauge cannot be read)", power)
            );
            // A read of the board still says which image it is and which module it is for.
            let seen = crate::chipflash::recognise(&bytes, &known);
            assert_eq!((seen.kind, seen.module, seen.id.as_deref()), ("flight", Some(image.module), Some(image.id())));

            // What the firmware would turn down is refused here, in words, and nothing comes back.
            let other_modules = if image.module == "hp" { 10 } else { 20 };
            let e = set_for(image.bytes, image.module, &radio, &crate::radio::Request { dbm: other_modules, ..wanted.clone() }).unwrap_err();
            assert!(e.contains(&image.module.to_uppercase()) && e.contains("dBm"), "{}", e);
            assert!(set_for(image.bytes, image.module, &radio, &crate::radio::Request { csid: 0, ..wanted.clone() }).is_err());
            // The parked values go into the block, are said when set, and the firmware's ranges hold.
            let parked = crate::radio::Request { park_ms: 120_000, park_wakes: 5, ..wanted.clone() };
            let (bytes, words) = set_for(image.bytes, image.module, &radio, &parked).unwrap();
            assert!(words.ends_with("; parked, a wake every 120 s, a GPS search every 5 wakes"), "{}", words);
            let Ok((crate::settings::Found::Block(s), _)) = crate::settings::find_at(&bytes) else { panic!("{}", image.file) };
            assert_eq!((s.park_ms, s.park_wakes), (Some(120_000), Some(5)));
            let words = set_for(image.bytes, image.module, &radio, &crate::radio::Request { park_ms: 0, ..parked.clone() }).unwrap().1;
            assert!(words.ends_with("; parked, a wake as built, a GPS search every 5 wakes"), "{}", words);
            let e = set_for(image.bytes, image.module, &radio, &crate::radio::Request { park_ms: 1_000, ..wanted.clone() }).unwrap_err();
            assert!(e.contains("parked wake interval of 1000 ms"), "{}", e);
            // The times the same way, each said only when one of them is set.
            let timed = crate::radio::Request { times: [60, 0, 420, 90], ..wanted.clone() };
            let (bytes, words) = set_for(image.bytes, image.module, &radio, &timed).unwrap();
            assert!(words.ends_with(" log every 0.05 s; air minimum 60 s, time for a first fix as built, time for more fixes 420 s, parked GPS search 90 s"), "{}", words);
            let Ok((crate::settings::Found::Block(s), _)) = crate::settings::find_at(&bytes) else { panic!("{}", image.file) };
            assert_eq!(s.times, Some([60, 0, 420, 90]));
            let e = set_for(image.bytes, image.module, &radio, &crate::radio::Request { times: [0, 0, 0, 1801], ..wanted.clone() }).unwrap_err();
            assert!(e.contains("parked GPS search of 1801 s"), "{}", e);
            let slots = crate::fhss::Fhss::parse(["1/3", "3", "25.4", "8", "rotate", "1", "40", "12000"]).unwrap();
            let e = set_for(image.bytes, image.module, &radio, &crate::radio::Request { fhss: Some(slots), ..wanted.clone() }).unwrap_err();
            assert!(e.contains("layout 4 and LR-FHSS is layout 6"), "{}", e);
            let mut nonstop = wanted.clone();
            nonstop.rates[1].fixed_ms = 0;
            let words = set_for(image.bytes, image.module, &radio, &nonstop).unwrap().1;
            assert!(words.contains("air transmit back to back,"), "{}", words);
            let mut fast = wanted.clone();
            fast.rates[3].interval_ms[4] = 5;
            let e = set_for(image.bytes, image.module, &radio, &fast).unwrap_err();
            assert!(e.contains("air, below 20 %, log gap"), "{}", e);
            let mut zeros = wanted.clone();
            zeros.rates[1].fixed_ms = 0;
            zeros.rates[2] = flat(0);
            zeros.rates[3] = flat(0);
            assert_eq!(set_for(image.bytes, image.module, &radio, &zeros).unwrap().1,
                format!("set for board 9, SF12 at {} dBm; ground transmit every 60 s, log every reading; air transmit back to back, log every reading", power));
        }
    }

    #[test]
    fn health_is_shaped_the_way_a_launcher_reads_it() {
        let id = crate::flash::CHIPSAT_DUMP_ID;
        let flight = |fsw: bool| {
            format!(
                "\"flightImages\":{},\"flightBuild\":{},\"fswTree\":{}",
                crate::flight::carried().images_json(),
                crate::flight::carried().build_json(),
                fsw
            )
        };
        assert_eq!(
            health_json("0.4.0", 8790, Some("/tmp/a.log"), 2, 1, 1_791_216_000, false, true),
            format!("{{\"ok\":true,\"version\":\"0.4.0\",\"built\":1791216000,\"newerOnDisk\":false,\"port\":8790,\"dumpFirmware\":\"{}\",{},\"log\":\"/tmp/a.log\",\"boards\":2,\"receivers\":1}}", id, flight(true))
        );
        assert_eq!(
            health_json("0.4.0", 8765, None, 0, 0, 1_791_216_000, true, false),
            format!("{{\"ok\":true,\"version\":\"0.4.0\",\"built\":1791216000,\"newerOnDisk\":true,\"port\":8765,\"dumpFirmware\":\"{}\",{},\"log\":null,\"boards\":0,\"receivers\":0}}", id, flight(false))
        );
        // The build time is the one compiled into this binary.
        assert!(crate::opts::built() > 1_790_000_000, "{}", crate::opts::built());
        // A build that carries a dump image says which one, so a stale copy is visible.
        assert!(!id.is_empty(), "the dump firmware should be compiled in");
        // The version is the crate's, not a string typed twice.
        assert!(health_json(env!("CARGO_PKG_VERSION"), 1, None, 0, 0, 0, false, false)
            .contains(&format!("\"version\":\"{}\"", env!("CARGO_PKG_VERSION"))));
    }

    #[test]
    fn a_program_file_written_after_this_copy_started_is_a_newer_build_on_disk() {
        let started = std::time::UNIX_EPOCH + Duration::from_secs(1_791_216_000);
        let at = |secs: u64| Some(std::time::UNIX_EPOCH + Duration::from_secs(secs));
        // Built, then started: the file is older than the process, as it always is at first.
        assert!(!newer_on_disk(started, at(1_791_215_990)));
        assert!(!newer_on_disk(started, at(1_791_216_000)));
        // Rebuilt while it runs.
        assert!(newer_on_disk(started, at(1_791_216_001)));
        assert!(newer_on_disk(started, at(1_791_300_000)));
        // The file has gone, or was never found: nothing to say it is newer.
        assert!(!newer_on_disk(started, None));
    }

    #[test]
    fn a_quote_in_a_port_error_cannot_break_the_json() {
        let ports = vec![PortInfo {
            key: "rx1".into(),
            port: "/dev/ttyUSB0".into(),
            usb: "".into(),
            status: "error".into(),
            error: Some("bad \"thing\"\n".into()),
            rx_id: None,
            rx_name: None,
            rx_fw: None,
            rx_kind: None,
            name: None,
            role: crate::serial::Role::Unknown,
            csid: None,
        }];
        let json = ports_json(&ports, &[], None);
        assert!(json.contains("bad \\\"thing\\\"\\n"), "{}", json);
        assert!(json.ends_with("\"log\":null}"));
    }

    fn scratch(what: &str) -> PathBuf {
        let dir = std::env::temp_dir().join(format!("dg-{}-{}", what, std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        dir
    }

    fn written(path: &Path, body: &str, secs: u64) {
        std::fs::write(path, body).unwrap();
        let f = std::fs::File::options().write(true).open(path).unwrap();
        f.set_modified(std::time::UNIX_EPOCH + Duration::from_secs(secs)).unwrap();
    }

    #[test]
    fn the_pull_list_has_every_pull_folder_the_empty_ones_too() {
        let dir = scratch("pulls");
        let day = dir.join("2026-11-07").join("pulls");
        let good = day.join("1813-board15");
        std::fs::create_dir_all(&good).unwrap();
        written(&good.join("dump.txt"), "raw", 1_794_093_000);
        std::fs::write(good.join("ground.log"), "x").unwrap();
        std::fs::write(good.join("report.json"), "{}").unwrap();
        std::fs::write(good.join("board.txt"), "203237455543500D00060024\n").unwrap();
        let empty = day.join("1742-board15");
        std::fs::create_dir_all(&empty).unwrap();
        written(&empty.join("dump.txt"), "", 1_794_091_300);
        std::fs::create_dir_all(dir.join("descent-pull-2026-09-26T17-00-00-ttyACM1")).unwrap();
        std::fs::create_dir_all(dir.join("2026-11-07").join("logs")).unwrap();

        let json = pulls_json(&dir);
        let good = json.find("{\"name\":\"2026-11-07/pulls/1813-board15\",\"when\":1794093000,\"dumpBytes\":3,\"log\":true,\"report\":true,\"uid\":\"203237455543500D00060024\"}");
        let empty = json.find("{\"name\":\"2026-11-07/pulls/1742-board15\",\"when\":1794091300,\"dumpBytes\":0,\"log\":false,\"report\":false,\"uid\":null}");
        assert!(good.is_some() && empty.is_some() && good < empty, "newest first: {}", json);
        assert!(json.contains("{\"name\":\"descent-pull-2026-09-26T17-00-00-ttyACM1\","), "{}", json);
        assert!(json.contains("\"dumpBytes\":null,\"log\":false"), "{}", json);
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn the_log_list_has_session_logs_and_pulled_ones_newest_first() {
        let dir = scratch("logs");
        written(&dir.join("descent-ground-2026-09-22T19-30-00.log"), "abc", 1_790_100_000);
        written(&dir.join("descent-ground-2026-09-27T09-00-00.log"), "a", 1_790_500_000);
        std::fs::write(dir.join("notes.txt"), "not a log").unwrap();
        let pull = dir.join("descent-pull-2026-09-26T16-45-50-ttyACM1");
        std::fs::create_dir_all(&pull).unwrap();
        written(&pull.join("ground.log"), "abcde", 1_790_441_150);
        std::fs::write(pull.join("dump.txt"), "x").unwrap();
        // A pull that read nothing leaves a folder with no log in it, and a folder of any
        // other name is not one of ours whatever it holds.
        std::fs::create_dir_all(dir.join("descent-pull-2026-09-26T17-00-00-ttyACM1")).unwrap();
        std::fs::create_dir_all(dir.join("tiles")).unwrap();
        std::fs::write(dir.join("tiles").join("ground.log"), "x").unwrap();

        assert_eq!(
            logs_json(&dir, &crate::chips::Registry::empty()),
            "{\"logs\":[\
{\"name\":\"descent-ground-2026-09-27T09-00-00.log\",\"bytes\":1,\"when\":1790500000,\"kind\":\"session\"},\
{\"name\":\"descent-pull-2026-09-26T16-45-50-ttyACM1/ground.log\",\"bytes\":5,\"when\":1790441150,\"kind\":\"pull\"},\
{\"name\":\"descent-ground-2026-09-22T19-30-00.log\",\"bytes\":3,\"when\":1790100000,\"kind\":\"session\"}]}"
        );
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_file_is_served_from_the_data_folder_or_one_pull_folder_down() {
        let same = |n: &str| assert_eq!(log_name(n).as_deref(), Some(n), "{}", n);
        same("descent-ground-2026-09-22T19-30-00.log");
        same("descent-pull-2026-09-26T16-45-50-ttyACM1/ground.log");
        same("descent-pull-2026-09-26T16-45-50-ttyACM1/dump.txt");
        same("descent-pull-2026-09-26T16-45-50-ttyACM1/report.json");
        same("descent-pull-2026-09-26T16-45-50-ttyACM1/descent-ground-fsw-ttyACM1-2026-09-26T16-45-50.bin");
        // The page sends the name through encodeURIComponent, so the slash arrives as %2F.
        assert_eq!(
            log_name("descent-pull-2026-09-26T16-45-50-ttyACM1%2Fground.log").as_deref(),
            Some("descent-pull-2026-09-26T16-45-50-ttyACM1/ground.log")
        );
        assert_eq!(log_name("/a%20b.log").as_deref(), Some("a b.log"));

        for no in [
            "",
            "..",
            "../Cargo.toml",
            "%2e%2e%2FCargo.toml",
            "%2Fetc%2Fpasswd",
            "etc/passwd",
            "tiles/14",
            "descent-pull-x/../descent-ground.conf",
            "descent-pull-x%2F..%2Fdescent-ground.conf",
            "descent-pull-x/a/b",
            "descent-pull-x/",
            "descent-pull-x\\dump.txt",
            "descent-pull-x%5Cdump.txt",
            "a%",
            "a%zz",
            "%ff.log",
            "a%0D%0AX-Evil:%201.log",
            "a%00.log",
        ] {
            assert_eq!(log_name(no), None, "{:?} should have been refused", no);
        }
    }

    #[test]
    fn a_query_string_is_read_as_pairs_with_its_escapes_undone() {
        let q = query("/api/chip/flash?uid=0038002A5553500920393256&backup=0&name=my%20build%2B2%26more.bin").unwrap();
        assert_eq!(asked(&q, "uid"), Some("0038002A5553500920393256"));
        assert_eq!(asked(&q, "backup"), Some("0"));
        assert_eq!(asked(&q, "name"), Some("my build+2&more.bin"));
        assert_eq!(asked(&q, "force"), None);

        // A form writes a space as +, and a real + always arrives as %2B.
        let q = query("/x?name=flight+spare.bin&saved=descent-pull-x%2Fa.bin&force=1").unwrap();
        assert_eq!(asked(&q, "name"), Some("flight spare.bin"));
        assert_eq!(asked(&q, "saved"), Some("descent-pull-x/a.bin"));
        assert_eq!(asked(&q, "force"), Some("1"));

        // A key on its own, a value with = in it, and the first of two wins.
        let q = query("/x?force&name=a=b&name=second&=nothing&&").unwrap();
        assert_eq!(asked(&q, "force"), Some(""));
        assert_eq!(asked(&q, "name"), Some("a=b"));
        assert_eq!(q.len(), 4, "{:?}", q);

        assert_eq!(query("/api/chip/flash").unwrap(), Vec::new());
        assert_eq!(query("/api/chip/flash?").unwrap(), Vec::new());
        assert_eq!(query("/x?name=caf%C3%A9.bin").unwrap(), vec![("name".to_string(), "caf\u{e9}.bin".to_string())]);
        // An escape that does not decode, or decodes to something that is not text.
        for no in ["/x?name=a%", "/x?name=a%zz", "/x?name=%ff", "/x?na%me=1"] {
            assert_eq!(query(no), None, "{}", no);
        }
    }

    #[test]
    fn the_log_list_has_saved_images_and_says_which_board_when_the_name_does() {
        let dir = scratch("images");
        written(&dir.join("descent-ground-2026-09-27T09-00-00.log"), "a", 1_790_500_000);
        written(&dir.join("descent-image-20393256-Flight-spare-2-2026-09-28T10-00-00.bin"), "abcdef", 1_790_600_000);
        written(&dir.join("descent-ground-fsw-ttyACM1-2026-09-20T10-00-00.bin"), "abc", 1_789_900_000);
        // A receiver's backup is somebody else's kind of image, and so is anything
        // the operator left here.
        written(&dir.join("descent-ground-backup-ttyUSB0-2026-09-20T10-00-00.bin"), "x", 1_790_700_000);
        written(&dir.join("chipsat.bin"), "x", 1_790_700_000);

        let pull = dir.join("descent-pull-2026-09-26T16-45-50-left");
        std::fs::create_dir_all(&pull).unwrap();
        written(&pull.join("ground.log"), "abcde", 1_790_441_150);
        written(&pull.join("descent-fsw-2039abcd-left-2026-09-26T16-45-50.bin"), "ab", 1_790_441_100);
        // A pull that read nothing still saved what was on the board, under the older name.
        let empty = dir.join("descent-pull-2026-09-25T16-45-50-ttyACM1");
        std::fs::create_dir_all(&empty).unwrap();
        written(&empty.join("descent-ground-fsw-ttyACM1-2026-09-25T16-45-50.bin"), "abcd", 1_790_354_750);
        std::fs::write(empty.join("dump.txt"), "x").unwrap();

        // A name carries the end of the id. A board this laptop has read is given by its
        // whole id, which is what the page knows it by, and any other by what the name has.
        let mut chips = crate::chips::Registry::empty();
        chips.saw("0038002A5553500920393256", "unknown", 1).unwrap();
        assert_eq!(
            logs_json(&dir, &chips),
            "{\"logs\":[\
{\"name\":\"descent-image-20393256-Flight-spare-2-2026-09-28T10-00-00.bin\",\"bytes\":6,\"when\":1790600000,\"kind\":\"image\",\"uid\":\"0038002A5553500920393256\"},\
{\"name\":\"descent-ground-2026-09-27T09-00-00.log\",\"bytes\":1,\"when\":1790500000,\"kind\":\"session\"},\
{\"name\":\"descent-pull-2026-09-26T16-45-50-left/ground.log\",\"bytes\":5,\"when\":1790441150,\"kind\":\"pull\",\"uid\":\"2039ABCD\"},\
{\"name\":\"descent-pull-2026-09-26T16-45-50-left/descent-fsw-2039abcd-left-2026-09-26T16-45-50.bin\",\"bytes\":2,\"when\":1790441100,\"kind\":\"image\",\"uid\":\"2039ABCD\"},\
{\"name\":\"descent-pull-2026-09-25T16-45-50-ttyACM1/descent-ground-fsw-ttyACM1-2026-09-25T16-45-50.bin\",\"bytes\":4,\"when\":1790354750,\"kind\":\"image\"},\
{\"name\":\"descent-ground-fsw-ttyACM1-2026-09-20T10-00-00.bin\",\"bytes\":3,\"when\":1789900000,\"kind\":\"image\"}]}"
        );

        // Two boards whose ids end the same cannot be told apart by a name, so it is
        // left as the name has it.
        chips.saw("FFFFFFFFFFFFFFFF20393256", "unknown", 1).unwrap();
        assert!(logs_json(&dir, &chips).contains("\"kind\":\"image\",\"uid\":\"20393256\"}"));
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn the_log_list_reads_the_day_folders_beside_the_older_flat_names() {
        let dir = scratch("days");
        written(&dir.join("descent-ground-2026-10-17T18-02-58.log"), "old", 1_790_000_000);
        let day = dir.join("2026-10-18");
        for kind in ["logs", "pulls/1432-board9", "images", "clears/1125-board9", "receiver-images"] {
            std::fs::create_dir_all(day.join(kind)).unwrap();
        }
        written(&day.join("logs/1402-ground.log"), "ab", 1_790_100_000);
        written(&day.join("pulls/1432-board9/ground.log"), "abcde", 1_790_200_000);
        written(&day.join("pulls/1432-board9/1432-board9-0027003A.bin"), "abc", 1_790_199_000);
        std::fs::write(day.join("pulls/1432-board9/dump.txt"), "x").unwrap();
        written(&day.join("images/1101-2-board9-0027003A.bin"), "abcd", 1_790_150_000);
        // not listed: a clear's dump.txt, a receiver image, a folder that only looks like a day
        written(&day.join("clears/1125-board9/dump.txt"), "x", 1_790_160_000);
        written(&day.join("receiver-images/1647-ttyACM0.bin"), "x", 1_790_300_000);
        std::fs::create_dir_all(dir.join("2026-10-1x/logs")).unwrap();
        written(&dir.join("2026-10-1x/logs/1402-ground.log"), "x", 1_790_400_000);

        assert_eq!(
            logs_json(&dir, &crate::chips::Registry::empty()),
            "{\"logs\":[\
{\"name\":\"2026-10-18/pulls/1432-board9/ground.log\",\"bytes\":5,\"when\":1790200000,\"kind\":\"pull\",\"uid\":\"0027003A\"},\
{\"name\":\"2026-10-18/pulls/1432-board9/1432-board9-0027003A.bin\",\"bytes\":3,\"when\":1790199000,\"kind\":\"image\",\"uid\":\"0027003A\"},\
{\"name\":\"2026-10-18/images/1101-2-board9-0027003A.bin\",\"bytes\":4,\"when\":1790150000,\"kind\":\"image\",\"uid\":\"0027003A\"},\
{\"name\":\"2026-10-18/logs/1402-ground.log\",\"bytes\":2,\"when\":1790100000,\"kind\":\"session\"},\
{\"name\":\"descent-ground-2026-10-17T18-02-58.log\",\"bytes\":3,\"when\":1790000000,\"kind\":\"session\"}]}"
        );

        for yes in [
            "2026-10-18/logs/1402-ground.log",
            "2026-10-18/pulls/1432-board9/ground.log",
            "2026-10-18/pulls/1432-board9/dump.txt",
            "2026-10-18/clears/1125-board9/dump.txt",
            "2026-10-18/images/1101-2-board9-0027003A.bin",
        ] {
            assert_eq!(log_name(yes).as_deref(), Some(yes), "{}", yes);
        }
        assert_eq!(log_name("2026-10-18%2Fpulls%2F1432-board9%2Fground.log").as_deref(), Some("2026-10-18/pulls/1432-board9/ground.log"));
        for no in [
            "2026-10-18/pulls/1432-board9/x/y",
            "2026-10-18/logs/a/b",
            "2026-10-18/receiver-images/1647-ttyACM0.bin",
            "2026-10-18/tiles/a",
            "2026-10-1x/logs/1402-ground.log",
            "2026-10-18/pulls/../../descent-ground.conf",
            "2026-10-18//logs/a.log",
            "D:descent-ground.conf",
            "2026-10-18/logs/1402-ground.log:stream",
        ] {
            assert_eq!(log_name(no), None, "{:?} should have been refused", no);
        }
        assert!(is_image("2026-10-18/images/1101-2-board9-0027003A.bin"));
        assert!(is_image("2026-10-18/pulls/1432-board9/1432-board9-0027003A.bin"));
        assert!(!is_image("2026-10-18/receiver-images/1647-ttyACM0.bin"));
        assert!(is_image("2026-10-18/clears/1125-board9/1125-board9-0027003A.bin"), "a clear's image can be a board's newest");
        assert!(!is_image("2026-10-18/logs/1402-ground.log"));
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_pull_with_no_image_left_beside_it_still_says_which_board() {
        let dir = scratch("pullboard");
        let day = dir.join("2026-10-18");
        for d in ["pulls/1432-board9", "pulls/1437-x", "pulls/1440-ttyUSB0", "clears/1125-board12"] {
            std::fs::create_dir_all(day.join(d)).unwrap();
        }
        // board from board.txt, from a list name, and none
        written(&day.join("pulls/1437-x/ground.log"), "a", 1_790_300_000);
        std::fs::write(day.join("pulls/1437-x/board.txt"), "2032374555435010002C002E\n").unwrap();
        written(&day.join("pulls/1432-board9/ground.log"), "a", 1_790_200_000);
        written(&day.join("pulls/1440-ttyUSB0/ground.log"), "a", 1_790_100_000);
        written(&day.join("clears/1125-board12/1125-board12-002C002E.bin"), "ab", 1_790_000_000);
        let mut chips = crate::chips::Registry::empty();
        chips.saw("20343542323250010027003A", "dump", 1).unwrap();
        chips.set_name("20343542323250010027003A", "9").unwrap();
        chips.saw("2032374555435010002C002E", "flight", 1).unwrap();
        assert_eq!(
            logs_json(&dir, &chips),
            "{\"logs\":[\
{\"name\":\"2026-10-18/pulls/1437-x/ground.log\",\"bytes\":1,\"when\":1790300000,\"kind\":\"pull\",\"uid\":\"2032374555435010002C002E\"},\
{\"name\":\"2026-10-18/pulls/1432-board9/ground.log\",\"bytes\":1,\"when\":1790200000,\"kind\":\"pull\",\"uid\":\"20343542323250010027003A\"},\
{\"name\":\"2026-10-18/pulls/1440-ttyUSB0/ground.log\",\"bytes\":1,\"when\":1790100000,\"kind\":\"pull\"},\
{\"name\":\"2026-10-18/clears/1125-board12/1125-board12-002C002E.bin\",\"bytes\":2,\"when\":1790000000,\"kind\":\"image\",\"uid\":\"2032374555435010002C002E\"}]}"
        );
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn every_image_the_list_offers_can_be_fetched_and_put_back_and_nothing_else_can() {
        for yes in [
            "descent-image-20393256-Flight-spare-2-2026-09-28T10-00-00.bin",
            "descent-ground-fsw-ttyACM1-2026-09-20T10-00-00.bin",
            "descent-pull-2026-09-26T16-45-50-left/descent-fsw-2039abcd-left-2026-09-26T16-45-50.bin",
            "descent-pull-2026-09-25T16-45-50-ttyACM1/descent-ground-fsw-ttyACM1-2026-09-25T16-45-50.bin",
        ] {
            assert!(is_image(yes), "{}", yes);
            assert_eq!(log_name(yes).as_deref(), Some(yes), "{}", yes);
            assert!(data_file(yes), "{}", yes);
            assert_eq!(content_type(yes), "application/octet-stream");
        }
        for no in [
            "descent-ground-backup-ttyUSB0-2026-09-20T10-00-00.bin",
            "chipsat.bin",
            "descent-ground-2026-09-27T09-00-00.log",
            "descent-pull-2026-09-26T16-45-50-left/ground.log",
            "descent-pull-2026-09-26T16-45-50-left/dump.txt",
            "tiles/a.bin",
            "descent-fsw-20393256-x.bin.log",
            "",
        ] {
            assert!(!is_image(no), "{}", no);
        }
        // Walking out of the data folder is refused before it is asked whether it is an image.
        assert!(!data_file("descent-pull-x/../../descent-fsw-20393256-x.bin"));
        assert!(!data_file("../descent-fsw-20393256-x.bin"));
    }

    #[test]
    fn the_probe_list_says_which_ones_this_user_can_open() {
        use crate::stm32::Probe;
        assert_eq!(probes_json(&[]), "{\"probes\":[]}");
        let list = vec![
            Probe { serial: "002A00".into(), kind: "STLink V3".into(), access: true },
            Probe { serial: "".into(), kind: "STLink \"V2\"".into(), access: false },
        ];
        assert_eq!(
            probes_json(&list),
            "{\"probes\":[{\"serial\":\"002A00\",\"kind\":\"STLink V3\",\"access\":true},{\"serial\":\"\",\"kind\":\"STLink \\\"V2\\\"\",\"access\":false}]}"
        );
    }

    fn sha256(bytes: &[u8]) -> String {
        use sha2::{Digest, Sha256};
        Sha256::digest(bytes).iter().map(|b| format!("{:02x}", b)).collect()
    }

    #[test]
    fn the_firmware_ids_health_reports_are_the_start_of_each_images_sha256() {
        // The flight repo publishes a sha256 for every image it builds, so an id that is
        // the start of one can be held against it.
        let dump = crate::flash::CHIPSAT_DUMP.expect("the dump firmware should be compiled in");
        let id = &sha256(dump)[..16];
        assert_eq!(crate::flash::CHIPSAT_DUMP_ID, id);
        let health = health_json("0.4.0", 8765, None, 0, 0, 0, false, false);
        assert!(health.contains(&format!("\"dumpFirmware\":\"{}\",", id)), "{}", health);

        for image in &crate::flight::carried().images {
            assert_eq!(image.sha256, sha256(image.bytes), "{}", image.file);
            assert!(
                health.contains(&format!(
                    "{{\"id\":\"{}\",\"module\":\"{}\",{}\"bytes\":{}}}",
                    &sha256(image.bytes)[..16],
                    image.module,
                    if image.lrfhss { "\"downlink\":\"lrfhss\"," } else { "" },
                    image.bytes.len()
                )),
                "{}",
                health
            );
        }
    }

    #[test]
    fn the_name_a_file_is_saved_under_is_fit_for_a_header() {
        assert_eq!(
            save_name("descent-pull-2026-09-26T16-45-50-ttyACM1/ground.log"),
            "descent-pull-2026-09-26T16-45-50-ttyACM1-ground.log"
        );
        assert_eq!(save_name("a \"b\" \u{e9}.log"), "a _b_ _.log");
    }

    #[test]
    fn a_saved_image_is_not_sent_as_text() {
        assert_eq!(content_type("descent-ground-2026-09-22T19-30-00.log"), "text/plain; charset=utf-8");
        assert_eq!(content_type("descent-pull-x/dump.txt"), "text/plain; charset=utf-8");
        assert_eq!(content_type("descent-pull-x/report.json"), "application/json");
        assert_eq!(content_type("descent-pull-x/descent-ground-fsw-ttyACM1.bin"), "application/octet-stream");
    }

    // Nothing here opens a port or a probe: no board is listed and there is no fsw tree.
    fn quiet_ctx(data: &Path) -> Arc<Ctx> {
        let (tx, _rx) = std::sync::mpsc::channel();
        let broadcast = Broadcast::new();
        Arc::new(Ctx {
            hub: Arc::new(Mutex::new(Hub::new(tx))),
            broadcast: broadcast.clone(),
            log: Arc::new(Mutex::new(None)),
            dir: data.to_path_buf(),
            data: data.to_path_buf(),
            port: 0,
            pull: crate::pull::shared(),
            chips: Arc::new(Mutex::new(crate::chips::Registry::load(data))),
            chip: crate::chipflash::shared(),
            gate: crate::stm32::Gate::new(),
            exe: None,
            started: std::time::SystemTime::now(),
            local: Arc::new(crate::localfw::Local::new(
                None,
                data,
                Box::new(crate::localfw::RealBuilder),
                crate::localfw::Carried::this_build(),
            )),
            live: Arc::new(crate::stream::Stream::with_out(
                crate::stream::Model::new(crate::stream::ModelSettings::default(), crate::stream::LIVE_MAX_POINTS),
                broadcast,
            )),
            replays: crate::replay::Replays::idle_only(),
            programs: Vec::new(),
        })
    }

    #[test]
    fn a_get_does_not_start_a_new_session_log() {
        use tiny_http::{Method, TestRequest};
        let data = scratch("rotate");
        let ctx = quiet_ctx(&data);
        let get = TestRequest::new().with_method(Method::Get).with_path("/api/log/rotate");
        handle(get.into(), ctx.clone());
        assert!(ctx.log.lock().unwrap().is_none());
        assert_eq!(std::fs::read_dir(&data).unwrap().count(), 0);

        let post = TestRequest::new().with_method(Method::Post).with_path("/api/log/rotate");
        handle(post.into(), ctx.clone());
        assert!(ctx.log.lock().unwrap().is_some());
        let _ = std::fs::remove_dir_all(&data);
    }

    // what the app wrote to a console port
    struct Wire(Arc<Mutex<Vec<u8>>>);
    impl std::io::Write for Wire {
        fn write(&mut self, buf: &[u8]) -> std::io::Result<usize> {
            self.0.lock().unwrap().extend_from_slice(buf);
            Ok(buf.len())
        }
        fn flush(&mut self) -> std::io::Result<()> {
            Ok(())
        }
    }

    #[test]
    fn the_bench_radio_button_writes_r_to_the_port_the_page_names() {
        let data = scratch("bench-radio");
        let ctx = quiet_ctx(&data);
        let sent = Arc::new(Mutex::new(Vec::new()));
        {
            let mut hub = ctx.hub.lock().unwrap();
            // listed under its USB key as poll() lists it, and opened under the port's key
            hub.pretend_plugged(crate::serial::Board {
                port: "/dev/ttyACM1".into(),
                usb: "0483:3754".into(),
                label: "STLINK-V3".into(),
                serial: "002F0028".into(),
                key: "0483:3754:002F0028".into(),
                state: "receiver".into(),
                name: String::new(),
                role: "console",
                error: String::new(),
            });
            hub.pretend_open_writing("rx2", "/dev/ttyACM1", Some(Box::new(Wire(sent.clone()))));
        }
        let port = serving(ctx.clone());
        let (_, body) = call_text(port, "POST", "/api/bench/radio?port=%2Fdev%2FttyACM1", "");
        assert_eq!(body, "{\"ok\":true}");
        assert_eq!(*sent.lock().unwrap(), b"R");
        let (_, body) = call_text(port, "POST", "/api/bench/radio?port=%2Fdev%2FttyACM0", "");
        assert!(body.contains("not being read"), "{}", body);
        let _ = std::fs::remove_dir_all(&data);
    }

    #[test]
    fn the_bench_send_box_writes_one_short_printable_line() {
        let data = scratch("bench-send");
        let ctx = quiet_ctx(&data);
        let sent = Arc::new(Mutex::new(Vec::new()));
        {
            let mut hub = ctx.hub.lock().unwrap();
            hub.pretend_plugged(crate::serial::Board {
                port: "/dev/ttyACM1".into(),
                usb: "0483:3754".into(),
                label: "STLINK-V3".into(),
                serial: "002F0028".into(),
                key: "0483:3754:002F0028".into(),
                state: "receiver".into(),
                name: String::new(),
                role: "console",
                error: String::new(),
            });
            hub.pretend_open_writing("rx2", "/dev/ttyACM1", Some(Box::new(Wire(sent.clone()))));
            hub.pretend_plugged(crate::serial::Board {
                port: "/dev/ttyACM2".into(),
                usb: "1209:5741".into(),
                label: "ArduPilot".into(),
                serial: "1".into(),
                key: "1209:5741:1".into(),
                state: "receiver".into(),
                name: String::new(),
                role: "console",
                error: String::new(),
            });
        }
        let port = serving(ctx.clone());
        let (_, body) = call_text(port, "POST", "/api/bench/send?port=%2Fdev%2FttyACM1&line=+sf+12+", "");
        assert_eq!(body, "{\"ok\":true}");
        assert_eq!(*sent.lock().unwrap(), b"sf 12\n");

        let long = format!("/api/bench/send?port=%2Fdev%2FttyACM1&line={}", "a".repeat(41));
        for path in [long.as_str(), "/api/bench/send?port=%2Fdev%2FttyACM1&line=tx%0Aon", "/api/bench/send?port=%2Fdev%2FttyACM1&line="] {
            let (_, body) = call_text(port, "POST", path, "");
            assert!(body.contains("1 to 40 printable"), "{}: {}", path, body);
        }
        let (_, body) = call_text(port, "POST", "/api/bench/send?port=%2Fdev%2FttyACM2&line=help", "");
        assert!(body.contains("flight controller"), "{}", body);
        let (_, body) = call_text(port, "POST", "/api/bench/send?port=%2Fdev%2FttyACM0&line=help", "");
        assert!(body.contains("not being read"), "{}", body);
        let (status, _) = call(port, "GET", "/api/bench/send?port=%2Fdev%2FttyACM1&line=help", b"");
        assert_eq!(status, 405);
        assert_eq!(*sent.lock().unwrap(), b"sf 12\n", "nothing refused reached the port");
        let _ = std::fs::remove_dir_all(&data);
    }

    // ---------- the stream, model settings, history, replay and CSV, over a real socket ----------
    use crate::stream::test_packet;
    use tungstenite::WebSocket;

    fn serving(ctx: Arc<Ctx>) -> u16 {
        let server = Server::http("127.0.0.1:0").unwrap();
        let port = server.server_addr().to_ip().unwrap().port();
        std::thread::spawn(move || serve(server, ctx));
        port
    }

    // (status, body)
    fn call(port: u16, method: &str, path: &str, body: &[u8]) -> (u16, Vec<u8>) {
        use std::io::{Read, Write};
        let mut s = std::net::TcpStream::connect(("127.0.0.1", port)).unwrap();
        s.set_read_timeout(Some(Duration::from_secs(10))).unwrap();
        write!(s, "{} {} HTTP/1.0\r\nContent-Length: {}\r\n\r\n", method, path, body.len()).unwrap();
        s.write_all(body).unwrap();
        let mut got = Vec::new();
        s.read_to_end(&mut got).unwrap();
        let at = got.windows(4).position(|w| w == b"\r\n\r\n").unwrap();
        let status = String::from_utf8_lossy(&got[9..12]).parse().unwrap();
        (status, got[at + 4..].to_vec())
    }

    fn call_text(port: u16, method: &str, path: &str, body: &str) -> (u16, String) {
        let (s, b) = call(port, method, path, body.as_bytes());
        (s, String::from_utf8(b).unwrap())
    }

    #[test]
    fn a_pull_at_a_rate_the_dump_firmware_does_not_take_is_refused_before_anything_starts() {
        let data = std::env::temp_dir().join(format!("dg-pull-baud-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&data);
        std::fs::create_dir_all(&data).unwrap();
        let ctx = quiet_ctx(&data);
        let port = serving(ctx.clone());
        let (_, body) = call_text(port, "POST", "/api/pull", "{\"port\":\"/dev/ttyUSB0\",\"keepFsw\":1,\"baud\":9600}");
        assert_eq!(body, "{\"ok\":false,\"error\":\"9600 baud is not a rate the dump firmware takes. It takes 115200, 230400, 460800, 921600, 1000000, 2000000\"}");
        let (_, body) = call_text(port, "POST", "/api/pull", "{\"port\":\"/dev/ttyUSB0\",\"baud\":\"fast\"}");
        assert!(body.contains("baud has to be a number"), "{}", body);
        assert!(!ctx.pull.lock().unwrap().running);
        let _ = std::fs::remove_dir_all(&data);
    }

    // Only the refusal: a quit that is taken ends the process the tests run in
    #[test]
    fn a_quit_waits_for_the_probe() {
        let data = scratch("quit");
        let ctx = quiet_ctx(&data);
        let port = serving(ctx.clone());
        let held = ctx.gate.take("pulling the log from /dev/ttyACM1").unwrap();
        let (status, body) = call_text(port, "POST", "/api/quit", "");
        assert_eq!((status, body.as_str()), (409, "{\"ok\":false,\"error\":\"the probe is busy pulling the log from /dev/ttyACM1, so wait for that to finish\"}"));
        assert_eq!(
            quit("127.0.0.1", port).unwrap_err(),
            format!("port {} would not stop: the probe is busy pulling the log from /dev/ttyACM1, so wait for that to finish", port)
        );
        drop(held);
        ctx.hub.lock().unwrap().release_for_flash("/dev/ttyDG-none").unwrap();
        let (status, body) = call_text(port, "POST", "/api/quit", "");
        assert_eq!((status, body.as_str()), (409, "{\"ok\":false,\"error\":\"/dev/ttyDG-none is being flashed or read, so wait for that to finish\"}"));
        let _ = std::fs::remove_dir_all(&data);
    }

    // 127.0.0.2 stands for a LAN address: this computer's, and not the one 127.0.0.1 answers on
    #[cfg(target_os = "linux")]
    #[test]
    fn a_copy_on_another_address_is_found_by_the_url_file_or_the_host() {
        let dir = scratch("host");
        let server = Server::http(("127.0.0.2", 0)).unwrap();
        let port = server.server_addr().to_ip().unwrap().port();
        let ctx = quiet_ctx(&dir);
        std::thread::spawn(move || serve(server, ctx));
        let there = Some((String::from("127.0.0.2"), port));

        assert_eq!(running_port(&dir, "0.0.0.0", Some(port)), None);
        assert_eq!(running_port(&dir, "127.0.0.2", Some(port)), there);
        assert!(matches!(bind(&dir, "127.0.0.2", Some(port)), Ok(Bound::AlreadyRunning(h, p)) if Some((h.clone(), p)) == there));

        urlfile::write(&dir, &format!("http://127.0.0.2:{}/", port));
        assert_eq!(running_port(&dir, "0.0.0.0", Some(port)), there);
        // the port is free on this address, and a second copy would fight for the serial ports
        assert!(matches!(bind(&dir, "127.0.0.1", Some(port)), Ok(Bound::AlreadyRunning(h, p)) if Some((h.clone(), p)) == there));

        // left behind on another network: TEST-NET-1, which no computer has
        urlfile::write(&dir, &format!("http://192.0.2.1:{}/", port));
        let from = std::time::Instant::now();
        assert_eq!(running_port(&dir, "127.0.0.3", Some(port)), None);
        assert!(from.elapsed() < Duration::from_secs(1));
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_pull_refused_because_the_port_is_being_flashed_leaves_it_to_the_flash() {
        let dir = scratch("pull-claimed");
        let ctx = quiet_ctx(&dir);
        let port = serving(ctx.clone());
        ctx.hub.lock().unwrap().release_for_flash("/dev/ttyDG-none").unwrap();
        let (_, body) = call_text(port, "POST", "/api/pull", "{\"port\":\"/dev/ttyDG-none\"}");
        assert!(body.contains("already being flashed"), "{}", body);
        assert!(ctx.hub.lock().unwrap().is_flashing("/dev/ttyDG-none"));
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn check_answers_with_what_a_pull_says_and_stays_in_the_data_folder() {
        let data = std::env::temp_dir().join(format!("dg-check-api-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&data);
        let pull = data.join("2026-11-01").join("pulls").join("1945-board17");
        std::fs::create_dir_all(&pull).unwrap();
        let line = test_packet(17, 1, false);
        let hex = line.split(',').nth(2).unwrap();
        let mut slot = [0u8; 64];
        slot[0] = 0xA5;
        slot[3..7].copy_from_slice(&4122u32.to_le_bytes());
        slot[7..62].copy_from_slice(&crate::decode::hex_to_bytes(hex).unwrap());
        let crc = crate::dump::crc16(&slot[..62]);
        slot[62..].copy_from_slice(&crc.to_le_bytes());
        let dump = format!(
            "I BOOT 1 c0: settings from=block csid=17 module=hp sf=12 dbm=14 fixedms=0,1000,1000,0 soc=0,0,0,0\nraw 0 000000 {}\nfound 1 records, 1 good (0 time anchors), 0 bad, from 1 boots, log ends at address 0x40\n",
            crate::decode::bytes_to_hex(&slot)
        );
        std::fs::write(pull.join("dump.txt"), dump).unwrap();
        let port = serving(quiet_ctx(&data));

        let (s, body) = call_text(port, "GET", "/api/check/2026-11-01/pulls/1945-board17/dump.txt", "");
        assert_eq!(s, 200, "{}", body);
        assert!(body.contains("\"kind\":\"pull\""), "{}", body);
        assert!(body.contains("\"firstMs\":4122"), "{}", body);
        assert!(body.contains("from=block csid=17"), "{}", body);

        let (s, body) = call_text(port, "GET", "/api/check/2026-11-01/pulls/1945-board17/nothing.txt", "");
        assert_eq!(s, 404, "{}", body);
        assert!(body.contains("\"ok\":false"), "{}", body);
        let (s, _) = call_text(port, "GET", "/api/check/..%2F..%2Fetc%2Fpasswd", "");
        assert_eq!(s, 400);
        let _ = std::fs::remove_dir_all(&data);
    }

    fn socket(port: u16, path: &str) -> WebSocket<std::net::TcpStream> {
        let tcp = std::net::TcpStream::connect(("127.0.0.1", port)).unwrap();
        tcp.set_read_timeout(Some(Duration::from_secs(10))).unwrap();
        tungstenite::client(format!("ws://127.0.0.1:{}{}", port, path), tcp).unwrap().0
    }

    fn next(ws: &mut WebSocket<std::net::TcpStream>) -> Option<String> {
        loop {
            match ws.read() {
                Ok(tungstenite::Message::Text(t)) => return Some(t.to_string()),
                Ok(_) => continue,
                Err(_) => return None,
            }
        }
    }

    // Every message up to and with the first of that kind
    fn until(ws: &mut WebSocket<std::net::TcpStream>, kind: &str) -> Vec<String> {
        let mut out = Vec::new();
        while let Some(m) = next(ws) {
            let done = crate::json::str_field(&m, "kind").as_deref() == Some(kind);
            out.push(m);
            if done {
                return out;
            }
        }
        panic!("no {} after {:?}", kind, out);
    }

    fn kind(m: &str) -> String {
        crate::json::str_field(m, "kind").unwrap_or_default()
    }

    fn seqs(msgs: &[String]) -> Vec<i64> {
        msgs.iter().map(|m| int_field(m, "seq").unwrap()).collect()
    }

    // A session log as logfile.rs writes one
    fn session_log(lines: &[(u64, &str, String)]) -> String {
        let mut s = String::from("# descent-ground log v1 started 2026-10-17T14:02:00.000Z\n");
        for (t, rx, text) in lines {
            s.push_str(&format!("{}\t{}\t{}\n", t, rx, text));
        }
        s
    }

    #[test]
    fn a_new_socket_gets_the_snapshot_then_the_end_then_live_messages_in_seq() {
        let data = scratch("stream");
        let ctx = quiet_ctx(&data);
        // the snapshot is taken at the wall clock, as live times are
        let t0 = logfile::now_ms() as f64;
        ctx.live.line("rx1", t0, "HB,1000,0,0", true);
        ctx.live.line("rx1", t0 + 10.0, &test_packet(9, 1, false), true);
        ctx.live.line("rx2", t0 + 20.0, &test_packet(13, 4, false), true);
        let port = serving(ctx.clone());
        let mut ws = socket(port, "/api/stream");
        let snap = until(&mut ws, "snapshot-end");
        let kinds: Vec<String> = snap.iter().map(|m| kind(m)).collect();
        assert_eq!(kinds, ["settings", "unit", "unit", "receiver", "receiver", "line", "line", "line", "snapshot-end"]);
        assert_eq!(seqs(&snap), (0..9).collect::<Vec<i64>>());
        assert!(snap.iter().all(|m| m.contains("\"t\":")), "{:?}", snap);

        ctx.live.line("rx1", t0 + 1000.0, &test_packet(9, 2, false), true);
        let more = until(&mut ws, "receiver");
        assert_eq!(more.iter().map(|m| kind(m)).collect::<Vec<_>>(), ["line", "packet", "unit", "receiver"]);
        assert_eq!(seqs(&more), (9..13).collect::<Vec<i64>>());
        // the 1.3 page reads type, the 1.4 page kind, off the same live line
        assert!(more[0].contains("\"type\":\"line\",\"kind\":\"line\",\"rx\":\"rx1\""), "{}", more[0]);
        assert!(more[1].contains("\"csid\":9,\"label\":\"9\""), "{}", more[1]);

        // ports and flash frames go out as they did, with no seq
        ctx.broadcast.send(&crate::ws::ports_frame());
        assert_eq!(next(&mut ws).unwrap(), "{\"type\":\"ports\"}");

        // nothing new: no row; silence past 30 s: the row again as STALE
        ctx.live.tick(t0 + 2000.0);
        ctx.live.tick(t0 + 40000.0);
        let stale = next(&mut ws).unwrap();
        assert_eq!(int_field(&stale, "seq"), Some(13));
        assert!(stale.contains("\"state\":\"STALE\""), "{}", stale);
        let _ = std::fs::remove_dir_all(&data);
    }

    #[test]
    fn the_two_presets_are_read_and_saved_whole() {
        let data = scratch("presets");
        let port = serving(quiet_ctx(&data));
        let (s, first) = call_text(port, "GET", "/api/presets", "");
        assert!(s == 200 && first.contains("\"name\":\"Preset A\"") && first.contains("\"name\":\"Preset B\""), "{}", first);
        let two = "preset 2/3 3 3.9 6 256/299 0 100 8000 Lead\npreset 1/3 3 25.4 8 rotate 1 40 12000 Preset B\n";
        let (s, body) = call_text(port, "POST", "/api/presets", two);
        assert!(s == 200 && body.contains("\"name\":\"Lead\"") && body.contains("\"slotMs\":12000"), "{}", body);
        assert_eq!(call_text(port, "GET", "/api/presets", "").1, body);
        let (s, e) = call_text(port, "POST", "/api/presets", two.lines().next().unwrap());
        assert!(s == 400 && e.contains("two presets, and it has 1"), "{}", e);
        assert_eq!(call_text(port, "GET", "/api/presets", "").1, body);
        let _ = std::fs::remove_dir_all(&data);
    }

    #[test]
    fn model_settings_change_by_key_are_kept_and_every_viewer_hears() {
        let data = scratch("model");
        let ctx = quiet_ctx(&data);
        ctx.live.line("rx1", 1000.0, &test_packet(9, 1, false), true);
        let port = serving(ctx.clone());
        let (s, body) = call_text(port, "GET", "/api/model-settings", "");
        assert_eq!(s, 200);
        assert_eq!(body, crate::stream::ModelSettings::default().json());
        let mut ws = socket(port, "/api/stream");
        until(&mut ws, "snapshot-end");

        let (s, body) = call_text(port, "POST", "/api/model-settings", "{\"lostAfterMs\":120000,\"weakRssiDbm\":-100}");
        assert_eq!(s, 200);
        assert_eq!(
            body,
            "{\"lostAfterMs\":120000,\"staleIntervals\":3,\"staleMinMs\":5000,\"lowBatteryPct\":20,\"weakRssiDbm\":-100,\"accelSatMs2\":75,\"dedupeWindowMs\":1500}"
        );
        let heard = next(&mut ws).unwrap();
        assert!(heard.contains("\"kind\":\"settings\"") && heard.contains("\"lostAfterMs\":120000"), "{}", heard);
        // every row again, since state and issues follow the settings
        let row = next(&mut ws).unwrap();
        assert_eq!(kind(&row), "unit");
        assert_eq!(call_text(port, "GET", "/api/model-settings", "").1, body);
        let file = std::fs::read_to_string(data.join(crate::stream::SETTINGS_FILE)).unwrap();
        assert_eq!(crate::stream::ModelSettings::load(&data).json(), body, "{}", file);

        let (s, body) = call_text(port, "POST", "/api/model-settings", "{\"staleMinMs\":\"soon\"}");
        assert_eq!(s, 400);
        assert!(body.contains("\"ok\":false"), "{}", body);
        assert!(call_text(port, "GET", "/api/model-settings", "").1.contains("\"staleMinMs\":5000"));
        let _ = std::fs::remove_dir_all(&data);
    }

    #[test]
    fn history_is_there_for_a_unit_heard_and_404_for_one_not() {
        let data = scratch("history");
        let ctx = quiet_ctx(&data);
        ctx.live.line("rx1", 1000.0, &test_packet(9, 1, false), true);
        let port = serving(ctx);
        let (s, body) = call_text(port, "GET", "/api/history?label=9", "");
        assert_eq!(s, 200);
        assert!(body.starts_with("{\"t\":[1],\"counter\":[1],") && body.contains("\"rxHistory\":{\"rx1\":"), "{}", body);
        let (s, body) = call_text(port, "GET", "/api/history?label=12", "");
        assert_eq!(s, 404);
        assert!(body.contains("no unit 12"), "{}", body);
        let _ = std::fs::remove_dir_all(&data);
    }

    #[test]
    fn a_replay_has_its_own_fleet_and_stream_and_leaves_live_alone() {
        let data = scratch("replay");
        let ctx = quiet_ctx(&data);
        let t0 = 1790000000000.0;
        ctx.live.line("rx1", t0, &test_packet(9, 1, false), true);
        let live_rows = |t: f64| ctx.live.with(|m| m.fleet.rows(t).iter().map(|r| r.to_json()).collect::<Vec<_>>());
        let before = live_rows(t0 + 5.0);

        let mut lines = Vec::new();
        for k in 0..20u64 {
            lines.push((1790000100000 + k * 1000, "rxA", test_packet(9, 100 + k as u16, false)));
            lines.push((1790000100000 + k * 1000 + 5, "rxB", test_packet(13, 7 + k as u16, false)));
        }
        lines.push((1790000130000, "rxA", test_packet(13, 1, true)));
        std::fs::write(data.join("1402-ground.log"), session_log(&lines)).unwrap();

        let port = serving(ctx.clone());
        let mut live = socket(port, "/api/stream");
        until(&mut live, "snapshot-end");

        let (s, opened) = call_text(port, "POST", "/api/replay/open?path=1402-ground.log", "");
        assert_eq!(s, 200, "{}", opened);
        let id = crate::json::str_field(&opened, "id").unwrap();
        // read to the end on open, as Open log did
        assert!(opened.contains("\"position\":41,\"lines\":41,\"packets\":40,\"from\":1790000100000,\"t\":1790000130000,\"playing\":false"), "{}", opened);

        let mut rs = socket(port, &format!("/api/replay/{}/stream", id));
        let snap = until(&mut rs, "snapshot-end");
        assert_eq!(snap.iter().filter(|m| kind(m) == "unit").count(), 2);
        assert_eq!(seqs(&snap), (0..snap.len() as i64).collect::<Vec<_>>());

        let (s, _) = call_text(port, "POST", &format!("/api/replay/{}/seek", id), "{\"position\":0}");
        assert_eq!(s, 200);
        let again = until(&mut rs, "snapshot-end");
        assert_eq!(kind(&again[0]), "reset");
        assert_eq!(again.iter().map(|m| kind(m)).collect::<Vec<_>>(), ["reset", "settings", "snapshot-end"]);
        let n = snap.len() as i64;
        assert_eq!(seqs(&again), (n..n + 3).collect::<Vec<_>>());

        assert_eq!(call_text(port, "POST", &format!("/api/replay/{}/speed", id), "{\"speed\":1000000}").0, 200);
        assert_eq!(call_text(port, "POST", &format!("/api/replay/{}/speed", id), "{\"speed\":0}").0, 400);
        assert_eq!(call_text(port, "POST", &format!("/api/replay/{}/play", id), "").0, 200);
        ctx.replays.tick();
        let mut packets = 0;
        let mut last = n + 2;
        while packets < 41 {
            let m = next(&mut rs).unwrap();
            let seq = int_field(&m, "seq").unwrap();
            assert_eq!(seq, last + 1);
            last = seq;
            if kind(&m) == "packet" {
                packets += 1;
            }
        }
        let state = call_text(port, "GET", &format!("/api/replay/{}", id), "").1;
        assert!(state.contains("\"position\":41,") && state.contains("\"t\":1790000130000,\"playing\":false"), "{}", state);
        let (s, h) = call_text(port, "GET", &format!("/api/replay/{}/history?label=13", id), "");
        assert_eq!(s, 200);
        assert!(h.contains("\"rxHistory\":{\"rxB\":"), "{}", h);
        assert_eq!(call_text(port, "GET", &format!("/api/replay/{}/history?label=12", id), "").0, 404);

        // live: the same rows, nothing sent, no 13
        assert_eq!(live_rows(t0 + 5.0), before);
        assert_eq!(call_text(port, "GET", "/api/history?label=13", "").0, 404);
        live.get_mut().set_read_timeout(Some(Duration::from_millis(300))).unwrap();
        assert_eq!(next(&mut live), None);

        // the CSV and the log as the replay has them
        let (s, csv) = call_text(port, "GET", &format!("/api/replay/{}/csv", id), "");
        assert_eq!(s, 200);
        assert_eq!(csv.lines().count(), 41);
        assert_eq!(call_text(port, "GET", "/api/csv/1402-ground.log", "").1, csv);
        assert_eq!(call(port, "GET", &format!("/api/replay/{}/log", id), b"").1, std::fs::read(data.join("1402-ground.log")).unwrap());

        assert_eq!(call_text(port, "POST", &format!("/api/replay/{}/close", id), "").0, 200);
        assert_eq!(call_text(port, "GET", &format!("/api/replay/{}", id), "").0, 404);
        let _ = std::fs::remove_dir_all(&data);
    }

    #[test]
    fn several_files_go_up_in_one_body_and_are_merged_by_time() {
        let data = scratch("upload");
        let port = serving(quiet_ctx(&data));
        let a = session_log(&[(2000, "rxA", test_packet(9, 2, false)), (4000, "rxA", test_packet(9, 4, false))]);
        let b = session_log(&[(3000, "rxB", test_packet(13, 3, false))]);
        let path = format!("/api/replay/open?name=a.log&size={}&name=b.log&size={}", a.len(), b.len());
        let (s, opened) = call_text(port, "POST", &path, &(a.clone() + &b));
        assert_eq!(s, 200, "{}", opened);
        assert!(opened.contains("\"lines\":3,\"packets\":3,\"from\":2000,\"t\":4000"), "{}", opened);
        let id = crate::json::str_field(&opened, "id").unwrap();
        let log = call_text(port, "GET", &format!("/api/replay/{}/log", id), "").1;
        let order: Vec<&str> = log.lines().skip(1).map(|l| l.split('\t').nth(1).unwrap()).collect();
        assert_eq!(order, ["rxA", "rxB", "rxA"]);
        let (s, said) = call_text(port, "POST", &format!("/api/replay/open?name=a.log&size={}", a.len() + 5), &a);
        assert_eq!(s, 400);
        assert!(said.contains("\"ok\":false"), "{}", said);
        assert_eq!(call_text(port, "POST", "/api/replay/open?path=../x.log", "").0, 400);
        let _ = std::fs::remove_dir_all(&data);
    }

    #[cfg(unix)]
    #[test]
    fn the_programs_are_served_with_their_counts_and_turned_off_on_and_given_a_gain() {
        let data = scratch("programs");
        let (tx, _rx) = std::sync::mpsc::channel();
        let header = "#DG,RX,v1,id=EEF522,f=915.0,bw=125.0,cr=7,sync=0x12,pre=8,kind=sdr,sfs=10+11+12,gain=auto,fw=0.2.0";
        let programs = crate::command::start(&[], Some(&format!("echo '{}'; exec sleep 3174", header)), &data, &data, &tx);
        let Ok(mut ctx) = Arc::try_unwrap(quiet_ctx(&data)) else { panic!("the context is shared already") };
        ctx.programs = programs;
        let ctx = Arc::new(ctx);
        ctx.live.line("cmd:sdr", 1000.0, header, true);
        ctx.live.line("cmd:sdr", 2000.0, "HB,5024,0,0,ovf=0,drop=0,clip=0.00,sat=0,floor=-55.3", true);
        let port = serving(ctx.clone());

        let (s, body) = call_text(port, "GET", "/api/programs", "");
        assert_eq!(s, 200);
        assert!(body.starts_with("{\"sdrLine\":true,\"programs\":[{\"key\":\"cmd:sdr\",\"command\":\"echo"), "{}", body);
        assert!(body.contains("\"stats\":{\"beat\":{\"t\":2000,\"upMs\":5024,\"ovf\":0,\"drop\":0,\"clip\":0,\"sat\":0,\"floor\":-55.3},\"bySf\":[]}}]}"), "{}", body);

        assert_eq!(call_text(port, "GET", "/api/program/off", "{\"key\":\"cmd:sdr\"}").0, 405);
        let (_, said) = call_text(port, "POST", "/api/program/off", "{\"key\":\"cmd:1\"}");
        assert!(said.contains("no program \\\"cmd:1\\\""), "{}", said);
        let (_, said) = call_text(port, "POST", "/api/program/gain", "{\"key\":\"cmd:sdr\",\"gain\":\"9;x\"}");
        assert!(said.starts_with("{\"ok\":false,\"error\":\"a gain is auto"), "{}", said);
        assert_eq!(call_text(port, "POST", "/api/program/off", "{\"key\":\"cmd:sdr\"}").1, "{\"ok\":true,\"gone\":true}");
        assert!(call_text(port, "GET", "/api/programs", "").1.contains("\"on\":false"));
        assert_eq!(call_text(port, "POST", "/api/program/gain", "{\"key\":\"cmd:sdr\",\"gain\":\"20.7\"}").1, "{\"ok\":true,\"gone\":true}");
        let kept = std::fs::read_to_string(data.join(crate::command::FILE)).unwrap();
        assert!(kept.ends_with("on no\ngain 20.7\n"), "{}", kept);
        ctx.programs[0].end();
        let _ = std::fs::remove_dir_all(&data);
    }
}
