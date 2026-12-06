"""baro_tx_analyse.py on a made-up capture of baro_tx_test: two boots of one sequence each, the
first reading low during packets by an amount set per power, the second not at all and with
another trim. Run with python3 tools/test_baro_tx_analyse.py
"""

import contextlib
import io
import os
import random
import statistics
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import baro_tx_analyse as bta  # noqa: E402

TOA = 3187
PHASES = [("quiet1", "quiet", None, 60000), ("p22", "cycles", 22, 0), ("b2b22", "b2b", 22, 120000),
          ("p14", "cycles", 14, 0), ("plow", "cycles", 0, 0), ("quiet2", "quiet", None, 60000)]
OFFSETS = {22: (-550.0, -1.2), 14: (-100.0, -0.2), 0: (0.0, 0.0)}   # Pa, C, boot 1 only
TRIM = "t=27504,26435,-1000 p=36477,-10685,3024,2855,140,-7,15500,-14600,6000 h=75,362,0,315,50,30"
OTHER_TRIM = TRIM.replace("6000 h", "6001 h")


def boot_lines(rng, affected, trim):
    """The console lines of one boot, as (ms, text), in the sketch's formats."""
    events = [(0, f"I BOOT 0 c0: baro module=hp commit=eefbd06 uid=0042 csr=0c000000 bor=0 iwdg=0 sda=1 scl=1 "
                  f"radio=1 envready=1 chipid=60 {trim} osrs=5 mode=forced convms=120 everyms=150 sf=12"),
              (0, "BARO,t_start_ms,t_end_ms,phase,cycle,tx_start,tx_end,tx_ms,dbm,adc_p,adc_t,p_pa,t_cc,status,ok,i2c_err")]
    markers, packets = [], []
    t = 300
    for name, kind, dbm, ms in PHASES:
        markers.append((t, name))
        events.append((t, f"I CYC {t} c1: phase name={name} seq=1"))
        events.append((t, f"I ENV {t} c1: trim ok=1 ready=1 same=1 {trim}"))
        if kind == "quiet":
            t += ms
            continue
        start, n = t, 0
        while (n < 15) if kind == "cycles" else (t - start < ms):
            n += 1
            packets.append((t, t + TOA, dbm, n))
            events.append((t, f"I TX {t} c1: start ok=1 n={n} dbm={dbm} status=ok"))
            events.append((t + TOA, f"I TX {t + TOA} c1: done ok=1 n={n} status=ok ms={TOA}"))
            t += TOA if kind == "b2b" else TOA + 10000
        if kind == "b2b":
            t += 10000
    end = t

    def on_air(ms):
        return next((p for p in packets if p[0] <= ms < p[1]), None)

    for ms in range(300, end, 1000):
        events.append((ms, f"I SOC {ms} c1: vcell ok=1 v={3.80 if on_air(ms) else 3.95:.3f} tx={int(bool(on_air(ms)))}"))

    for t0 in range(300, end - 120, 150):
        t1 = t0 + 120
        phase = [name for ms, name in markers if ms <= t1][-1]
        phase_start = [ms for ms, name in markers if ms <= t1][-1]
        cycle = sum(1 for p in packets if phase_start <= p[0] <= t1)
        a, b = on_air(t0), on_air(t1)
        dbm = (b or a)[2] if a or b else None
        minutes = t0 / 60000
        p = 100000 + 0.5 * minutes + rng.gauss(0, 1.5)
        c = 22 + 0.02 * minutes + rng.gauss(0, 0.01)
        if affected and dbm is not None:
            p += OFFSETS[dbm][0]
            c += OFFSETS[dbm][1]
        events.append((t1, f"BARO,{t0},{t1},{phase},{cycle},{int(bool(a))},{int(bool(b))},"
                           f"{t0 - a[0] if a else -1},{'' if dbm is None else dbm},345678,523456,"
                           f"{p:.2f},{round(c * 100)},0,1,0"))
    events.append((end, "BARO,12,garbled"))
    events.sort(key=lambda e: e[0])
    return events


def write_capture(path):
    rng = random.Random(7)
    host = 13 * 3600.0
    with open(path, "w") as f:
        f.write("# 2026-12-05T13:00:00 port=/dev/ttyUSB0 baud=115200\n")
        for affected, trim in ((True, TRIM), (False, OTHER_TRIM)):
            events = boot_lines(rng, affected, trim)
            for ms, text in events:
                s = host + ms / 1000
                f.write(f"{int(s // 3600):02d}:{int(s % 3600 // 60):02d}:{s % 60:06.3f}  {text}\n")
            host += events[-1][0] / 1000 + 5


class BaroTxAnalyse(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.dir = tempfile.TemporaryDirectory()
        cls.path = os.path.join(cls.dir.name, "20261205_130000_baro.log")
        write_capture(cls.path)
        cls.boots = bta.parse(cls.path)
        for boot in cls.boots:
            bta.prepare(boot)

    @classmethod
    def tearDownClass(cls):
        cls.dir.cleanup()

    def tx_both(self, boot, phase):
        return [r for r in boot["rows"] if r["phase"] == phase and r["tx0"] and r["tx1"] and r["dp"] is not None]

    def test_two_boots(self):
        self.assertEqual(len(self.boots), 2)
        self.assertEqual([len(b["packets"]) for b in self.boots], [83, 83])

    def test_offsets_found_per_power(self):
        for phase, dbm in (("p22", 22), ("b2b22", 22), ("p14", 14), ("plow", 0)):
            rows = self.tx_both(self.boots[0], phase)
            self.assertGreater(len(rows), 100)
            self.assertAlmostEqual(statistics.median(r["dp"] for r in rows), OFFSETS[dbm][0], delta=3)
            self.assertAlmostEqual(statistics.median(r["dt"] for r in rows), OFFSETS[dbm][1], delta=0.02)
        m = statistics.median(r["dm"] for r in self.tx_both(self.boots[0], "p22"))
        self.assertAlmostEqual(m, 46.5, delta=1.5)

    def test_nothing_where_nothing_was_added(self):
        for phase in ("p22", "b2b22", "p14", "plow"):
            rows = self.tx_both(self.boots[1], phase)
            self.assertAlmostEqual(statistics.median(r["dp"] for r in rows), 0, delta=1)
        for boot in self.boots:
            quiet = [r["dp"] for r in boot["rows"] if r["kind"] == "quiet" and r["dp"] is not None]
            self.assertAlmostEqual(statistics.median(quiet), 0, delta=0.5)

    def test_packet_edges_inside_the_conversion(self):
        edged = [r for r in self.boots[0]["rows"] if r["edge"] is not None]
        self.assertGreater(len(edged), 60)   # 45 cycled packets, two edges, 120 of every 150 ms
        self.assertTrue(all(0 <= r["edge"] <= 125 for r in edged))
        self.assertTrue(all(r["into"] <= 0 for r in edged if r["tx1"] and not r["tx0"]))

    def test_summary_and_files(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            bta.main([self.path])
        text = out.getvalue()
        self.assertIn("trim differs between boots", text)
        self.assertIn("quiet baseline over the run: +0.5", text)
        self.assertIn("22 dBm", text)
        folder = self.path[:-4] + "_baro"
        self.assertTrue(os.path.exists(os.path.join(folder, "summary.txt")))
        if bta.plt:
            for name in ("boot1_timeline.png", "boot1_offsets.png", "boot2_offsets.png", "drift.png"):
                self.assertTrue(os.path.exists(os.path.join(folder, name)), name)


if __name__ == "__main__":
    unittest.main()
