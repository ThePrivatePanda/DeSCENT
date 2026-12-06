#!/usr/bin/env python3
"""How far the BME280 reads off while a packet is on air, from a console capture of the
baro_tx_test bench sketch (V2_6_X_Tests/bench/baro_tx_test).

usage: ./baro_tx_analyse.py LOG
LOG is serial_log.py's .log or .raw, one boot or several. Writes summary.txt, and PNG plots when
matplotlib is installed, to a folder named after LOG next to it.

Each reading is compared with the median of the quiet readings (no packet, and 5 s or more since
the last one ended) within 30 s of it, or 120 s when there are fewer than 10, so a slow thermal
drift drops out. Metres use the firmware's own altitude formula, so a reading 5.5 hPa low is about
46 m high.
"""
import argparse, bisect, os, re, statistics, sys

try:
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
except ImportError:
    plt = None

AFTER_MS = 5000
WINDOWS_MS = (30000, 120000)
MIN_QUIET = 10
OFF_PA = 30          # a reading this far from its baseline counts as off, about 2.5 m
INTO_BIN_MS = 250
EDGE_BIN_MS = 20

STAMP = re.compile(r"^\d\d:\d\d:\d\d\.\d{3}  ")
LOG_LINE = re.compile(r"^([EWID]) (\w+) (\d+) c(\d+): (\w+)(.*)$")
KV = re.compile(r"(\w+)=(\S+)")


def altitude(pa):
    return 44330.0 * (1.0 - (pa / 100.0 / 1013.25) ** 0.1903)


def new_boot(header):
    return {"header": header, "rows": [], "packets": [], "vcell": [], "trims": [], "markers": [],
            "clears": 0, "last_ms": 0}


def parse(path):
    boots, boot, seq, started = [], None, 0, None

    def at(ms):
        # a boot whose header was not captured still starts a new one when the clock goes back
        nonlocal boot, seq, started
        if boot is None or ms < boot["last_ms"] - 1000:
            boot = new_boot({})
            boots.append(boot)
            seq, started = 0, None
        boot["last_ms"] = ms
        return boot

    with open(path, encoding="utf-8", errors="replace") as f:
        for raw in f:
            line = STAMP.sub("", raw.strip("\r\n\x00"))
            if line.startswith("BARO,"):
                fields = line.split(",")
                if len(fields) != 16 or not fields[1].isdigit():
                    continue
                try:
                    row = {"t0": int(fields[1]), "t1": int(fields[2]), "phase": fields[3],
                           "cycle": int(fields[4]), "tx0": fields[5] == "1", "tx1": fields[6] == "1",
                           "into": int(fields[7]), "dbm": int(fields[8]) if fields[8] else None,
                           "adc_p": int(fields[9]), "adc_t": int(fields[10]),
                           "p": float(fields[11]) if fields[11] else None, "t": int(fields[12]) / 100,
                           "status": int(fields[13]), "ok": fields[14] == "1", "i2c": int(fields[15])}
                except ValueError:
                    continue   # a line the serial link garbled
                b = at(row["t0"])
                row["seq"] = seq
                row["ok"] = row["ok"] and row["p"] is not None
                b["rows"].append(row)
                continue

            m = LOG_LINE.match(line)
            if not m:
                continue
            _, tag, ms, _, event, rest = m.groups()
            ms = int(ms)
            kv = dict(KV.findall(rest))
            if tag == "BOOT" and event == "baro":
                boot = new_boot(kv)
                boots.append(boot)
                boot["last_ms"] = ms
                seq, started = 0, None
                continue
            b = at(ms)
            if tag == "CYC" and event == "phase":
                seq = int(kv["seq"])
                b["markers"].append((ms, kv["name"], seq))
            elif tag == "TX" and event == "start":
                started = (ms, int(kv["dbm"])) if kv.get("ok") == "1" else None
            elif tag == "TX" and event == "done" and started:
                b["packets"].append((started[0], started[0] + int(kv["ms"]), started[1]))
                started = None
            elif tag == "SOC" and event == "vcell" and kv.get("ok") == "1":
                b["vcell"].append((ms, float(kv["v"]), kv["tx"] == "1"))
            elif tag == "ENV" and event == "trim":
                b["trims"].append((ms, kv.get("ok") == "1", kv.get("same") == "1", trim_of(kv)))
            elif tag == "BUS" and event == "clear":
                b["clears"] += 1
    return [b for b in boots if b["rows"]]


def trim_of(kv):
    return " ".join(f"{k}={kv[k]}" for k in ("t", "p", "h") if k in kv)


def prepare(boot):
    """Sorts each reading into quiet, after or tx, finds where a packet edge fell inside a conversion,
    and adds the offsets from the local quiet median: dp (Pa), dt (C), dm (m)."""
    rows = boot["rows"]
    starts = sorted(s for s, _, _ in boot["packets"])
    ends = sorted(e for _, e, _ in boot["packets"])
    for r in rows:
        r["edge"] = None
        if r["tx0"] or r["tx1"]:
            r["kind"] = "tx"
            if r["tx0"] != r["tx1"]:
                edges = ends if r["tx0"] else starts
                i = bisect.bisect_left(edges, r["t0"] - 5)
                if i < len(edges) and edges[i] <= r["t1"] + 5:
                    r["edge"] = edges[i] - r["t0"]
            if not r["tx0"] and r["edge"] is not None:
                r["into"] = -r["edge"]
            continue
        i = bisect.bisect_right(ends, r["t0"])
        r["kind"] = "after" if i and r["t0"] - ends[i - 1] < AFTER_MS else "quiet"

    quiet = [r for r in rows if r["kind"] == "quiet" and r["ok"]]
    times = [r["t0"] for r in quiet]
    for r in rows:
        r["dp"] = r["dt"] = r["dm"] = None
        if not r["ok"]:
            continue
        for window in WINDOWS_MS:
            lo = bisect.bisect_left(times, r["t0"] - window)
            hi = bisect.bisect_right(times, r["t0"] + window)
            if hi - lo >= MIN_QUIET:
                break
        else:
            continue
        base_p = statistics.median(q["p"] for q in quiet[lo:hi])
        base_t = statistics.median(q["t"] for q in quiet[lo:hi])
        r["dp"] = r["p"] - base_p
        r["dt"] = r["t"] - base_t
        r["dm"] = altitude(r["p"]) - altitude(base_p)


def middle(values):
    """Median and the middle half."""
    if len(values) == 1:
        return values[0], values[0], values[0]
    q1, _, q3 = statistics.quantiles(values, n=4)
    return statistics.median(values), q1, q3


def group_line(label, rows):
    rows = [r for r in rows if r["dp"] is not None]
    if not rows:
        return f"    {label:<11} n=0"
    p = middle([r["dp"] for r in rows])
    t = middle([r["dt"] for r in rows])
    m = statistics.median(r["dm"] for r in rows)
    off = sum(abs(r["dp"]) > OFF_PA for r in rows) / len(rows)
    return (f"    {label:<11} n={len(rows):<5d} dP {p[0]:7.1f} Pa [{p[1]:7.1f} {p[2]:7.1f}]  {m:6.2f} m  "
            f"dT {t[0]:5.2f} C [{t[1]:5.2f} {t[2]:5.2f}]  off {off:4.0%}")


def phase_order(rows):
    return list(dict.fromkeys(r["phase"] for r in rows))


def boot_summary(n, boot):
    h, rows = boot["header"], boot["rows"]
    out = []
    seqs = sorted({r["seq"] for r in rows})
    status = sum(r["status"] & 0x09 != 0 for r in rows)
    out.append(f"boot {n}: module={h.get('module', '?')} uid={h.get('uid', '?')} commit={h.get('commit', '?')} "
               f"bor={h.get('bor', '?')} sda={h.get('sda', '?')} scl={h.get('scl', '?')} chipid={h.get('chipid', '?')}")
    out.append(f"  sequences {seqs[0]}-{seqs[-1]}, {len(rows)} readings, {sum(not r['ok'] for r in rows)} not ok, "
               f"{sum(r['i2c'] for r in rows)} i2c errors, {boot['clears']} bus clears, "
               f"{status} with measuring or im_update set at the end, {len(boot['packets'])} packets")
    if not h:
        out.append("  no header line in the capture, so no trim or settings for this boot")
    changed = [t for t in boot["trims"] if t[1] and not t[2]]
    out.append(f"  trim re-read from the chip {len(boot['trims'])} times, {len(changed)} differed from what the driver uses")
    for ms, _, _, trim in changed:
        out.append(f"    at {ms / 1000:.0f} s: {trim}")

    out.append("  by phase, offset from the local quiet median ([ ] is the middle half, off is |dP| > "
               f"{OFF_PA} Pa):")
    for phase in phase_order(rows):
        ph = [r for r in rows if r["phase"] == phase]
        out.append(f"  {phase}")
        out.append(group_line("quiet", [r for r in ph if r["kind"] == "quiet"]))
        out.append(group_line("after 0-5 s", [r for r in ph if r["kind"] == "after"]))
        if any(r["kind"] == "tx" for r in ph):
            out.append(group_line("tx both", [r for r in ph if r["tx0"] and r["tx1"]]))
            out.append(group_line("tx begins", [r for r in ph if r["tx1"] and not r["tx0"]]))
            out.append(group_line("tx ends", [r for r in ph if r["tx0"] and not r["tx1"]]))

    both = [r for r in rows if r["tx0"] and r["tx1"] and r["dp"] is not None]
    powers = sorted({r["dbm"] for r in both}, reverse=True)
    out.append("  by power, TX at both ends of the conversion:")
    for dbm in powers:
        out.append(group_line(f"{dbm} dBm", [r for r in both if r["dbm"] == dbm]))

    if both:
        out.append("  ms into the packet at the conversion's start, median dP in Pa (n):")
        out.append("    " + f"{'ms':>11}" + "".join(f"{f'{d} dBm':>16}" for d in powers))
        for b in sorted({r["into"] // INTO_BIN_MS for r in both}):
            cells = []
            for dbm in powers:
                v = [r["dp"] for r in both if r["dbm"] == dbm and r["into"] // INTO_BIN_MS == b]
                cells.append(f"{statistics.median(v):8.1f} ({len(v):4d})" if v else " " * 15)
            out.append(f"    {b * INTO_BIN_MS:5d}-{(b + 1) * INTO_BIN_MS:<5d}" + "".join(f"{c:>16}" for c in cells))

    edged = [r for r in rows if r["edge"] is not None and r["dp"] is not None]
    if edged:
        out.append("  a packet edge inside the conversion, ms after it started: median dP Pa / dT C (n)")
        for dbm in sorted({r["dbm"] for r in edged}, reverse=True):
            for label, rs in (("begins", [r for r in edged if r["dbm"] == dbm and r["tx1"]]),
                              ("ends", [r for r in edged if r["dbm"] == dbm and r["tx0"]])):
                cells = []
                for b in sorted({r["edge"] // EDGE_BIN_MS for r in rs}):
                    v = [r for r in rs if r["edge"] // EDGE_BIN_MS == b]
                    cells.append(f"{b * EDGE_BIN_MS}: {statistics.median(r['dp'] for r in v):.1f} / "
                                 f"{statistics.median(r['dt'] for r in v):.2f} ({len(v)})")
                out.append(f"    {dbm:>3} dBm {label:<7}" + "  ".join(cells))

    quiet = [r for r in rows if r["kind"] == "quiet" and r["ok"]]
    if len(quiet) >= 2:
        minutes = [r["t0"] / 60000 for r in quiet]
        p_slope = statistics.linear_regression(minutes, [r["p"] for r in quiet]).slope
        t_slope = statistics.linear_regression(minutes, [r["t"] for r in quiet]).slope
        out.append(f"  quiet baseline over the run: {p_slope:+.2f} Pa/min, {t_slope:+.3f} C/min")
        for phase in ("quiet1", "quiet2"):
            for seq in sorted({r["seq"] for r in quiet if r["phase"] == phase}):
                q = [r for r in quiet if r["phase"] == phase and r["seq"] == seq]
                out.append(f"    seq {seq} {phase} at {q[0]['t0'] / 60000:6.1f} min: "
                           f"P {statistics.median(r['p'] for r in q):9.1f} Pa  T {statistics.median(r['t'] for r in q):6.2f} C")

    if boot["vcell"]:
        out.append("  VCELL median, idle / during a packet:")
        markers = boot["markers"]
        for phase in phase_order(rows):
            spans = [(ms, markers[i + 1][0] if i + 1 < len(markers) else float("inf"))
                     for i, (ms, name, _) in enumerate(markers) if name == phase]
            v = [(volts, tx) for ms, volts, tx in boot["vcell"] if any(a <= ms < b for a, b in spans)]
            idle = [volts for volts, tx in v if not tx]
            busy = [volts for volts, tx in v if tx]
            out.append(f"    {phase:<7} {statistics.median(idle) if idle else float('nan'):.3f} V / "
                       f"{statistics.median(busy) if busy else float('nan'):.3f} V")
    return out


def trim_summary(boots):
    trims = {}
    for n, boot in enumerate(boots, 1):
        h = boot["header"]
        if h:
            trims.setdefault(trim_of(h), []).append(n)
    if not trims:
        return ["trim: no header lines, nothing to compare"]
    if len(trims) == 1:
        return [f"trim: the same in all {sum(map(len, trims.values()))} boots with a header"]
    out = ["trim differs between boots:"]
    for trim, ns in trims.items():
        out.append(f"  boots {','.join(map(str, ns))}: {trim}")
    return out


def plot_boot(n, boot, folder):
    rows = [r for r in boot["rows"] if r["ok"]]
    fig, axes = plt.subplots(3, 1, sharex=True, figsize=(12, 8))
    for kind in ("quiet", "after", "tx"):
        rs = [r for r in rows if r["kind"] == kind]
        x = [r["t0"] / 60000 for r in rs]
        axes[0].plot(x, [r["p"] / 100 for r in rs], ".", ms=2, label=kind)
        axes[1].plot(x, [r["t"] for r in rs], ".", ms=2, label=kind)
    for start, end, _ in boot["packets"]:
        for ax in axes:
            ax.axvspan(start / 60000, end / 60000, color="0.9", lw=0)
    axes[2].plot([ms / 60000 for ms, _, _ in boot["vcell"]], [v for _, v, _ in boot["vcell"]], ".", ms=3)
    axes[0].set_ylabel("P (hPa)")
    axes[1].set_ylabel("T (C)")
    axes[2].set_ylabel("VCELL (V)")
    axes[2].set_xlabel("time since boot (min), packets shaded")
    axes[0].legend(markerscale=4)
    axes[0].set_title(f"boot {n}")
    fig.tight_layout()
    fig.savefig(os.path.join(folder, f"boot{n}_timeline.png"), dpi=120)
    plt.close(fig)

    tx = [r for r in rows if r["kind"] == "tx" and r["dp"] is not None]
    fig, axes = plt.subplots(1, 2, figsize=(12, 4.5))
    for dbm in sorted({r["dbm"] for r in tx}, reverse=True):
        rs = [r for r in tx if r["dbm"] == dbm]
        axes[0].plot([r["into"] for r in rs], [r["dp"] for r in rs], ".", ms=3, label=f"{dbm} dBm")
        axes[1].plot([dbm + (i % 9 - 4) * 0.08 for i in range(len(rs))], [r["dp"] for r in rs], ".", ms=3)
    axes[0].set_xlabel("ms into the packet at the conversion's start")
    axes[0].set_ylabel("dP from the local quiet median (Pa)")
    axes[0].legend(markerscale=4)
    axes[1].set_xlabel("tx power (dBm)")
    axes[1].set_ylabel("dP (Pa)")
    fig.suptitle(f"boot {n}, readings with a packet on air at either end")
    fig.tight_layout()
    fig.savefig(os.path.join(folder, f"boot{n}_offsets.png"), dpi=120)
    plt.close(fig)


def plot_drift(boots, folder):
    fig, axes = plt.subplots(2, 1, sharex=True, figsize=(12, 6))
    for n, boot in enumerate(boots, 1):
        quiet = [r for r in boot["rows"] if r["kind"] == "quiet" and r["ok"]]
        x = [r["t0"] / 60000 for r in quiet]
        axes[0].plot(x, [r["p"] / 100 for r in quiet], ".", ms=2, label=f"boot {n}")
        axes[1].plot(x, [r["t"] for r in quiet], ".", ms=2)
    axes[0].set_ylabel("quiet P (hPa)")
    axes[1].set_ylabel("quiet T (C)")
    axes[1].set_xlabel("time since boot (min)")
    axes[0].legend(markerscale=4)
    fig.tight_layout()
    fig.savefig(os.path.join(folder, "drift.png"), dpi=120)
    plt.close(fig)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("log")
    a = ap.parse_args(argv)
    boots = parse(a.log)
    if not boots:
        sys.exit(f"no BARO lines in {a.log}")
    for boot in boots:
        prepare(boot)

    lines = []
    for n, boot in enumerate(boots, 1):
        lines += boot_summary(n, boot) + [""]
    lines += trim_summary(boots)
    folder = os.path.splitext(a.log)[0] + "_baro"
    os.makedirs(folder, exist_ok=True)
    if plt:
        for n, boot in enumerate(boots, 1):
            plot_boot(n, boot, folder)
        plot_drift(boots, folder)
    else:
        lines.append("matplotlib is not installed, no plots")
    text = "\n".join(lines) + "\n"
    with open(os.path.join(folder, "summary.txt"), "w") as f:
        f.write(text)
    print(text, end="")
    print(f"wrote {folder}")


if __name__ == "__main__":
    main()
