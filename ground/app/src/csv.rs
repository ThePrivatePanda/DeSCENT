// A log as a table, as web/js/exportcsv.js writes it: one row per packet that passes its
// CRC, a packet two receivers heard being two rows. Same columns and the same digits, so
// a sheet made from either lines up.
//
// A parked board's ground packet copies (decode::Ground) get rows too, with columns of their own
// after freq_err. A 55-byte packet's row stops at freq_err as it always has, so a sheet made before
// lines up with one made now; a ground row leaves counter to cell_pct empty.
use crate::decode::{fix_acc_m, fix_age_min, ground_key, js_num, sun_mv, Ground};
use crate::fleet::GROUND_BURST_MS;
use crate::lines::{js_number, parse_line, Info, Kind};

// The fields after csid, counter and validity, which lead the row: key, column name, and
// the decimals packet.js csvDecimals gives it (the field's own resolution)
const FIELDS: [(&str, &str, usize, usize); 21] = [
    ("lat", "lat", 0, 7),
    ("lon", "lon", 1, 7),
    ("gpsAlt", "gps_alt_m", 2, 3),
    ("envAlt", "baro_alt_m", 3, 2),
    ("ax", "ax", 4, 2),
    ("ay", "ay", 5, 2),
    ("az", "az", 6, 2),
    ("gx", "gx", 7, 1),
    ("gy", "gy", 8, 1),
    ("gz", "gz", 9, 1),
    ("mx", "mx", 10, 1),
    ("my", "my", 11, 1),
    ("mz", "mz", 12, 1),
    ("qi", "qi", 13, 5),
    ("qj", "qj", 14, 5),
    ("qk", "qk", 15, 5),
    ("qr", "qr", 16, 5),
    ("temp", "temp_c", 17, 2),
    ("pressure", "pressure_hpa", 18, 1),
    ("humidity", "humidity", 19, 2),
    ("battery", "cell_pct", 22, 1),
];
// Which validity bit each of FIELDS needs, in the same order (packet.js groups)
const GROUP_BIT: [usize; 21] = [4, 4, 4, 6, 0, 0, 0, 1, 1, 1, 2, 2, 2, 3, 3, 3, 3, 6, 6, 6, 5];

// Each code as sent and the range it stands for; copies_heard is how many copies of the row's burst
// the whole log holds, as the Live page merges them (fleet::GROUND_BURST_MS)
const GROUND_COLUMNS: [&str; 18] = [
    "ground_lat", "ground_lon", "charge_pct", "sun_top_code", "sun_top_mv_from", "sun_top_mv_to", "sun_bottom_code",
    "sun_bottom_mv_from", "sun_bottom_mv_to", "fix_age_code", "fix_age_min_from", "fix_age_min_to", "fix_acc_code",
    "fix_acc_m_from", "fix_acc_m_to", "ground_temp_c", "copy", "copies_heard",
];

pub fn columns() -> String {
    let mut c = vec!["time_ms", "time_utc", "source", "boot", "uptime_ms", "csid", "counter", "validity"];
    c.extend(FIELDS.iter().map(|f| f.1));
    c.extend(["rssi", "snr", "freq_err"]);
    c.extend(GROUND_COLUMNS);
    c.join(",")
}

// Number.prototype.toFixed, then trailing zeros off. toFixed rounds the exact binary
// value, half away from zero; Rust's {:.N} rounds half to even, so a tie is settled here.
fn fixed(v: f64, decimals: usize) -> String {
    if !v.is_finite() {
        return js_num(v).replace("null", "NaN");
    }
    let mut s = format!("{:.*}", decimals, v);
    let wide = format!("{:.*}", decimals + 30, v);
    // an exact tie shows as 5 then only zeros past the cut
    let tail = &wide[wide.len() - 30..];
    if tail.starts_with('5') && tail[1..].bytes().all(|b| b == b'0') {
        let step = 10f64.powi(-(decimals as i32));
        let away = if v < 0.0 { -step / 2.0 } else { step / 2.0 };
        s = format!("{:.*}", decimals, v + away);
    }
    if s.contains('.') {
        s = s.trim_end_matches('0').trim_end_matches('.').to_string();
    }
    if s == "-0" {
        "0".into()
    } else {
        s
    }
}

fn plain(v: f64) -> String {
    if v.is_finite() {
        js_num(v)
    } else {
        String::new()
    }
}

fn quoted(s: &str) -> String {
    if s.contains(['"', ',', '\r', '\n']) {
        format!("\"{}\"", s.replace('"', "\"\""))
    } else {
        s.to_string()
    }
}

// Date.prototype.toISOString; empty where new Date(t) is an invalid date
fn utc(t: f64) -> String {
    if !(t.abs() <= 8.64e15) {
        return String::new();
    }
    match chrono::DateTime::from_timestamp_millis(t.trunc() as i64) {
        Some(d) => {
            let y = chrono::Datelike::year(&d);
            let rest = d.format("-%m-%dT%H:%M:%S%.3fZ");
            if (0..=9999).contains(&y) {
                format!("{:04}{}", y, rest)
            } else {
                format!("{}{:06}{}", if y < 0 { '-' } else { '+' }, y.abs(), rest)
            }
        }
        None => String::new(),
    }
}

// The ground columns but copies_heard, which needs the whole log
fn ground_cells(g: &Ground) -> Vec<String> {
    let range = |r: Option<(f64, Option<f64>)>| match r {
        Some((from, to)) => [plain(from), to.map(plain).unwrap_or_default()],
        None => [String::new(), String::new()],
    };
    let (lat, lon) = if g.position() { (fixed(g.lat, 7), fixed(g.lon, 7)) } else { (String::new(), String::new()) };
    let [top_from, top_to] = range(sun_mv(g.sun_top));
    let [bottom_from, bottom_to] = range(sun_mv(g.sun_bottom));
    let [age_from, age_to] = range(fix_age_min(g.fix_age));
    let [acc_from, acc_to] = range(Some(fix_acc_m(g.fix_acc)));
    vec![
        lat,
        lon,
        g.charge_pct().map(|p| fixed(p, 1)).unwrap_or_default(),
        g.sun_top.to_string(),
        top_from,
        top_to,
        g.sun_bottom.to_string(),
        bottom_from,
        bottom_to,
        g.fix_age.to_string(),
        age_from,
        age_to,
        g.fix_acc.to_string(),
        acc_from,
        acc_to,
        g.temp_c().map(plain).unwrap_or_default(),
        g.copy.to_string(),
    ]
}

fn get<'a>(info: &'a Info, key: &str) -> Option<&'a str> {
    info.iter().find(|(k, _)| k == key).map(|(_, v)| v.as_str())
}

#[derive(Default)]
struct From {
    src: Option<Info>,
    boot: Option<String>,   // undefined in exportcsv.js when the boot line had no n
}

// events: (t ms, receiver, line text), in the order a replay reads them
pub fn to_csv<'a>(events: impl Iterator<Item = (f64, &'a str, &'a str)>) -> String {
    // rows in order, a ground row with its burst's index into bursts
    let mut rows: Vec<(String, Option<usize>)> = Vec::new();
    // (csid, bytes 1-10 less the copy, first t, copies heard as bits)
    let mut bursts: Vec<(u8, [u8; 10], f64, u8)> = Vec::new();
    let mut from: Vec<(String, From)> = Vec::new();
    for (t, rx, text) in events {
        let ev = parse_line(text);
        let slot = |from: &mut Vec<(String, From)>| -> usize {
            match from.iter().position(|(k, _)| k == rx) {
                Some(i) => i,
                None => {
                    from.push((rx.to_string(), From::default()));
                    from.len() - 1
                }
            }
        };
        let (d, rssi, snr, freq_err, more) = match &ev.kind {
            Kind::Device { kind: "source", info, .. } => {
                let i = slot(&mut from);
                from[i].1.src = Some(info.clone());
                continue;
            }
            Kind::Device { kind: "boot", info, .. } => {
                let i = slot(&mut from);
                from[i].1.boot = get(info, "n").map(String::from);
                continue;
            }
            Kind::Packet { decoded: Ok(d), rssi, snr, freq_err, more, .. } if d.crc_ok => (Some(d), *rssi, *snr, *freq_err, more),
            Kind::Ground { rssi, snr, freq_err, more, .. } => (None, *rssi, *snr, *freq_err, more),
            _ => continue,
        };
        let empty = From::default();
        let f = from.iter().find(|(k, _)| k == rx).map(|(_, f)| f).unwrap_or(&empty);
        let no_info = Info::new();
        let src = f.src.as_ref().unwrap_or(&no_info);
        // anything not anchored to GPS is a derived time, and as an ISO string it would
        // look exactly like a measured one
        let derived = get(src, "time_source").is_some_and(|s| !s.is_empty() && s != "anchor");
        let uptime0 = get(src, "uptime0_ms").map(js_number).unwrap_or(f64::NAN);
        let uptime = match more.as_ref().and_then(|m| get(m, "up")) {
            Some(up) => js_number(up),
            None => t - uptime0,
        };
        let mut row = vec![
            plain(t),
            if derived { String::new() } else { utc(t) },
            quoted(rx),
            f.boot.as_deref().map(quoted).unwrap_or_default(),
            plain(uptime),
        ];
        let Kind::Ground { bytes, ground: g, .. } = &ev.kind else {
            let d = d.unwrap();
            row.push(plain(d.values[21]));
            row.push(plain(d.values[20]));
            row.push(format!("{:02X}", d.values[23] as u32));
            // a reading the board marked invalid is left out, so nobody plots it
            for (k, (_, _, at, decimals)) in FIELDS.iter().enumerate() {
                row.push(if d.valid[GROUP_BIT[k]] { fixed(d.values[*at], *decimals) } else { String::new() });
            }
            row.push(plain(rssi));
            row.push(plain(snr));
            row.push(plain(freq_err));
            rows.push((row.join(","), None));
            continue;
        };
        row.push(g.csid.to_string());
        row.extend(std::iter::repeat(String::new()).take(2 + FIELDS.len()));
        row.push(plain(rssi));
        row.push(plain(snr));
        row.push(plain(freq_err));
        row.extend(ground_cells(g));
        let key = ground_key(bytes);
        let b = match bursts.iter().rposition(|b| b.0 == g.csid && b.1 == key && t - b.2 <= GROUND_BURST_MS) {
            Some(b) => b,
            None => {
                bursts.push((g.csid, key, t, 0));
                bursts.len() - 1
            }
        };
        bursts[b].3 |= 1 << g.copy;
        rows.push((row.join(","), Some(b)));
    }
    let mut out = columns();
    out.push('\n');
    for (row, burst) in rows {
        out.push_str(&row);
        if let Some(b) = burst {
            out.push_str(&format!(",{}", bursts[b].3.count_ones()));
        }
        out.push('\n');
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn fixed_is_to_fixed_with_the_zeros_off() {
        assert_eq!(fixed(42.4659609, 7), "42.4659609");
        assert_eq!(fixed(2.5, 2), "2.5");
        assert_eq!(fixed(-0.001, 2), "0");
        assert_eq!(fixed(1.0, 2), "1");
        // ties: toFixed goes away from zero, {:.N} would go to even
        assert_eq!(fixed(0.125, 2), "0.13");
        assert_eq!(fixed(-0.125, 2), "-0.13");
        assert_eq!(fixed(2.5, 0), "3");
    }

    #[test]
    fn the_columns_are_exportcsv_js_columns_then_the_ground_packets() {
        assert_eq!(
            columns(),
            concat!(
                "time_ms,time_utc,source,boot,uptime_ms,csid,counter,validity,lat,lon,gps_alt_m,baro_alt_m,ax,ay,az,gx,gy,gz,mx,my,mz,qi,qj,qk,qr,temp_c,pressure_hpa,humidity,cell_pct,rssi,snr,freq_err,",
                "ground_lat,ground_lon,charge_pct,sun_top_code,sun_top_mv_from,sun_top_mv_to,sun_bottom_code,sun_bottom_mv_from,sun_bottom_mv_to,",
                "fix_age_code,fix_age_min_from,fix_age_min_to,fix_acc_code,fix_acc_m_from,fix_acc_m_to,ground_temp_c,copy,copies_heard"
            )
        );
    }

    // Two copies of one burst, one heard twice, then a flight packet: the ground rows carry the
    // codes, their ranges and the burst's 2 copies; the flight row is the 32 cells it always was
    #[test]
    fn ground_packets_have_rows_and_columns_of_their_own() {
        let copy = |n: u8| {
            let mut b = crate::decode::hex_to_bytes("15275D3C4299C9F2B8087B77").unwrap();
            b[9] = b[9] & 0x1F | n << 5;
            b[11] = crate::decode::crc8(&b[..11]);
            format!("PKT,12,{},-101.0,7.25,-310,sf=7", crate::decode::bytes_to_hex(&b))
        };
        let flight = crate::stream::test_packet(9, 4, false);
        let lines = [(1000.0, "rx1", copy(0)), (1010.0, "rx2", copy(0)), (6000.0, "rx1", copy(3)), (7000.0, "rx1", flight)];
        let csv = to_csv(lines.iter().map(|(t, rx, text)| (*t, *rx, text.as_str())));
        let rows: Vec<&str> = csv.lines().collect();
        assert!(rows[0].ends_with(",rssi,snr,freq_err,ground_lat,ground_lon,charge_pct,sun_top_code,sun_top_mv_from,sun_top_mv_to,sun_bottom_code,sun_bottom_mv_from,sun_bottom_mv_to,fix_age_code,fix_age_min_from,fix_age_min_to,fix_acc_code,fix_acc_m_from,fix_acc_m_to,ground_temp_c,copy,copies_heard"));
        assert_eq!(
            rows[1],
            format!("1000,1970-01-01T00:00:01.000Z,rx1,,,21{},-101,7.25,-310,42.4433506,-76.5018797,80.6,3,4.5,6.75,14,389.239013671875,,2,2,4,2,4,6,21.5,0,2", ",".repeat(23))
        );
        assert!(rows[2].starts_with("1010,") && rows[2].ends_with(",21.5,0,2"));
        assert!(rows[3].ends_with(",21.5,3,2"));
        assert_eq!(rows[4].split(',').count(), 32);
        assert!(rows[4].starts_with("7000,1970-01-01T00:00:07.000Z,rx1,,,9,4,7F,"), "{}", rows[4]);
    }

    #[test]
    fn utc_is_to_iso_string() {
        assert_eq!(utc(1790000000123.0), "2026-09-21T14:13:20.123Z");
        assert_eq!(utc(f64::NAN), "");
    }

    // Not a fixture: the Rust half of the check against exportcsv.js on real logs, which
    // ground/tools/golden_csv.sh runs and diffs.
    // DG_GOLDEN_LIST=<file of paths> DG_GOLDEN_CSV_OUT=<folder> cargo test csv::tests::golden
    #[test]
    fn golden() {
        let Ok(list) = std::env::var("DG_GOLDEN_LIST") else { return };
        let Ok(out) = std::env::var("DG_GOLDEN_CSV_OUT") else { return };
        const BASE_MS: f64 = 1793232000000.0;   // as golden_csv.js
        let list = std::fs::read_to_string(&list).unwrap();
        for (n, path) in list.lines().filter(|l| !l.is_empty()).enumerate() {
            let bytes = std::fs::read(path).unwrap();
            let content = String::from_utf8_lossy(&bytes);
            let name = std::path::Path::new(path).file_name().unwrap().to_string_lossy();
            let events = crate::lines::merge_files(vec![crate::lines::log_events(&content, &name, BASE_MS)]);
            let csv = to_csv(events.iter().map(|e| (e.t, e.rx.as_str(), e.text)));
            std::fs::write(format!("{}/{}.rust.csv", out, n), csv).unwrap();
        }
    }
}
