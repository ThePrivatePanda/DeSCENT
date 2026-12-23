#!/usr/bin/env python3
"""Reconstruct drone drops from pulled flash logs.

usage: ./drop_reconstruct.py PULL_DIR [PULL_DIR ...] OUT_DIR
"""
import json
import math
import os
import sys
from datetime import datetime, timezone

import matplotlib
matplotlib.use('Agg')
import matplotlib.dates as mdates
import matplotlib.pyplot as plt
import numpy as np

import descent_decode
import flight_review

G = 9.81


def read_pull(path):
    """{boot: {'t', 'up', fields..., 'events'}} for every CRC-good record; t is the ground app's time in s."""
    boots = {}
    for line in open(os.path.join(path, 'ground.log'), errors='replace'):
        cols = line.rstrip('\n').split('\t')
        if len(cols) < 3 or not cols[1].startswith('flash-boot'):
            continue
        b = boots.setdefault(int(cols[1][len('flash-boot'):]), {'rows': [], 'events': []})
        text = cols[2]
        if text.startswith('PKT,55,'):
            fields = text.split(',')
            p = descent_decode.decode_packet(bytes.fromhex(fields[2]))
            if p['crc_ok']:
                up = int(next(f for f in fields if f.startswith('up='))[3:])
                b['rows'].append((int(cols[0]) / 1000, up / 1000, p))
        elif text.startswith('#DG,SYS,'):
            e = dict(kv.split('=', 1) for kv in text.split(',')[2:] if '=' in kv)
            b['events'].append(e)
    report = json.load(open(os.path.join(path, 'report.json')))
    sources = {b['n']: b['timeSource'] for b in report['boots']}
    out = {}
    for n, b in boots.items():
        if not b['rows']:
            continue
        b['rows'].sort(key=lambda r: r[1])
        ps = [r[2] for r in b['rows']]
        out[n] = {
            't': np.array([r[0] for r in b['rows']]),
            'up': np.array([r[1] for r in b['rows']]),
            'csid': ps[0]['csid'],
            'baro': np.array([p['pressure_alt_m'] for p in ps]),
            'gps_alt': np.array([p['gps_alt_m'] for p in ps]),
            'lat': np.array([p['lat_deg'] for p in ps]),
            'lon': np.array([p['lon_deg'] for p in ps]),
            'acc': np.array([p['accel_mps2'] for p in ps]),
            'gyro': np.array([p['gyro_dps'] for p in ps]),
            'quat': np.array([p['quat'] for p in ps]),
            'valid': np.array([p['validity'] for p in ps]),
            'events': b['events'],
            'anchored': sources[n] == 'anchor',
        }
        out[n]['baro_bad'] = flag_baro(out[n]['up'], out[n]['baro'])
    return out


def flag_baro(up, baro, pulse=3.0, step=6.0):
    """True for readings that sit above the clean track: a conversion overlapping a transmission.

    The record has no transmit bit. Every offset seen on 2026-12-06 reads high (+8 m on board 18 to
    +80 m on board 16) and steps on and off within one 200 ms conversion, so two checks:
    a pulse over `pulse` m above a 1.4 s opening (rolling min, then max), which passes any steady
    climb or fall unchanged; and for offsets that hold for seconds (board 15 sat +44 m high for 8 s
    after landing), a step of over `step` m above the clean track. The step is larger than the
    pulse because board 16 is +-5 m noisy while hovering. An offset that was already on when the
    log began (board 15, the first two minutes of boot 1) has no step up, only the step down at its
    end, so a step down of over `step` onto a flat level marks the readings before it as well.
    """
    new = np.r_[True, np.diff(baro) != 0]
    t, h = up[new], baro[new]
    lo = np.searchsorted(t, t - 0.7)
    hi = np.searchsorted(t, t + 0.7, side='right')
    eroded = np.array([h[a:b].min() for a, b in zip(lo, hi)])
    opened = np.array([eroded[a:b].max() for a, b in zip(lo, hi)])
    bad = h - opened > pulse
    bad |= above_track(t, h, bad, step, 8.0)
    # flat on both sides, or it is a fall ending in a landing
    for i in np.flatnonzero((h[:-1] - h[1:] > step) & (np.diff(t) < 0.5)):
        before = (t >= t[i] - 1.5) & (t <= t[i])
        after = ~bad & (t > t[i]) & (t <= t[i + 1] + 1.5)
        if (after.sum() >= 3 and before.sum() >= 3 and abs(np.polyfit(t[after], h[after], 1)[0]) < 2
                and abs(np.polyfit(t[before], h[before], 1)[0]) < 3):
            level = np.median(h[after])
            k = i
            while k >= 0 and h[k] > level + step:
                bad[k] = True
                k -= 1
    # each conversion is repeated in the records until the next one lands
    return bad[np.cumsum(new) - 1]


def above_track(t, h, skip, step, max_climb):
    """Readings over `step` above the last clean ones, extrapolated upward at up to `max_climb` m/s
    and never downward, or the track would run below the ground after a landing. A reading that far
    below the track restarts it: offsets only read high."""
    bad = np.zeros(len(t), bool)
    ts, hs = [], []
    for i in range(len(t)):
        if ts:
            recent = [j for j in range(len(ts)) if ts[-1] - ts[j] <= 1.0]
            slope = np.polyfit(np.array(ts)[recent], np.array(hs)[recent], 1)[0] if len(recent) >= 3 else 0.0
            pred = hs[-1] + np.clip(slope, 0, max_climb) * (t[i] - ts[-1])
            if h[i] > pred + step:
                bad[i] = True
                continue
            if h[i] < pred - step:
                ts, hs = [], []
        if not skip[i]:
            ts.append(t[i])
            hs.append(h[i])
            del ts[:-10], hs[:-10]
    return bad


def utc(b, up):
    return np.interp(up, b['up'], b['t'])


def hms(t):
    return datetime.fromtimestamp(t, timezone.utc).strftime('%H:%M:%S')


def day(t):
    return datetime.fromtimestamp(t, timezone.utc).strftime('%Y-%m-%d')


def load(pull_dirs):
    """Every boot of over 1000 records that can be put on the UTC clock."""
    boots = []
    for path in pull_dirs:
        pull = read_pull(path)
        for n, b in pull.items():
            b['n'] = n
            b['pull'] = os.path.basename(os.path.normpath(path))
            b['air'] = [(a / 1000, z / 1000, label)
                        for a, z, label in flight_review.air_stretches(b['events'], int(b['up'][-1] * 1000))]
            b['placed'] = 'anchor' if b['anchored'] else None
        for n, b in pull.items():
            nxt = pull.get(n + 1)
            # A boot that ended in the air was a reset, and the next boot started within seconds of it,
            # so it goes just before the next boot's anchored clock (to about 2 s: the clocks run 0.2-0.4% slow)
            if (not b['anchored'] and nxt and nxt['anchored'] and nxt['csid'] == b['csid']
                    and b['air'][-1][2].startswith('air, to the end')):
                b['t'] = nxt['t'][0] - nxt['up'][0] - (b['up'][-1] - b['up'])
                b['placed'] = 'reboot'
        boots += [b for b in pull.values() if b['placed'] and len(b['t']) > 1000]
    return boots


def phases(b):
    """(start, end, kind) in uptime for air and parked; the rest of the boot is ground."""
    out = [(a, z, 'air') for a, z, _ in b['air']]
    parked = None
    for e in b['events']:
        if e.get('source') != 'phase':
            continue
        at = int(e['first_ms']) / 1000
        if e['what'] == 'asleep':
            parked = at
        elif e['what'] in ('awake', 'toair') and parked is not None:
            out.append((parked, at, 'parked'))
            parked = None
    if parked is not None:
        out.append((parked, b['up'][-1], 'parked'))
    return out


def flights(boots):
    """Air stretches over 20 s from every board, joined where they overlap in UTC."""
    spans = sorted(((utc(b, a), utc(b, z), b) for b in boots for a, z, _ in b['air'] if z - a > 20),
                   key=lambda s: s[0])
    out = []
    for a, z, b in spans:
        if out and a <= out[-1]['end']:
            f = out[-1]
            f['end'] = max(f['end'], z)
        else:
            f = {'start': a, 'end': z, 'boots': []}
            out.append(f)
        if not any(x is b for x in f['boots']):
            f['boots'].append(b)
    for k, f in enumerate(out, 1):
        f['name'] = f'F{k}'
        f['boots'].sort(key=lambda b: -b['csid'])
    return out


def fall_drop(tau, vt):
    """Distance fallen from rest in time tau against quadratic drag with terminal speed vt."""
    x = G * tau / vt
    return vt * vt / G * (np.logaddexp(x, -x) - math.log(2))


def find_drops(b):
    """A drop is a spin of 300 deg/s or more held for 1 s: handling and the drone itself stay under
    that. Spells join unless the board lay still for a second between them, as a fall can slow
    its spin for longer than 3 s (board 15, 16:39)."""
    up = b['up']
    gyro = np.linalg.norm(b['gyro'], axis=1)
    acc = np.linalg.norm(b['acc'], axis=1)
    fast = gyro >= 300
    still = (gyro < 30) & (acc < 1)
    edges = np.flatnonzero(np.diff(np.r_[0, fast.astype(int), 0]))
    spells = [(up[i], up[j - 1]) for i, j in zip(edges[::2], edges[1::2]) if up[j - 1] - up[i] >= 1.0]
    joined = []
    for a, z in spells:
        between = still[(up > joined[-1][1]) & (up < a)] if joined else []
        if joined and (a - joined[-1][1] < 3 or not any(np.convolve(between, np.ones(20), 'valid') == 20)):
            joined[-1] = (joined[-1][0], z)
        else:
            joined.append((a, z))
    return [reconstruct(b, a, z) for a, z in joined]


def reconstruct(b, spin_start, spin_end):
    up = b['up']
    acc = np.linalg.norm(b['acc'], axis=1)
    gyro = np.linalg.norm(b['gyro'], axis=1)

    # release: walking back from the spin, the end of the first half second the board hung still
    # under the drone. Free fall reads about g of linear acceleration at once; the spin follows
    release = spin_start
    quiet = 0
    for j in np.flatnonzero((up >= spin_start - 10) & (up < spin_start))[::-1]:
        if np.median(acc[max(0, j - 2):j + 3]) < 5 and np.median(gyro[max(0, j - 2):j + 3]) < 60:
            quiet += 1
            if quiet == 10:
                break
        else:
            quiet = 0
            release = up[j]

    # impact: the last linear acceleration spike after the spin, before the board lies still
    near = np.flatnonzero((up >= spin_end - 1) & (up <= spin_end + 3))
    spikes = near[acc[near] > 15]
    impact = up[spikes[-1]] if len(spikes) else up[near[np.argmax(acc[near])]]
    T = impact - release

    new = np.r_[True, np.diff(b['baro']) != 0]
    clean = new & ~b['baro_bad']
    hover = clean & (up >= release - 2) & (up <= release - 0.2)
    settled = clean & (up >= impact + 2) & (up <= impact + 20)
    if settled.sum() < 5:
        settled = clean & (up >= impact + 2) & (up <= impact + 60)
    ground = np.median(b['baro'][settled])
    H = float(np.median(b['baro'][hover]) - ground)

    # Terminal speed from the height and the fall time alone: the barometer inside the fall is too
    # often offset to fit to, so it is a check
    lo, hi = 0.5, 200.0
    for _ in range(60):
        vt = (lo + hi) / 2
        lo, hi = (vt, hi) if fall_drop(T, vt) < H else (lo, vt)
    inside = clean & (up > release) & (up <= impact)
    ts, hs = up[inside] - release, b['baro'][inside] - ground
    rms = min(math.sqrt(np.mean((H - fall_drop(np.clip(ts - lag, 0, T), vt) - hs) ** 2)) for lag in np.arange(0, 0.55, 0.05))
    mid = inside & (up > release + 0.25 * T) & (up < release + 0.75 * T)
    baro_rate = -np.polyfit(up[mid], b['baro'][mid], 1)[0] if mid.sum() >= 4 else None

    valid_gps = ((b['valid'] & 16) > 0) & (b['lat'] != 0)
    gps_before = valid_gps & (up >= release - 3) & (up <= release)
    gps_settled = valid_gps & (up >= impact + 10) & (up <= impact + 40)
    landed = valid_gps & (up >= impact + 5) & (up <= impact + 60)
    released_at = np.flatnonzero(valid_gps & (up <= release))
    in_fall = (up >= release) & (up <= impact)
    spin = gyro[in_fall]
    return {
        'board': b['csid'], 'boot': b['n'], 'pull': b['pull'],
        'release_up': release, 'impact_up': impact,
        'release_utc': float(utc(b, release)), 'impact_utc': float(utc(b, impact)),
        'fall_s': T, 'height_m': H, 'vt': vt, 'mean_speed': H / T, 'impact_speed': vt * math.tanh(G * T / vt),
        'check_rms_m': rms, 'baro_rate': baro_rate,
        'spin_peak': float(spin.max()), 'spin_median': float(np.median(spin)),
        'gyro_saturated': float((np.abs(b['gyro'][in_fall]) >= 1990).any(axis=1).mean()),
        'ground_baro': ground,
        'gps_drop': float(np.median(b['gps_alt'][gps_before]) - np.median(b['gps_alt'][gps_settled]))
        if gps_before.any() and gps_settled.any() else None,
        'release_pos': (b['lat'][released_at[-1]], b['lon'][released_at[-1]]) if len(released_at) else None,
        'landing_pos': (np.median(b['lat'][landed]), np.median(b['lon'][landed])) if landed.any() else None,
        'records': int(in_fall.sum()), 'flagged': int((new & b['baro_bad'] & in_fall).sum()),
        'conversions': int((new & in_fall).sum()),
        'quat_valid': float(((b['valid'][in_fall] & 8) > 0).mean()),
    }


def enu(lat, lon, origin):
    lat0, lon0 = origin
    return (np.radians(np.asarray(lon) - lon0) * 6371000 * math.cos(math.radians(lat0)),
            np.radians(np.asarray(lat) - lat0) * 6371000)


BOARD_COLOURS = ['#0e7484', '#c8781a', '#6b4fa0', '#3f7d3a']
PHASE_COLOURS = {'ground': '#d9dfe3', 'air': '#9fd0d6', 'parked': '#8c96a0'}


def plot_flight(f, drops, path):
    lo, hi = f['start'] - 30, f['end'] + 30
    fig, (ax, strip) = plt.subplots(2, 1, figsize=(11, 5.6), sharex=True,
                                    gridspec_kw={'height_ratios': [6, 0.5 + 0.5 * len(f['boots'])]})
    to_dt = lambda t: [datetime.fromtimestamp(x, timezone.utc) for x in np.atleast_1d(t)]
    for k, b in enumerate(f['boots']):
        c = BOARD_COLOURS[k % len(BOARD_COLOURS)]
        m = (b['t'] >= lo) & (b['t'] <= hi)
        new = np.r_[True, np.diff(b['baro']) != 0] & m
        ok, bad = new & ~b['baro_bad'], new & b['baro_bad']
        ax.plot(to_dt(b['t'][ok]), b['baro'][ok], '.', ms=2.2, color=c, label=f'board {b["csid"]} barometer')
        ax.plot(to_dt(b['t'][bad]), b['baro'][bad], 'x', ms=3, mew=0.6, color=c, alpha=0.45,
                label=f'board {b["csid"]} barometer, flagged (transmit offset)')
        gps = m & ((b['valid'] & 16) > 0) & (b['lat'] != 0)
        ax.plot(to_dt(b['t'][gps]), b['gps_alt'][gps], '-', lw=1.1, color=c, alpha=0.8, label=f'board {b["csid"]} GPS (MSL)')
        strip.axhspan(k - 0.4, k + 0.4, color=PHASE_COLOURS['ground'], lw=0)
        for a, z, kind in phases(b):
            a, z = max(utc(b, a), lo), min(utc(b, z), hi)
            if z > a:
                strip.axhspan(k - 0.4, k + 0.4, *[(x - lo) / (hi - lo) for x in (a, z)], color=PHASE_COLOURS[kind], lw=0)
        for d in drops:
            if d['board'] == b['csid'] and lo <= d['release_utc'] <= hi:
                for when, label, y in ((d['release_utc'], 'release', d['ground_baro'] + d['height_m']),
                                       (d['impact_utc'], 'impact', d['ground_baro'])):
                    ax.axvline(to_dt(when)[0], color=c, lw=0.8, ls=':')
                    ax.plot(to_dt(when), [y], 'v' if label == 'release' else '^', color=c, ms=8, mec='k', mew=0.6)
                    ax.annotate(f'{label} b{b["csid"]} {hms(when)}', (to_dt(when)[0], y), fontsize=7, color=c,
                                xytext=(6, (10 if label == 'release' else -14) + (-1) ** (label == 'impact') * 11 * k),
                                textcoords='offset points')
    strip.set_yticks(range(len(f['boots'])), [f'board {b["csid"]}' for b in f['boots']], fontsize=8)
    strip.set_ylim(len(f['boots']) - 0.5, -0.5)
    strip.set_xlim(*to_dt([lo, hi]))
    for kind, c in PHASE_COLOURS.items():
        strip.plot([], [], 's', color=c, label=kind)
    strip.legend(loc='upper left', bbox_to_anchor=(1.005, 1.2), fontsize=7, frameon=False, title='firmware phase', title_fontsize=7)
    strip.xaxis.set_major_formatter(mdates.DateFormatter('%H:%M:%S', tz=timezone.utc))
    strip.set_xlabel(f'UTC, {day(f["start"])}')
    ax.set_ylabel('altitude, m (barometer: standard atmosphere; GPS: MSL)')
    ax.grid(alpha=0.3)
    ax.legend(loc='upper left', bbox_to_anchor=(1.005, 1), fontsize=7, frameon=False)
    clocks = ', '.join(f'board {b["csid"]} boot {b["n"]} ' + ('anchored' if b['placed'] == 'anchor' else 'placed by its reboot, +-2 s')
                       for b in f['boots'])
    ax.set_title(f'{f["name"]}  {hms(f["start"])}-{hms(f["end"])} UTC   ({clocks})', fontsize=9, loc='left')
    fig.tight_layout()
    fig.savefig(path, dpi=100)
    plt.close(fig)


def plot_track(f, drops, path):
    """False, and no file, when no board had a fix in the flight."""
    fixes = [(b, ((b['valid'] & 16) > 0) & (b['lat'] != 0) & (b['t'] >= f['start'] - 30) & (b['t'] <= f['end'] + 30))
             for b in f['boots']]
    if not any(m.any() for _, m in fixes):
        return False
    fig, ax = plt.subplots(figsize=(7, 6.2))
    first = min((b['t'][m][0], b['lat'][m][0], b['lon'][m][0]) for b, m in fixes if m.any())
    origin = first[1:]
    for k, (b, m) in enumerate(fixes):
        c = BOARD_COLOURS[k % len(BOARD_COLOURS)]
        if not m.any():
            continue
        x, y = enu(b['lat'][m], b['lon'][m], origin)
        ax.plot(x, y, '-', lw=1, color=c, label=f'board {b["csid"]} GPS')
        for d in drops:
            if d['board'] != b['csid'] or not f['start'] <= d['release_utc'] <= f['end']:
                continue
            if d['release_pos']:
                ax.plot(*enu(*d['release_pos'], origin), 'v', color=c, ms=10, mec='k', label=f'board {b["csid"]} release {hms(d["release_utc"])}')
            if d['landing_pos']:
                ax.plot(*enu(*d['landing_pos'], origin), 'X', color=c, ms=10, mec='k', label=f'board {b["csid"]} landing')
    ax.plot(0, 0, 'k+', ms=12, mew=2, label=f'take-off (first fix, {hms(first[0])})')
    ax.set_aspect('equal', 'datalim')
    ax.grid(alpha=0.3)
    ax.set_xlabel('east of take-off, m')
    ax.set_ylabel('north of take-off, m')
    ax.set_title(f'{f["name"]} ground track  {hms(f["start"])}-{hms(f["end"])} UTC', fontsize=9, loc='left')
    ax.legend(fontsize=7, loc='best')
    fig.tight_layout()
    fig.savefig(path, dpi=100)
    plt.close(fig)
    return True


def plot_drop(b, d, path):
    up = b['up']
    m = (up >= d['release_up'] - 4) & (up <= d['impact_up'] + 6)
    new = np.r_[True, np.diff(b['baro']) != 0] & m
    fig, (ax, sp) = plt.subplots(2, 1, figsize=(8, 5.6), sharex=True, gridspec_kw={'height_ratios': [3, 1.4]})
    rel = lambda x: x - d['release_up']
    ok, bad = new & ~b['baro_bad'], new & b['baro_bad']
    ax.plot(rel(up[ok]), b['baro'][ok] - d['ground_baro'], 'o', ms=3, color='#14202b', label='barometer')
    ax.plot(rel(up[bad]), b['baro'][bad] - d['ground_baro'], 'x', ms=5, color='#c8781a', label='barometer, flagged: transmit offset')
    gps = m & ((b['valid'] & 16) > 0) & (b['lat'] != 0)
    if gps.any():
        settled = np.median(b['gps_alt'][gps & (up > d['impact_up'] + 2)]) if (gps & (up > d['impact_up'] + 2)).any() else np.nan
        ax.plot(rel(up[gps]), b['gps_alt'][gps] - settled, '-', lw=1, color='#5a6875', label='GPS above its settled fix (lags)')
    t = np.linspace(-4, d['fall_s'] + 6, 600)
    h = np.where(t <= 0, d['height_m'], np.where(t >= d['fall_s'], 0, d['height_m'] - fall_drop(np.clip(t, 0, d['fall_s']), d['vt'])))
    ax.plot(t, h, '-', lw=2, color='#0e7484', label=f'drag fall from rest, terminal {d["vt"]:.1f} m/s')
    for x in (0, d['fall_s']):
        ax.axvline(x, color='k', lw=0.8, ls=':')
        sp.axvline(x, color='k', lw=0.8, ls=':')
    ax.set_ylim(-10, d['height_m'] + 30)
    ax.set_ylabel('m above landing (barometer)')
    ax.grid(alpha=0.3)
    ax.legend(fontsize=7, loc='upper right')
    ax.set_title(f'board {d["board"]}  released {hms(d["release_utc"])} UTC  from {d["height_m"]:.1f} m (barometer), '
                 f'{d["fall_s"]:.2f} s to impact', fontsize=9, loc='left')
    sp.plot(rel(up[m]), np.linalg.norm(b['gyro'][m], axis=1), '-', lw=0.8, color='#c8781a', label='spin, deg/s')
    sp.plot(rel(up[m]), np.linalg.norm(b['acc'][m], axis=1) * 50, '-', lw=0.6, color='#0e7484', alpha=0.7, label='linear accel x50, m/s2')
    sp.set_ylim(0, 3500)
    sp.legend(fontsize=7, loc='upper right')
    sp.set_xlabel('s since release (IMU)')
    sp.grid(alpha=0.3)
    fig.tight_layout()
    fig.savefig(path, dpi=100)
    plt.close(fig)


def write_page(b, d, path):
    up = b['up']
    m = np.flatnonzero((up >= d['release_up'] - 3) & (up <= d['impact_up'] + 5))
    new = np.r_[True, np.diff(b['baro']) != 0]
    gps = ((b['valid'] & 16) > 0) & (b['lat'] != 0)
    x, y = enu(b['lat'], b['lon'], d['landing_pos']) if d['landing_pos'] else (None, None)
    rows = [{
        't': round(float(up[i] - d['release_up']), 3),
        'h': round(float(b['baro'][i] - d['ground_baro']), 2) if new[i] else None,
        'f': int(b['baro_bad'][i]),
        'q': [round(float(v), 4) for v in b['quat'][i]] if b['valid'][i] & 8 else None,
        'w': round(float(np.linalg.norm(b['gyro'][i])), 1),
        'x': round(float(x[i]), 1) if x is not None and gps[i] else None,
        'y': round(float(y[i]), 1) if x is not None and gps[i] else None,
    } for i in m]
    drift = None
    if d['release_pos'] and d['landing_pos']:
        drift = float(np.hypot(*enu(*d['release_pos'], d['landing_pos'])))
    if d['gps_drop'] is None:
        gps_note = 'There was no GPS altitude on both sides of the fall.'
    elif abs(d['gps_drop'] - d['height_m']) > 15:
        gps_note = f'Its altitude is no use here: it put the release {d["gps_drop"]:.0f} m above the landing.'
    else:
        gps_note = f'Its altitude put the release {d["gps_drop"]:.0f} m above the landing, against the barometer\'s {d["height_m"]:.0f} m.'
    meta = {k: v for k, v in d.items() if isinstance(v, (int, float, str)) or v is None}
    meta.update({'release_hms': hms(d['release_utc']), 'drift_m': drift, 'gps_note': gps_note,
                 'landing': list(map(float, d['landing_pos'])) if d['landing_pos'] else None})
    page = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'drop_page.html')).read()
    page = page.replace('__TITLE__', f'Board {d["board"]}, drop {d["n"]}, {hms(d["release_utc"])} UTC')
    page = page.replace('__DATA__', json.dumps({'meta': meta, 'rows': rows}, default=float, separators=(',', ':')))
    open(path, 'w').write(page)


def write_summary(path, fl, drops, files):
    days = sorted({day(f['start']) for f in fl} | {day(d['release_utc']) for d in drops})
    lines = [f'# Drone drops, {", ".join(days)}', '',
             '| board | flight | release UTC | release height | fall time | mean speed | terminal speed | spin peak / median | gyro at limit | baro check rms | GPS height |',
             '|---|---|---|---|---|---|---|---|---|---|---|']
    for d in drops:
        gps = '–' if d['gps_drop'] is None else f'{d["gps_drop"]:.0f} m'
        lines.append(f'| {d["board"]} | {d["flight"]} | {hms(d["release_utc"])} | {d["height_m"]:.1f} m | {d["fall_s"]:.2f} s | '
                     f'{d["mean_speed"]:.1f} m/s | {d["vt"]:.1f} m/s | {d["spin_peak"]:.0f} / {d["spin_median"]:.0f} deg/s | '
                     f'{d["gyro_saturated"]:.0%} | {d["check_rms_m"]:.1f} m | {gps} |')
    pairs = [(a, b) for i, a in enumerate(drops) for b in drops[i + 1:] if abs(a['release_utc'] - b['release_utc']) < 5]
    lines += ['', f'Every spin of 300 deg/s or more held for 1 s is in the table: {len(drops)} drops, all reconstructed.',
              '', 'Boards released together (same drone, same second):', '']
    lines += [f'- {hms(a["release_utc"])}: board {a["board"]} {a["height_m"]:.1f} m, board {b["board"]} {b["height_m"]:.1f} m '
              f'({abs(a["height_m"] - b["height_m"]):.1f} m apart); fall times {a["fall_s"]:.2f} and {b["fall_s"]:.2f} s'
              for a, b in pairs]
    lines += ['', 'Flights (air stretches over 20 s, joined across boards where they overlap in UTC):', '']
    for f in fl:
        n = sum(f['start'] <= d['release_utc'] <= f['end'] for d in drops)
        lines.append(f'- {f["name"]} {hms(f["start"])}-{hms(f["end"])}: '
                     + ', '.join(f'board {b["csid"]} boot {b["n"]}' + ('' if b['placed'] == 'anchor' else ' (placed by its reboot, +-2 s)')
                                 for b in f['boots'])
                     + f'; {n} drop{"s" if n != 1 else ""}')
    lines += ['', 'Measured, from the pulled flash logs:', '',
              '- release and impact times: the IMU. Release is the free-fall onset (linear acceleration jumps to about g)'
              ' before a spin of 300 deg/s or more held 1 s; impact is the last acceleration spike over 15 m/s2 after the spin.',
              '- fall time: impact minus release.',
              '- release height: the clean barometer while the drone hovered (the last 2 s before release) minus the clean'
              ' barometer once the board lay on the ground. Mean speed is height over fall time.',
              '- spin: the length of the gyroscope vector over the fall. Each axis stops at 2000 deg/s, so where the'
              ' "gyro at limit" column is not 0% the peak and median are lower bounds.',
              '- UTC: the ground app\'s anchor fit for each boot. A boot with one anchor can be about 1 s off away from it.',
              '', 'Fitted:', '',
              '- terminal speed: a fall from rest against quadratic drag that covers the measured height in the measured'
              ' time. It is the curve drawn as the height through the fall; the curve itself is not measured.',
              '- baro check rms: the clean barometer readings inside the fall against that curve (best of 0-0.5 s lag).'
              ' It checks the curve; it does not set it.',
              '', 'Barometer offsets: every board transmitted at 22 dBm and a conversion that overlaps a transmission reads'
              ' 8-80 m high. The record has no bit for it. Readings that jump above the clean track are flagged and drawn as'
              ' crosses, and never enter a height. Short offsets are caught reliably; an offset level that holds for'
              ' minutes with no clean reading next to it can be missed, and some plots still show such stretches.',
              '', 'GPS altitude is a check only: in flight it lags and was often tens of metres wrong.', '',
              'Files:', ''] + [f'- {f}' for f in files] + ['']
    open(path, 'w').write('\n'.join(lines))


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    *pulls, out = sys.argv[1:]
    os.makedirs(out, exist_ok=True)
    boots = load(pulls)
    fl = flights(boots)
    drops = sorted((d for b in boots for d in find_drops(b)), key=lambda d: d['release_utc'])
    count = {}
    for d in drops:
        d['n'] = count[d['board']] = count.get(d['board'], 0) + 1
        d['flight'] = next((f['name'] for f in fl if f['start'] <= d['release_utc'] <= f['end']), '–')
        d['partner'] = ' '.join(f'Board {o["board"]}, on the same drone and released the same second, read {o["height_m"]:.1f} m.'
                                for o in drops if o is not d and abs(o['release_utc'] - d['release_utc']) < 5)
    files = []
    for f in fl:
        tag = f'{f["name"]}_{datetime.fromtimestamp(f["start"], timezone.utc):%H%M}_' + '-'.join(f'b{b["csid"]}' for b in f['boots'])
        plot_flight(f, drops, os.path.join(out, f'altitude_{tag}.png'))
        files.append(f'altitude_{tag}.png')
        files.append(f'track_{tag}.png' if plot_track(f, drops, os.path.join(out, f'track_{tag}.png'))
                     else f'(no track for {f["name"]}: no GPS fix)')
    for d in drops:
        b = next(b for b in boots if b['csid'] == d['board'] and b['n'] == d['boot'] and b['pull'] == d['pull'])
        plot_drop(b, d, os.path.join(out, f'drop_{d["board"]}_{d["n"]}.png'))
        write_page(b, d, os.path.join(out, f'fall_{d["board"]}_{d["n"]}.html'))
        files += [f'drop_{d["board"]}_{d["n"]}.png', f'fall_{d["board"]}_{d["n"]}.html']
    write_summary(os.path.join(out, 'summary.md'), fl, drops, files)
    for d in drops:
        print(f'board {d["board"]} drop {d["n"]}: {hms(d["release_utc"])} UTC, {d["height_m"]:.1f} m, {d["fall_s"]:.2f} s')


if __name__ == '__main__':
    main()
