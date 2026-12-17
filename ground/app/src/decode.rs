// The 55-byte telemetry packet, as web/js/packet.js reads it. Same field names, same
// scaling and the same f64 arithmetic, so a packet decoded here and one decoded in the
// page give the same numbers. Nothing here judges whether a value makes sense.
// Bytes 0-52 are data, 53-54 the CRC-16/CCITT-FALSE of bytes 0-52, little-endian.
//
// A 2.7.2 board sends the same 55 bytes with bytes 0-7 laid out another way: latitude and
// longitude in 24 bits (degrees x 2^23 / 90 and / 180, signed, little-endian), then the top and
// bottom sun sensors in 2 mV steps, 255 for no reading. Its CRC starts from SUN_CRC_INIT instead of
// 0xFFFF, and that is the only way to tell the two apart: the old start is tried first. Over 53
// bytes the two CRCs always differ by 0xE662, so no packet passes both.
#![allow(dead_code)]   // the server starts using it in the next part of the 1.4 split

pub const PACKET_LENGTH: usize = 55;
pub const DATA_LENGTH: usize = 53;
pub const SUN_CRC_INIT: u16 = 0x1D0F;   // CRC-16/SPI-FUJITSU's, kSunPacketCrcInit in the flight repo's constants.h

#[derive(Clone, Copy)]
enum Ty {
    I32,
    I16,
    U16,
    U8,
}

struct Field {
    key: &'static str,
    ty: Ty,
    scale: f64,
}

const fn f(key: &'static str, ty: Ty, scale: f64) -> Field {
    Field { key, ty, scale }
}

// Packet order, as FIELDS in packet.js
const FIELDS: [Field; 24] = [
    f("lat", Ty::I32, 1e7),
    f("lon", Ty::I32, 1e7),
    f("gpsAlt", Ty::I32, 1000.0),
    f("envAlt", Ty::I32, 100.0),
    f("ax", Ty::I16, 100.0),
    f("ay", Ty::I16, 100.0),
    f("az", Ty::I16, 100.0),
    f("gx", Ty::I16, 10.0),
    f("gy", Ty::I16, 10.0),
    f("gz", Ty::I16, 10.0),
    f("mx", Ty::I16, 10.0),
    f("my", Ty::I16, 10.0),
    f("mz", Ty::I16, 10.0),
    f("qi", Ty::I16, 32767.0),
    f("qj", Ty::I16, 32767.0),
    f("qk", Ty::I16, 32767.0),
    f("qr", Ty::I16, 32767.0),
    f("temp", Ty::I16, 100.0),
    f("pressure", Ty::U16, 10.0),
    f("humidity", Ty::U16, 100.0),
    f("counter", Ty::U16, 1.0),
    f("csid", Ty::U8, 1.0),
    // The gauge's state of charge in 0.5 % steps. From 2026-10-17 to 2026-12-03 the byte was the
    // cell voltage, (V - 2.5) * 100, so a log from then reads 3.7 V as 60 %
    f("battery", Ty::U8, 2.0),
    f("validity", Ty::U8, 1.0),
];

const CSID: usize = 21;
const VALIDITY: usize = 23;

// Validity bits, bit 0 first
pub const VALIDITY_KEYS: [&str; 8] = ["accel", "gyro", "mag", "quat", "gps", "soc", "env", "fresh"];

pub const ACCEL_SATURATION_MPS2: f64 = 75.0;

fn size(ty: Ty) -> usize {
    match ty {
        Ty::I32 => 4,
        Ty::I16 | Ty::U16 => 2,
        Ty::U8 => 1,
    }
}

fn offsets() -> [usize; 24] {
    let mut out = [0; 24];
    let mut at = 0;
    for (i, fl) in FIELDS.iter().enumerate() {
        out[i] = at;
        at += size(fl.ty);
    }
    out
}

#[derive(Debug, Clone, PartialEq)]
pub struct Decoded {
    pub crc_ok: bool,
    pub crc_received: u16,
    pub crc_calculated: u16,
    pub values: [f64; 24],   // in FIELDS order
    pub valid: [bool; 8],    // in VALIDITY_KEYS order
    pub saturated: bool,
    pub sun_mv: Option<[Option<f64>; 2]>,   // top and bottom, a 2.7.2 packet only. None inside for no reading
}

impl Decoded {
    pub fn value(&self, key: &str) -> Option<f64> {
        FIELDS.iter().position(|fl| fl.key == key).map(|i| self.values[i])
    }

    pub fn csid(&self) -> u8 {
        self.values[CSID] as u8
    }
}

// The 12-byte ground packet a parked board sends in copies instead (fsw app/Telemetry.h, built with
// CHIPSAT_PARKED_BURST): byte 0 the CSID, 1-3 and 4-6 latitude and longitude in 24 bits as a 2.7.2
// packet has them, 7-9 24 status bits (charge 6, sun top 4, sun bottom 4, fix age 4, fix accuracy 3,
// copy 3, from bit 0 up), 10 the temperature in 0.5 C from -40, 11 the CRC-8/SMBUS of bytes 0-10.
// Kept as the codes; ground_json gives the ranges they stand for beside them.
pub const GROUND_LENGTH: usize = 12;
// How many copies a burst holds (fsw config.h kParkedCopies). One number for every board until the
// board's settings say it
pub const GROUND_COPIES: u8 = 8;

#[derive(Debug, Clone, PartialEq)]
pub struct Ground {
    pub csid: u8,
    pub lat: f64,
    pub lon: f64,
    pub charge: u8,       // 0-62, 63 no reading
    pub sun_top: u8,      // 0-14, 15 no reading
    pub sun_bottom: u8,
    pub fix_age: u8,      // 0-14, 15 no position
    pub fix_acc: u8,      // 0-7
    pub copy: u8,         // 0-7
    pub temp: u8,         // 255 no reading
}

// polynomial 0x07, initial 0, no reflection, no final XOR
pub fn crc8(bytes: &[u8]) -> u8 {
    let mut crc = 0u8;
    for b in bytes {
        crc ^= b;
        for _ in 0..8 {
            crc = if crc & 0x80 != 0 { crc << 1 ^ 0x07 } else { crc << 1 };
        }
    }
    crc
}

// None for anything that is not 12 bytes with its CRC-8 right
pub fn decode_ground(bytes: &[u8]) -> Option<Ground> {
    if bytes.len() != GROUND_LENGTH || crc8(&bytes[..11]) != bytes[11] {
        return None;
    }
    let i24 = |o: usize| (i32::from_le_bytes([0, bytes[o], bytes[o + 1], bytes[o + 2]]) >> 8) as f64;
    let s = u32::from_le_bytes([bytes[7], bytes[8], bytes[9], 0]);
    Some(Ground {
        csid: bytes[0],
        lat: i24(1) * 90.0 / 8388608.0,
        lon: i24(4) * 180.0 / 8388608.0,
        charge: (s & 0x3F) as u8,
        sun_top: (s >> 6 & 0xF) as u8,
        sun_bottom: (s >> 10 & 0xF) as u8,
        fix_age: (s >> 14 & 0xF) as u8,
        fix_acc: (s >> 18 & 0x7) as u8,
        copy: (s >> 21 & 0x7) as u8,
        temp: bytes[10],
    })
}

// Bytes 1-10 with the copy number cleared: every copy of one wake has the same
pub fn ground_key(bytes: &[u8]) -> [u8; 10] {
    let mut key = [0u8; 10];
    key.copy_from_slice(&bytes[1..11]);
    key[8] &= 0x1F;
    key
}

impl Ground {
    pub fn position(&self) -> bool {
        self.lat != 0.0 || self.lon != 0.0
    }

    pub fn charge_pct(&self) -> Option<f64> {
        (self.charge != 63).then(|| self.charge as f64 * 100.0 / 62.0)
    }

    pub fn temp_c(&self) -> Option<f64> {
        (self.temp != 255).then(|| -40.0 + self.temp as f64 / 2.0)
    }
}

// What a sun code stands for, in mV: x1.5 a step from 2, the last open-ended. None for no reading
pub fn sun_mv(code: u8) -> Option<(f64, Option<f64>)> {
    match code {
        0 => Some((0.0, Some(2.0))),
        1..=13 => Some((2.0 * 1.5f64.powi(code as i32 - 1), Some(2.0 * 1.5f64.powi(code as i32)))),
        14 => Some((2.0 * 1.5f64.powi(13), None)),
        _ => None,
    }
}

// A fix age code in minutes: doubling from 1, the last open-ended. None for no position
pub fn fix_age_min(code: u8) -> Option<(f64, Option<f64>)> {
    match code {
        0 => Some((0.0, Some(1.0))),
        1..=13 => Some((2f64.powi(code as i32 - 1), Some(2f64.powi(code as i32)))),
        14 => Some((8192.0, None)),
        _ => None,
    }
}

pub fn fix_acc_m(code: u8) -> (f64, Option<f64>) {
    const FROM: [f64; 8] = [0.0, 2.0, 4.0, 6.0, 10.0, 15.0, 20.0, 30.0];
    (FROM[code as usize & 7], FROM.get(code as usize + 1).copied())
}

fn range_json(r: Option<(f64, Option<f64>)>) -> String {
    match r {
        Some((from, to)) => format!("[{},{}]", js_num(from), to.map_or(String::from("null"), js_num)),
        None => "null".into(),
    }
}

// The codes as sent, and beside each what it stands for: null where the board had no reading
pub fn ground_json(g: &Ground) -> String {
    let opt = |v: Option<f64>| v.map_or(String::from("null"), js_num);
    let (lat, lon) = if g.position() { (js_num(g.lat), js_num(g.lon)) } else { ("null".into(), "null".into()) };
    format!(
        concat!(
            "{{\"csid\":{},\"lat\":{},\"lon\":{},\"charge\":{},\"chargePct\":{},\"sunTop\":{},\"sunTopMv\":{},",
            "\"sunBottom\":{},\"sunBottomMv\":{},\"fixAge\":{},\"fixAgeMin\":{},\"fixAcc\":{},\"fixAccM\":{},",
            "\"copy\":{},\"temp\":{},\"tempC\":{}}}"
        ),
        g.csid,
        lat,
        lon,
        g.charge,
        opt(g.charge_pct()),
        g.sun_top,
        range_json(sun_mv(g.sun_top)),
        g.sun_bottom,
        range_json(sun_mv(g.sun_bottom)),
        g.fix_age,
        range_json(fix_age_min(g.fix_age)),
        g.fix_acc,
        range_json(Some(fix_acc_m(g.fix_acc))),
        g.copy,
        g.temp,
        opt(g.temp_c())
    )
}

// Ok, or the error packet.js puts in { ok: false, error }
pub fn decode(bytes: &[u8]) -> Result<Decoded, String> {
    if bytes.len() != PACKET_LENGTH {
        return Err(format!("length {}, expected 55", bytes.len()));
    }
    let off = offsets();
    let mut values = [0.0; 24];
    for (i, fl) in FIELDS.iter().enumerate() {
        let o = off[i];
        let raw = match fl.ty {
            Ty::I32 => i32::from_le_bytes([bytes[o], bytes[o + 1], bytes[o + 2], bytes[o + 3]]) as f64,
            Ty::I16 => i16::from_le_bytes([bytes[o], bytes[o + 1]]) as f64,
            Ty::U16 => u16::from_le_bytes([bytes[o], bytes[o + 1]]) as f64,
            Ty::U8 => bytes[o] as f64,
        };
        values[i] = raw / fl.scale;
    }
    let crc_received = u16::from_le_bytes([bytes[DATA_LENGTH], bytes[DATA_LENGTH + 1]]);
    let mut crc_calculated = crate::dump::crc16(&bytes[..DATA_LENGTH]);
    let mut sun_mv = None;
    let sun_crc = crate::dump::crc16_from(SUN_CRC_INIT, &bytes[..DATA_LENGTH]);
    if crc_calculated != crc_received && sun_crc == crc_received {
        crc_calculated = sun_crc;
        let i24 = |o: usize| (i32::from_le_bytes([0, bytes[o], bytes[o + 1], bytes[o + 2]]) >> 8) as f64;
        values[0] = i24(0) * 90.0 / 8388608.0;
        values[1] = i24(3) * 180.0 / 8388608.0;
        let mv = |b: u8| if b == 255 { None } else { Some(b as f64 * 2.0) };
        sun_mv = Some([mv(bytes[6]), mv(bytes[7])]);
    }
    let mask = values[VALIDITY] as u32;
    let mut valid = [false; 8];
    for (bit, v) in valid.iter_mut().enumerate() {
        *v = (mask >> bit) & 1 == 1;
    }
    let saturated = valid[0] && values[4..7].iter().any(|v| v.abs() >= ACCEL_SATURATION_MPS2);
    Ok(Decoded { crc_ok: crc_received == crc_calculated, crc_received, crc_calculated, values, valid, saturated, sun_mv })
}

// Math.round: halves go up, toward +infinity, not away from zero
pub(crate) fn js_round(x: f64) -> f64 {
    let r = x.floor();
    if x - r >= 0.5 {
        r + 1.0
    } else {
        r
    }
}

// What a DataView set does with a number, ToInt32/ToUint32 and keep the low bits
fn to_uint32(x: f64) -> u32 {
    if !x.is_finite() {
        return 0;
    }
    x.trunc().rem_euclid(4294967296.0) as u32
}

// Rebuild the 55 bytes from values, as packet.js encode() does for the old CSV receiver,
// which printed values but not bytes. Values are pinned to what the field can hold.
pub fn encode(values: &[f64; 24], crc: f64) -> [u8; PACKET_LENGTH] {
    let off = offsets();
    let mut out = [0u8; PACKET_LENGTH];
    for (i, fl) in FIELDS.iter().enumerate() {
        let (lo, hi) = match fl.ty {
            Ty::I32 => (-2147483648.0, 2147483647.0),
            Ty::I16 => (-32768.0, 32767.0),
            Ty::U16 => (0.0, 65535.0),
            Ty::U8 => (0.0, 255.0),
        };
        let raw = to_uint32(js_round(values[i] * fl.scale).min(hi).max(lo));
        let o = off[i];
        out[o..o + size(fl.ty)].copy_from_slice(&raw.to_le_bytes()[..size(fl.ty)]);
    }
    out[DATA_LENGTH..].copy_from_slice(&((to_uint32(crc) & 0xffff) as u16).to_le_bytes());
    out
}

// Drops anything that is not a hex digit first, then pairs; an odd count is None
pub fn hex_to_bytes(hex: &str) -> Option<Vec<u8>> {
    let clean: Vec<u8> = hex.bytes().filter(|b| b.is_ascii_hexdigit()).collect();
    if clean.len() % 2 != 0 {
        return None;
    }
    let digit = |b: u8| (b as char).to_digit(16).unwrap() as u8;
    Some(clean.chunks(2).map(|p| digit(p[0]) << 4 | digit(p[1])).collect())
}

pub fn bytes_to_hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{:02X}", b)).collect()
}

// A number written as JSON.stringify writes it: NaN and infinities are null, -0 is 0,
// and the digits are the shortest that read back, with JS's switch to e-notation
// below 1e-6 and from 1e21.
pub fn js_num(x: f64) -> String {
    if !x.is_finite() {
        return "null".into();
    }
    if x == 0.0 {
        return "0".into();
    }
    // {:e} gives the shortest digits that round-trip, as JS's Number::toString wants
    let sci = format!("{:e}", x.abs());
    let (mant, exp) = sci.split_once('e').unwrap();
    let digits: String = mant.chars().filter(|c| *c != '.').collect();
    let k = digits.len() as i32;
    let n = exp.parse::<i32>().unwrap() + 1;
    let mut s = String::from(if x < 0.0 { "-" } else { "" });
    if k <= n && n <= 21 {
        s.push_str(&digits);
        s.extend(std::iter::repeat('0').take((n - k) as usize));
    } else if 0 < n && n <= 21 {
        s.push_str(&digits[..n as usize]);
        s.push('.');
        s.push_str(&digits[n as usize..]);
    } else if -6 < n && n <= 0 {
        s.push_str("0.");
        s.extend(std::iter::repeat('0').take((-n) as usize));
        s.push_str(&digits);
    } else {
        s.push_str(&digits[..1]);
        if k > 1 {
            s.push('.');
            s.push_str(&digits[1..]);
        }
        s.push_str(&format!("e{}{}", if n - 1 < 0 { '-' } else { '+' }, (n - 1).abs()));
    }
    s
}

// The decoded object with packet.js's keys, in its order
pub fn to_json(r: &Result<Decoded, String>) -> String {
    let d = match r {
        Ok(d) => d,
        Err(e) => return format!("{{\"ok\":false,\"error\":\"{}\"}}", crate::json::esc(e)),
    };
    let mut values: Vec<String> = FIELDS.iter().zip(d.values.iter()).map(|(fl, v)| format!("\"{}\":{}", fl.key, js_num(*v))).collect();
    if let Some([top, bottom]) = d.sun_mv {
        let mv = |v: Option<f64>| v.map_or(String::from("null"), js_num);
        values.push(format!("\"sunTopMv\":{}", mv(top)));
        values.push(format!("\"sunBottomMv\":{}", mv(bottom)));
    }
    let valid: Vec<String> = VALIDITY_KEYS.iter().zip(d.valid.iter()).map(|(k, v)| format!("\"{}\":{}", k, v)).collect();
    format!(
        "{{\"ok\":true,\"crcOk\":{},\"crcReceived\":{},\"crcCalculated\":{},\"values\":{{{}}},\"valid\":{{{}}},\"saturated\":{}}}",
        d.crc_ok,
        d.crc_received,
        d.crc_calculated,
        values.join(","),
        valid.join(","),
        d.saturated
    )
}

#[cfg(test)]
mod tests {
    use super::*;

    fn packet(hex: &str) -> Decoded {
        decode(&hex_to_bytes(hex).unwrap()).unwrap()
    }

    // The packet packet.test.js uses, off a ChipSat console hex dump
    // (SSDS/logs/20260909_195429_baseline_prior_fw.log, line 34)
    const CONSOLE: &str = "00 00 00 00 00 00 00 00 98 BD FF FF 23 5B 00 00 FD FF 00 00 FD FF 01 00 FF FF FF FF AC FF 18 FF D4 FD 4A 06 8E 02 ED 82 56 1A 7A 0A 7F 26 0F 11 04 00 09 6D 6F 09 23";

    // Expected values below are what packet.js decode() printed for the same hex
    // (node, JSON.stringify), not worked out by hand.
    #[test]
    fn decodes_a_console_packet_as_packet_js_does() {
        let d = packet(CONSOLE);
        assert_eq!(
            to_json(&Ok(d.clone())),
            r#"{"ok":true,"crcOk":true,"crcReceived":8969,"crcCalculated":8969,"values":{"lat":0,"lon":0,"gpsAlt":-17,"envAlt":233.31,"ax":-0.03,"ay":0,"az":-0.03,"gx":0.1,"gy":-0.1,"gz":-0.1,"mx":-8.4,"my":-23.2,"mz":-55.6,"qi":0.04913480025635548,"qj":0.019959105197302165,"qk":-0.9771721549119541,"qr":0.20575579088717308,"temp":26.82,"pressure":985.5,"humidity":43.67,"counter":4,"csid":9,"battery":54.5,"validity":111},"valid":{"accel":true,"gyro":true,"mag":true,"quat":true,"gps":false,"soc":true,"env":true,"fresh":false},"saturated":false}"#
        );
        assert_eq!(d.csid(), 9);
    }

    #[test]
    fn crc_is_ccitt_false_and_a_flipped_bit_fails_it() {
        let mut b = hex_to_bytes(CONSOLE).unwrap();
        assert!(decode(&b).unwrap().crc_ok);
        b[10] ^= 1;
        assert!(!decode(&b).unwrap().crc_ok);
    }

    // What the flight repo's encoder makes of the report vector's inputs on a 2.7.2 board, with the sun
    // top at 123 mV and the bottom at 600 (test_telemetry.cpp, built without -DCHIPSAT_BOARD=1)
    const SUN: &str = "27 5D 3C 42 99 C9 3E FE 90 D0 03 00 B4 5F 00 00 7B 00 38 FE D4 03 0A 00 EC FF 1E 00 FA 00 83 FF F4 01 00 00 00 00 00 00 FF 7F 29 09 94 27 C6 11 2A 00 09 96 FF 57 A7";

    #[test]
    fn a_2_7_2_packet_decodes_by_its_crc_with_the_sun_in_mv() {
        let d = packet(SUN);
        assert!(d.crc_ok);
        assert!((d.values[0] - 42.44335).abs() <= 45.0 / 8388608.0 && (d.values[1] + 76.50188).abs() <= 90.0 / 8388608.0, "{:?}", &d.values[..2]);
        assert_eq!(d.sun_mv, Some([Some(124.0), Some(508.0)]));
        assert!(to_json(&Ok(d.clone())).contains(r#""validity":255,"sunTopMv":124,"sunBottomMv":508}"#), "{}", to_json(&Ok(d)));

        let mut b = hex_to_bytes(SUN).unwrap();
        b[7] = 255;
        let crc = crate::dump::crc16_from(SUN_CRC_INIT, &b[..DATA_LENGTH]);
        b[DATA_LENGTH..].copy_from_slice(&crc.to_le_bytes());
        assert_eq!(decode(&b).unwrap().sun_mv, Some([Some(124.0), None]));
        assert!(to_json(&decode(&b)).contains(r#""sunBottomMv":null"#));

        b[10] ^= 1;
        let bad = decode(&b).unwrap();
        assert!(!bad.crc_ok && bad.sun_mv.is_none(), "a bad CRC reads as the old layout, as before");
    }

    // Off the fsw encoder test (test_ground_packet.cpp), whose bytes were worked out from the layout
    // by hand: Ithaca, 80 %, sun 5 and 400 mV, 3 min, 4.5 m, 21.3 C, then the same as copy 5
    const GROUND: &str = "15 27 5D 3C 42 99 C9 F2 B8 08 7B 77";
    const GROUND_COPY5: &str = "15 27 5D 3C 42 99 C9 F2 B8 A8 7B 6F";
    const GROUND_NONE: &str = "09 00 00 00 00 00 00 FF FF 03 FF D1";

    #[test]
    fn a_ground_packet_decodes_to_its_codes_and_ranges() {
        assert_eq!(crc8(b"123456789"), 0xF4);
        let g = decode_ground(&hex_to_bytes(GROUND).unwrap()).unwrap();
        assert_eq!((g.csid, g.charge, g.sun_top, g.sun_bottom, g.fix_age, g.fix_acc, g.copy, g.temp), (21, 50, 3, 14, 2, 2, 0, 123));
        assert!((g.lat - 42.44335).abs() <= 45.0 / 8388608.0 && (g.lon + 76.50188).abs() <= 90.0 / 8388608.0, "{} {}", g.lat, g.lon);
        assert_eq!(
            ground_json(&g),
            format!(
                concat!(
                    r#"{{"csid":21,"lat":{},"lon":{},"charge":50,"chargePct":80.64516129032258,"sunTop":3,"sunTopMv":[4.5,6.75],"#,
                    r#""sunBottom":14,"sunBottomMv":[389.239013671875,null],"fixAge":2,"fixAgeMin":[2,4],"fixAcc":2,"fixAccM":[4,6],"#,
                    r#""copy":0,"temp":123,"tempC":21.5}}"#
                ),
                js_num(g.lat),
                js_num(g.lon)
            )
        );
        let c5 = hex_to_bytes(GROUND_COPY5).unwrap();
        assert_eq!(decode_ground(&c5).unwrap().copy, 5);
        assert_eq!(ground_key(&c5), ground_key(&hex_to_bytes(GROUND).unwrap()));

        let none = decode_ground(&hex_to_bytes(GROUND_NONE).unwrap()).unwrap();
        assert!(ground_json(&none).contains(r#""lat":null,"lon":null,"charge":63,"chargePct":null,"sunTop":15,"sunTopMv":null"#));
        assert!(ground_json(&none).contains(r#""fixAge":15,"fixAgeMin":null,"fixAcc":0,"fixAccM":[0,2],"copy":0,"temp":255,"tempC":null"#));
    }

    #[test]
    fn twelve_bytes_with_a_bad_crc8_are_not_a_ground_packet() {
        let mut b = hex_to_bytes(GROUND).unwrap();
        b[3] ^= 0x10;
        assert_eq!(decode_ground(&b), None);
        assert_eq!(decode_ground(&b[..11]), None);
        assert_eq!(decode(&b), Err("length 12, expected 55".into()));
        assert_eq!(fix_age_min(14), Some((8192.0, None)));
        assert_eq!(fix_acc_m(7), (30.0, None));
        assert_eq!(sun_mv(15), None);
    }

    #[test]
    fn wrong_length_is_an_error_not_a_panic() {
        assert_eq!(decode(&[0; 54]), Err("length 54, expected 55".into()));
        assert_eq!(to_json(&decode(&[])), r#"{"ok":false,"error":"length 0, expected 55"}"#);
    }

    #[test]
    fn encode_of_decode_gives_the_bytes_back() {
        let b = hex_to_bytes(CONSOLE).unwrap();
        let d = decode(&b).unwrap();
        assert_eq!(encode(&d.values, d.crc_received as f64).to_vec(), b);
    }

    #[test]
    fn numbers_print_as_js_prints_them() {
        let cases = [
            (0.1 + 0.2, "0.30000000000000004"),
            (-0.0, "0"),
            (f64::NAN, "null"),
            (1e21, "1e+21"),
            (123456789012345680000.0, "123456789012345680000"),
            (1e-7, "1e-7"),
            (0.000001, "0.000001"),
            (-1.5e-7, "-1.5e-7"),
            (2.58, "2.58"),
            (-17.0, "-17"),
        ];
        for (x, want) in cases {
            assert_eq!(js_num(x), want, "{}", x);
        }
    }
}
