#!/usr/bin/env python3
"""Decoder for the Cornell SSDS DeSCENT ChipSat 55-byte telemetry packet, and the
12-byte ground packet a parked board sends instead when built with
CHIPSAT_PARKED_BURST.

Dependency-free (standard library only). Source of truth is the flight
firmware: V2_6_X_Code/src/app/Telemetry.h / Telemetry.cpp, byte for byte the
same packet V2.5 sent, and the T-Beam receiver V2_5_X_T_BEAM_DECODE.ino.

Packet layout (little-endian, packed, 55 bytes, no header):

    bytes  field                 type     scale
    0-3    latitude              int32    /1e7 deg
    4-7    longitude             int32    /1e7 deg
    8-11   GPS altitude MSL      int32    /1000 m
    12-15  pressure altitude     int32    /100 m
    16-21  linear accel X,Y,Z    int16x3  /100 m/s^2
    22-27  gyro X,Y,Z            int16x3  /10 deg/s
    28-33  mag X,Y,Z             int16x3  /10 uT
    34-41  quat i,j,k,real       int16x4  /32767
    42-43  temperature           int16    /100 degC
    44-45  pressure              uint16   /10 hPa
    46-47  humidity              uint16   /100 %
    48-49  packet counter        uint16
    50     CSID                  uint8
    51     state of charge       uint8    /2 %
    52     validity byte         uint8    bit flags
    53-54  CRC-16/CCITT-FALSE    uint16   over bytes 0-52

A 2.7.2 board lays out bytes 0-7 another way and starts its CRC from 0x1D0F
(CRC-16/SPI-FUJITSU) instead, which is how the two are told apart:

    0-2    latitude              int24    x 90 / 2^23 deg
    3-5    longitude             int24    x 180 / 2^23 deg
    6      sun top               uint8    x 2 mV, 255 no reading
    7      sun bottom            uint8    x 2 mV, 255 no reading

The ground packet (Telemetry.h encodeGroundPacket), sent in copies:

    0      CSID                  uint8
    1-3    latitude              int24    x 90 / 2^23 deg, 0 and 0 no position
    4-6    longitude             int24    x 180 / 2^23 deg
    7-9    status                24 bits  charge 6, sun top 4, sun bottom 4,
                                          fix age 4, fix accuracy 3, copy 3,
                                          from bit 0 up; each a code for a range
    10     temperature           uint8    -40 + x / 2 degC, 255 no reading
    11     CRC-8/SMBUS           uint8    over bytes 0-10

Usage:
    descent_decode.py --hex "5C 57 4C 19 ..."      (55 or 12 bytes)
    descent_decode.py capture.txt [--csv] [--ground]
    descent_decode.py --selftest
"""

import argparse
import csv
import re
import struct
import sys

PACKET_LEN = 55
CRC_LEN = 53  # bytes 0-52 are CRC-protected
STRUCT_FMT = "<4i3h3h3h4hhHHHBBBH"

assert struct.calcsize(STRUCT_FMT) == PACKET_LEN

# Validity byte bit assignments (Telemetry.h).
VALIDITY_FLAGS = (
    ("valid_linacc", 0),
    ("valid_gyro", 1),
    ("valid_mag", 2),
    ("valid_quat", 3),
    ("valid_gnss", 4),
    ("valid_soc", 5),
    ("valid_env", 6),
    ("all_fresh", 7),
)
VALIDITY_FLAGS = dict(VALIDITY_FLAGS)

# Test vector, the same one the V2.5 notes used.
SELFTEST_HEX = (
    "5C 57 4C 19 50 BD 66 D2 90 D0 03 00 B4 5F 00 00 "
    "7B 00 38 FE D4 03 0A 00 EC FF 1E 00 FA 00 83 FF "
    "F4 01 00 00 00 00 00 00 FF 7F 29 09 94 27 C6 11 "
    "2A 00 09 96 FF 93 93"
)


SUN_CRC_INIT = 0x1D0F


def crc16_ccitt_false(data, crc=0xFFFF):
    """CRC-16/CCITT-FALSE: poly 0x1021, init 0xFFFF, no reflection, xorout 0.

    Bit-for-bit the same algorithm as ChipSatTelemetry::calculateCRC16.
    """
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc


GROUND_LEN = 12
FIX_ACC_FROM_M = (0, 2, 4, 6, 10, 15, 20, 30)


def crc8_smbus(data):
    crc = 0
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = ((crc << 1) ^ 0x07) & 0xFF if crc & 0x80 else (crc << 1) & 0xFF
    return crc


def sun_mv(code):
    """(from, to) mV for a sun code, to None when open-ended; None for no reading."""
    if code == 0:
        return (0, 2)
    if code <= 13:
        return (2 * 1.5 ** (code - 1), 2 * 1.5 ** code)
    return (2 * 1.5 ** 13, None) if code == 14 else None


def fix_age_min(code):
    """(from, to) minutes for a fix age code; None for no position."""
    if code == 0:
        return (0, 1)
    if code <= 13:
        return (2 ** (code - 1), 2 ** code)
    return (8192, None) if code == 14 else None


def decode_ground(b):
    """Decode exactly 12 bytes as a ground packet, each code with its range.

    Raises ValueError for any other length. Check ``crc_ok``: a 12-byte
    packet whose CRC-8 fails is not a ground packet.
    """
    b = bytes(b)
    if len(b) != GROUND_LEN:
        raise ValueError("a ground packet is %d bytes, got %d" % (GROUND_LEN, len(b)))
    lat = int.from_bytes(b[1:4], "little", signed=True) * 90 / 2**23
    lon = int.from_bytes(b[4:7], "little", signed=True) * 180 / 2**23
    position = lat != 0 or lon != 0
    s = int.from_bytes(b[7:10], "little")
    charge, top, bottom = s & 0x3F, s >> 6 & 0xF, s >> 10 & 0xF
    age, acc, copy = s >> 14 & 0xF, s >> 18 & 0x7, s >> 21 & 0x7
    return {
        "csid": b[0],
        "lat_deg": lat if position else None,
        "lon_deg": lon if position else None,
        "charge": charge,
        "charge_pct": None if charge == 63 else charge * 100 / 62,
        "sun_top": top,
        "sun_top_mv": sun_mv(top),
        "sun_bottom": bottom,
        "sun_bottom_mv": sun_mv(bottom),
        "fix_age": age,
        "fix_age_min": fix_age_min(age),
        "fix_acc": acc,
        "fix_acc_m": (FIX_ACC_FROM_M[acc], FIX_ACC_FROM_M[acc + 1] if acc < 7 else None),
        "copy": copy,
        "temp": b[10],
        "temp_c": None if b[10] == 255 else -40 + b[10] / 2,
        "crc_rx": b[11],
        "crc_calc": crc8_smbus(b[:11]),
        "crc_ok": crc8_smbus(b[:11]) == b[11],
    }


def decode_packet(b):
    """Decode exactly 55 bytes into engineering units.

    Raises ValueError for any other length. Never raises on bad CRC; check
    the returned ``crc_ok`` instead.
    """
    b = bytes(b)
    if len(b) != PACKET_LEN:
        raise ValueError(
            "packet must be exactly %d bytes, got %d" % (PACKET_LEN, len(b)))

    f = struct.unpack(STRUCT_FMT, b)
    (lat_e7, lon_e7, gps_alt_mm, env_alt_cm,
     ax, ay, az,
     gx, gy, gz,
     mx, my, mz,
     qi, qj, qk, qr,
     temp_cc, press_dhpa, hum_cpct,
     counter, csid, soc_x2, validity, crc_rx) = f

    crc_calc = crc16_ccitt_false(b[:CRC_LEN])
    sun_crc = crc16_ccitt_false(b[:CRC_LEN], SUN_CRC_INIT)
    sun = crc_calc != crc_rx and sun_crc == crc_rx

    out = {
        "lat_deg": lat_e7 / 1e7,
        "lon_deg": lon_e7 / 1e7,
        "gps_alt_m": gps_alt_mm / 1000.0,
        "pressure_alt_m": env_alt_cm / 100.0,
        "accel_mps2": (ax / 100.0, ay / 100.0, az / 100.0),
        "gyro_dps": (gx / 10.0, gy / 10.0, gz / 10.0),
        "mag_ut": (mx / 10.0, my / 10.0, mz / 10.0),
        "quat": (qi / 32767.0, qj / 32767.0, qk / 32767.0, qr / 32767.0),
        "temp_c": temp_cc / 100.0,
        "pressure_hpa": press_dhpa / 10.0,
        "humidity_pct": hum_cpct / 100.0,
        "counter": counter,
        "csid": csid,
        "soc_pct": soc_x2 / 2.0,   # was the cell voltage, (V - 2.5) * 100, from 2026-10-17 to 2026-12-03
        "validity": validity,
        "crc_rx": crc_rx,
        "crc_calc": crc_calc,
        "crc_ok": crc_rx == crc_calc,
        "raw": {
            "latitudeE7": lat_e7,
            "longitudeE7": lon_e7,
            "gpsAltitudeMSLmm": gps_alt_mm,
            "environmentalAltitudeCm": env_alt_cm,
            "accelerationCentiMps2": (ax, ay, az),
            "gyroDeciDegPerSec": (gx, gy, gz),
            "magneticFieldDeciMicroTesla": (mx, my, mz),
            "orientationQ15": (qi, qj, qk, qr),
            "temperatureCentiC": temp_cc,
            "pressureDeciHpa": press_dhpa,
            "humidityCentiPercent": hum_cpct,
            "packetCounter": counter,
            "CSID": csid,
            "cellPercentageX2": soc_x2,
            "sensorValidity": validity,
            "crc16": crc_rx,
        },
    }
    if sun:
        out["crc_calc"] = sun_crc
        out["crc_ok"] = True
        out["lat_deg"] = int.from_bytes(b[0:3], "little", signed=True) * 90 / 2**23
        out["lon_deg"] = int.from_bytes(b[3:6], "little", signed=True) * 180 / 2**23
        out["sun_top_mv"] = None if b[6] == 255 else b[6] * 2
        out["sun_bottom_mv"] = None if b[7] == 255 else b[7] * 2
    for name, bit in VALIDITY_FLAGS.items():
        out[name] = bool(validity & (1 << bit))
    return out


# ---------------------------------------------------------------------------
# Hex parsing
# ---------------------------------------------------------------------------

_HEX_TOKEN = re.compile(r"^(?:0[xX])?[0-9A-Fa-f]{2}$")
# Leading decorations a serial monitor or the receiver may add before the
# bytes: "[12:34:56.789] ", "12:34:56.789 -> ", "12:34:56.789  " (tools/serial_log.py), "Raw bytes: ".
_LINE_PREFIX = re.compile(
    r"^\s*(?:\[[^\]]*\]\s*)?(?:\d{1,2}:\d{2}:\d{2}(?:\.\d+)?\s*(?:->)?\s+)?"
    r"(?:[A-Za-z][A-Za-z0-9 _/()-]*:\s*)?")


def parse_hex(s):
    """Parse a hex string into bytes.

    Accepts whitespace/comma separated bytes with optional 0x prefixes, a
    bare contiguous hex string, or any mix, across multiple lines.
    """
    tokens = re.split(r"[\s,;]+", s.strip())
    out = bytearray()
    for tok in tokens:
        if not tok:
            continue
        if tok[:2] in ("0x", "0X"):
            tok = tok[2:]
        if not tok or len(tok) % 2 or not re.fullmatch(r"[0-9A-Fa-f]+", tok):
            raise ValueError("bad hex token %r" % tok)
        out += bytes.fromhex(tok)
    return bytes(out)


# A hex-dump line must carry at least this many bytes unless it continues a
# run already in progress. This keeps single-value lines such as the
# firmware's "Sensor validity: 0xFF" from being glued onto a packet.
_MIN_RUN_START_BYTES = 4


def _line_hex_bytes(line):
    """Return (bytes, labeled) if this is a hex-dump line, else None.

    A hex-dump line is one whose content (after an optional label/timestamp
    prefix) consists solely of 2-digit hex tokens, e.g. the firmware's
    "5C 57 4C ..." or the T-Beam's "Raw bytes: 5C 57 4C ...". ``labeled`` is
    True when a prefix was stripped.
    """
    body = _LINE_PREFIX.sub("", line, count=1).strip()
    if not body:
        return None
    tokens = re.split(r"[\s,]+", body)
    if not all(_HEX_TOKEN.match(t) for t in tokens):
        return None
    labeled = body != line.strip()
    return bytes(int(t[-2:], 16) for t in tokens), labeled


def extract_hex_runs(text):
    """Find hex-dump runs in a serial log.

    Consecutive hex-dump lines are joined into one run (multi-line dumps);
    any non-hex line ends the run. Returns a list of (first_line_number,
    bytes), 1-based line numbers.
    """
    runs = []
    cur = bytearray()
    cur_start = None
    for lineno, line in enumerate(text.splitlines(), 1):
        hit = _line_hex_bytes(line)
        if hit is not None:
            hb, labeled = hit
            if len(hb) < _MIN_RUN_START_BYTES and (labeled or not cur):
                hit = None
        if hit is None:
            if cur:
                runs.append((cur_start, bytes(cur)))
            cur = bytearray()
            cur_start = None
            continue
        if cur_start is None:
            cur_start = lineno
        cur += hb
    if cur:
        runs.append((cur_start, bytes(cur)))
    return runs


def parse_log_text(text, warn=None, ground=None):
    """Decode every well-formed packet in a log; skip and warn on the rest.

    Each returned dict is a decode_packet() result plus a "line" key. Ground
    packets whose CRC-8 passes go into the list ``ground`` when one is given,
    as decode_ground() results with a "line" key; without one they are
    skipped like any other length.
    """
    if warn is None:
        def warn(msg):
            sys.stderr.write("warning: %s\n" % msg)
    rows = []
    for lineno, run in extract_hex_runs(text):
        if ground is not None and len(run) == GROUND_LEN and decode_ground(run)["crc_ok"]:
            g = decode_ground(run)
            g["line"] = lineno
            ground.append(g)
            continue
        if len(run) != PACKET_LEN:
            warn("line %d: hex run of %d bytes is not a %d-byte packet, skipped"
                 % (lineno, len(run), PACKET_LEN))
            continue
        p = decode_packet(run)
        if not p["crc_ok"]:
            warn("line %d: bad CRC (received 0x%04X, calculated 0x%04X), skipped"
                 % (lineno, p["crc_rx"], p["crc_calc"]))
            continue
        p["line"] = lineno
        rows.append(p)
    return rows


# ---------------------------------------------------------------------------
# Output
# ---------------------------------------------------------------------------

# (column name, formatter). Shared by the table and CSV output.
COLUMNS = (
    ("line", lambda p: str(p.get("line", ""))),
    ("counter", lambda p: str(p["counter"])),
    ("csid", lambda p: str(p["csid"])),
    ("lat_deg", lambda p: "%.7f" % p["lat_deg"]),
    ("lon_deg", lambda p: "%.7f" % p["lon_deg"]),
    ("gps_alt_m", lambda p: "%.3f" % p["gps_alt_m"]),
    ("press_alt_m", lambda p: "%.2f" % p["pressure_alt_m"]),
    ("ax", lambda p: "%.2f" % p["accel_mps2"][0]),
    ("ay", lambda p: "%.2f" % p["accel_mps2"][1]),
    ("az", lambda p: "%.2f" % p["accel_mps2"][2]),
    ("gx", lambda p: "%.1f" % p["gyro_dps"][0]),
    ("gy", lambda p: "%.1f" % p["gyro_dps"][1]),
    ("gz", lambda p: "%.1f" % p["gyro_dps"][2]),
    ("mx", lambda p: "%.1f" % p["mag_ut"][0]),
    ("my", lambda p: "%.1f" % p["mag_ut"][1]),
    ("mz", lambda p: "%.1f" % p["mag_ut"][2]),
    ("qi", lambda p: "%.5f" % p["quat"][0]),
    ("qj", lambda p: "%.5f" % p["quat"][1]),
    ("qk", lambda p: "%.5f" % p["quat"][2]),
    ("qr", lambda p: "%.5f" % p["quat"][3]),
    ("temp_c", lambda p: "%.2f" % p["temp_c"]),
    ("press_hpa", lambda p: "%.1f" % p["pressure_hpa"]),
    ("hum_pct", lambda p: "%.2f" % p["humidity_pct"]),
    ("soc_pct", lambda p: "%.1f" % p["soc_pct"]),
    ("validity", lambda p: "0x%02X" % p["validity"]),
    ("crc", lambda p: "0x%04X" % p["crc_rx"]),
    ("crc_ok", lambda p: "1" if p["crc_ok"] else "0"),
)


def _opt(fmt, v):
    return "" if v is None else fmt % v


def _range(r, fmt="%g"):
    return ("", "") if r is None else (fmt % r[0], _opt(fmt, r[1]))


GROUND_COLUMNS = (
    ("line", lambda g: str(g.get("line", ""))),
    ("csid", lambda g: str(g["csid"])),
    ("lat_deg", lambda g: _opt("%.7f", g["lat_deg"])),
    ("lon_deg", lambda g: _opt("%.7f", g["lon_deg"])),
    ("charge_pct", lambda g: _opt("%.1f", g["charge_pct"])),
    ("sun_top_code", lambda g: str(g["sun_top"])),
    ("sun_top_mv_from", lambda g: _range(g["sun_top_mv"], "%.1f")[0]),
    ("sun_top_mv_to", lambda g: _range(g["sun_top_mv"], "%.1f")[1]),
    ("sun_bottom_code", lambda g: str(g["sun_bottom"])),
    ("sun_bottom_mv_from", lambda g: _range(g["sun_bottom_mv"], "%.1f")[0]),
    ("sun_bottom_mv_to", lambda g: _range(g["sun_bottom_mv"], "%.1f")[1]),
    ("fix_age_code", lambda g: str(g["fix_age"])),
    ("fix_age_min_from", lambda g: _range(g["fix_age_min"])[0]),
    ("fix_age_min_to", lambda g: _range(g["fix_age_min"])[1]),
    ("fix_acc_code", lambda g: str(g["fix_acc"])),
    ("fix_acc_m_from", lambda g: _range(g["fix_acc_m"])[0]),
    ("fix_acc_m_to", lambda g: _range(g["fix_acc_m"])[1]),
    ("temp_c", lambda g: _opt("%.1f", g["temp_c"])),
    ("copy", lambda g: str(g["copy"])),
    ("crc", lambda g: "0x%02X" % g["crc_rx"]),
)


def write_csv(rows, out, columns=COLUMNS):
    w = csv.writer(out, lineterminator="\n")
    w.writerow([name for name, _ in columns])
    for p in rows:
        w.writerow([fmt(p) for _, fmt in columns])


def write_table(rows, out, columns=COLUMNS):
    cells = [[fmt(p) for _, fmt in columns] for p in rows]
    header = [name for name, _ in columns]
    widths = [len(h) for h in header]
    for row in cells:
        for i, c in enumerate(row):
            widths[i] = max(widths[i], len(c))
    out.write("  ".join(h.rjust(w) for h, w in zip(header, widths)) + "\n")
    for row in cells:
        out.write("  ".join(c.rjust(w) for c, w in zip(row, widths)) + "\n")


def format_packet_detail(p):
    """Multi-line human-readable dump of one packet (mirrors the T-Beam)."""
    v = p["validity"]
    lines = [
        "Packet counter: %d" % p["counter"],
        "ChipSat ID (CSID): %d" % p["csid"],
        "GPS:",
        "  Latitude:  %.7f deg" % p["lat_deg"],
        "  Longitude: %.7f deg" % p["lon_deg"],
        "  GPS altitude MSL: %.3f m" % p["gps_alt_m"],
        "  Pressure altitude: %.2f m" % p["pressure_alt_m"],
        "Linear acceleration (m/s^2): X %.2f  Y %.2f  Z %.2f" % p["accel_mps2"],
        "Gyroscope (deg/s):           X %.1f  Y %.1f  Z %.1f" % p["gyro_dps"],
        "Magnetometer (uT):           X %.1f  Y %.1f  Z %.1f" % p["mag_ut"],
        "Quaternion: I %.5f  J %.5f  K %.5f  Real %.5f" % p["quat"],
        "Environmental:",
        "  Temperature: %.2f deg C" % p["temp_c"],
        "  Pressure: %.1f hPa" % p["pressure_hpa"],
        "  Humidity: %.2f %%RH" % p["humidity_pct"],
        "Cell state of charge: %.1f %%" % p["soc_pct"],
    ]
    if "sun_top_mv" in p:
        lines.append("Sun sensors (mV): top %s  bottom %s" % (p["sun_top_mv"], p["sun_bottom_mv"]))
    lines += [
        "Sensor validity: 0x%02X" % v,
        "  Linear acceleration valid: %s" % ("YES" if p["valid_linacc"] else "NO"),
        "  Gyroscope valid: %s" % ("YES" if p["valid_gyro"] else "NO"),
        "  Magnetometer valid: %s" % ("YES" if p["valid_mag"] else "NO"),
        "  Quaternion valid: %s" % ("YES" if p["valid_quat"] else "NO"),
        "  GPS valid: %s" % ("YES" if p["valid_gnss"] else "NO"),
        "  State of charge valid: %s" % ("YES" if p["valid_soc"] else "NO"),
        "  Environmental valid: %s" % ("YES" if p["valid_env"] else "NO"),
        "  All data fresh this cycle: %s" % ("YES" if p["all_fresh"] else "NO"),
        "CRC: received 0x%04X, calculated 0x%04X -> %s"
        % (p["crc_rx"], p["crc_calc"], "OK" if p["crc_ok"] else "MISMATCH"),
    ]
    return "\n".join(lines) + "\n"


def format_ground_detail(g):
    """Multi-line dump of one ground packet, each code with the range it stands for."""
    def span(r, unit):
        if r is None:
            return "none"
        return "%g %s and over" % (r[0], unit) if r[1] is None else "%g to %g %s" % (r[0], r[1], unit)
    position = ("%.7f, %.7f deg" % (g["lat_deg"], g["lon_deg"])) if g["lat_deg"] is not None else "none"
    lines = [
        "Ground packet, copy %d" % g["copy"],
        "ChipSat ID (CSID): %d" % g["csid"],
        "Position: %s" % position,
        "Fix age: code %d, %s" % (g["fix_age"], span(g["fix_age_min"], "min")),
        "Fix accuracy: code %d, %s" % (g["fix_acc"], span(g["fix_acc_m"], "m")),
        "Cell state of charge: code %d, %s" % (g["charge"], _opt("%.1f %%", g["charge_pct"]) or "no reading"),
        "Sun top: code %d, %s" % (g["sun_top"], span(g["sun_top_mv"], "mV")),
        "Sun bottom: code %d, %s" % (g["sun_bottom"], span(g["sun_bottom_mv"], "mV")),
        "Temperature: %s" % (_opt("%.1f deg C", g["temp_c"]) or "no reading"),
        "CRC-8: received 0x%02X, calculated 0x%02X -> %s"
        % (g["crc_rx"], g["crc_calc"], "OK" if g["crc_ok"] else "MISMATCH"),
    ]
    return "\n".join(lines) + "\n"


# ---------------------------------------------------------------------------
# Self test
# ---------------------------------------------------------------------------

def selftest(out=None):
    """Decode the notes' test vector and compare against the documented values."""
    if out is None:
        out = sys.stdout
    pkt = parse_hex(SELFTEST_HEX)
    checks = [("length", len(pkt), PACKET_LEN)]
    p = decode_packet(pkt)
    expected = [
        ("lat_deg", p["lat_deg"], 42.44335),
        ("lon_deg", p["lon_deg"], -76.50188),
        ("gps_alt_m", p["gps_alt_m"], 250.000),
        ("pressure_alt_m", p["pressure_alt_m"], 245.00),
        ("accel_x", p["accel_mps2"][0], 1.23),
        ("accel_y", p["accel_mps2"][1], -4.56),
        ("accel_z", p["accel_mps2"][2], 9.80),
        ("gyro_x", p["gyro_dps"][0], 1.0),
        ("gyro_y", p["gyro_dps"][1], -2.0),
        ("gyro_z", p["gyro_dps"][2], 3.0),
        ("mag_x", p["mag_ut"][0], 25.0),
        ("mag_y", p["mag_ut"][1], -12.5),
        ("mag_z", p["mag_ut"][2], 50.0),
        ("quat_i", p["quat"][0], 0.0),
        ("quat_j", p["quat"][1], 0.0),
        ("quat_k", p["quat"][2], 0.0),
        ("quat_real", p["quat"][3], 1.0),
        ("temp_c", p["temp_c"], 23.45),
        ("pressure_hpa", p["pressure_hpa"], 1013.2),
        ("humidity_pct", p["humidity_pct"], 45.50),
        ("counter", p["counter"], 42),
        ("csid", p["csid"], 9),
        ("soc_pct", p["soc_pct"], 75.0),
        ("validity", p["validity"], 0xFF),
        ("crc_rx", p["crc_rx"], 0x9393),
        ("crc_calc", p["crc_calc"], 0x9393),
        ("crc_ok", p["crc_ok"], True),
        ("crc_check_123456789", crc16_ccitt_false(b"123456789"), 0x29B1),
    ]
    checks += expected
    failures = 0
    for name, got, want in checks:
        if isinstance(want, float):
            ok = abs(got - want) < 1e-6
        else:
            ok = got == want
        failures += not ok
        out.write("%-22s %-14r %-14r %s\n" % (name, got, want, "ok" if ok else "FAIL"))
    out.write("selftest: %s (%d checks, %d failed)\n"
              % ("PASS" if failures == 0 else "FAIL", len(checks), failures))
    return failures == 0


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def main(argv=None):
    ap = argparse.ArgumentParser(
        description="Decode DeSCENT ChipSat 55-byte telemetry packets and 12-byte ground packets.")
    ap.add_argument("logfile", nargs="?",
                    help="serial capture text file containing hex-dump packet lines")
    ap.add_argument("--hex", metavar="BYTES",
                    help="decode a single packet given as hex (e.g. \"5C 57 4C ...\")")
    ap.add_argument("--csv", action="store_true",
                    help="emit CSV instead of an aligned table (logfile mode)")
    ap.add_argument("--ground", action="store_true",
                    help="list the 12-byte ground packets instead (logfile mode)")
    ap.add_argument("--selftest", action="store_true",
                    help="decode the documented test vector and check every field")
    args = ap.parse_args(argv)

    modes = sum(bool(x) for x in (args.logfile, args.hex, args.selftest))
    if modes != 1:
        ap.error("give exactly one of: a logfile, --hex, or --selftest")

    if args.selftest:
        return 0 if selftest() else 1

    if args.hex:
        try:
            pkt = parse_hex(args.hex)
            if len(pkt) == GROUND_LEN:
                p = decode_ground(pkt)
                sys.stdout.write(format_ground_detail(p))
            else:
                p = decode_packet(pkt)
                sys.stdout.write(format_packet_detail(p))
        except ValueError as e:
            sys.stderr.write("error: %s\n" % e)
            return 2
        return 0 if p["crc_ok"] else 1

    try:
        with open(args.logfile, "r", errors="replace") as f:
            text = f.read()
    except OSError as e:
        sys.stderr.write("error: %s\n" % e)
        return 2
    ground = []
    rows = parse_log_text(text, ground=ground)
    if args.ground:
        rows, columns = ground, GROUND_COLUMNS
    else:
        columns = COLUMNS
        if ground:
            sys.stderr.write("%d ground packets not listed, --ground lists them\n" % len(ground))
    if args.csv:
        write_csv(rows, sys.stdout, columns)
    else:
        write_table(rows, sys.stdout, columns)
    if not rows:
        sys.stderr.write("warning: no valid packets found in %s\n" % args.logfile)
    return 0


if __name__ == "__main__":
    sys.exit(main())
