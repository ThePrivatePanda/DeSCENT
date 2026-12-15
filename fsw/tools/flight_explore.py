#!/usr/bin/env python3
"""Interactive view of one boot of a pulled flight log: altitude, rotation, acceleration and battery
on one zoomable time axis, with the firmware's phase events and the drops found on the IMU.
usage: flight_explore.py PULL_DIR BOOT OUT.html
Needs plotly. A drop is rotation at or above 300 deg/s held 1 s, spells under 5 s apart merged:
handling and drone flight never reach it."""
import math
import re
import sys

import plotly.graph_objects as go
from plotly.subplots import make_subplots

from descent_decode import decode_packet

GPS, BARO, ROT, ACC, SOC = '#257de0', '#f47230', '#6a4ce2', '#008a17', '#666666'


def load(pull, boot):
    rows, events = [], []
    for line in open(f'{pull}/ground.log'):
        m = re.search(rf'flash-boot{boot}\tPKT,55,([0-9A-F]{{110}}).*up=(\d+)', line)
        if m:
            p = decode_packet(bytes.fromhex(m[1]))
            if p['crc_ok']:
                rows.append((int(m[2]) / 1000, p))
            continue
        e = re.search(rf'flash-boot{boot}\t#DG,SYS,v1,up=\d+,source=(\w+),what=(\w+),part=(\w+),reason=(\w+),'
                      r'count=\d+,first_ms=(\d+).*?detail=(-?\d+)', line)
        if e:
            events.append((int(e[5]) / 1000, e[1], e[2], e[4], e[3], int(e[6])))
    return rows, events


def drops(t, rot):
    spells, start = [], None
    for ti, r in zip(t, rot):
        if r >= 300 and start is None:
            start = ti
        elif r < 300 and start is not None:
            if ti - start >= 1.0:
                spells.append([start, ti])
            start = None
    merged = []
    for s in spells:
        if merged and s[0] - merged[-1][1] < 5.0:
            merged[-1][1] = s[1]
        else:
            merged.append(s)
    return merged


def main(pull, boot, out):
    rows, events = load(pull, int(boot))
    t = [r[0] for r in rows]
    ok = lambda p, bit: p['validity'] >> bit & 1
    rot = [math.dist((0, 0, 0), p['gyro_dps']) if ok(p, 1) else None for _, p in rows]
    acc = [math.dist((0, 0, 0), p['accel_mps2']) if ok(p, 0) else None for _, p in rows]
    falls = drops(t, [r or 0 for r in rot])

    fig = make_subplots(rows=4, cols=1, shared_xaxes=True, vertical_spacing=0.03, row_heights=[0.4, 0.22, 0.22, 0.16],
                        subplot_titles=('Altitude, m', 'Rotation, deg/s (log)', 'Linear acceleration, m/s²', 'Battery, %'))
    fig.add_trace(go.Scattergl(x=[ti for ti, p in rows if ok(p, 6)], y=[p['pressure_alt_m'] for _, p in rows if ok(p, 6)],
                               mode='markers', marker=dict(size=3, color=BARO), name='barometer'), 1, 1)
    fig.add_trace(go.Scattergl(x=[ti for ti, p in rows if ok(p, 4)], y=[p['gps_alt_m'] for _, p in rows if ok(p, 4)],
                               mode='markers', marker=dict(size=4, color=GPS), name='GPS (MSL)'), 1, 1)
    fig.add_trace(go.Scattergl(x=t, y=rot, mode='lines', line=dict(width=1, color=ROT), name='rotation'), 2, 1)
    fig.add_trace(go.Scattergl(x=t, y=acc, mode='lines', line=dict(width=1, color=ACC), name='linear accel'), 3, 1)
    fig.add_trace(go.Scattergl(x=[ti for ti, p in rows if ok(p, 5)], y=[p['soc_pct'] for _, p in rows if ok(p, 5)],
                               mode='lines', line=dict(width=2, color=SOC), name='battery'), 4, 1)
    fig.update_yaxes(type='log', range=[0, 3.7], row=2, col=1)
    fig.add_hline(y=300, line=dict(color='#999', width=1, dash='dot'), row=2, col=1)

    air_from = None
    for te, src, what, why, part, detail in events:
        if src != 'phase':
            continue
        if what == 'toair' and air_from is None:
            air_from = te
        elif what in ('toground', 'asleep') and air_from is not None:
            fig.add_vrect(x0=air_from, x1=te, fillcolor='#e8eef5', line_width=0, layer='below')
            air_from = None
    if air_from is not None:
        fig.add_vrect(x0=air_from, x1=t[-1], fillcolor='#e8eef5', line_width=0, layer='below')
    for i, (s, e) in enumerate(falls, 1):
        fig.add_vrect(x0=s, x1=e, fillcolor='#f6d6e3', opacity=0.8, line_width=0, layer='below',
                      annotation_text=f'drop {i}', annotation_position='top left')

    ev = [(te, f'{src}: {what} ({why}, {part}){" " + str(detail) if src == "battery" else ""}')
          for te, src, what, why, part, detail in events if src in ('phase', 'battery')]
    fig.add_trace(go.Scatter(x=[e[0] for e in ev], y=[None] * len(ev), mode='markers', showlegend=False), 1, 1)
    for te, text in ev:
        fig.add_vline(x=te, line=dict(color='#bbb', width=1))
    fig.add_trace(go.Scatter(x=[e[0] for e in ev], y=[max((p['pressure_alt_m'] for _, p in rows if ok(p, 6)), default=0)] * len(ev),
                             mode='markers', marker=dict(symbol='triangle-down', size=9, color='#191919'),
                             text=[e[1] for e in ev], hoverinfo='text+x', name='firmware events'), 1, 1)

    name = pull.rstrip('/').split('/')[-1]
    fig.update_layout(title=f'{name}, boot {boot}: shaded blue = firmware in air, pink = drop (rotation over 300 deg/s)',
                      height=1000, hovermode='x unified', template='plotly_white',
                      legend=dict(orientation='h', y=1.04, x=0))
    fig.update_xaxes(title_text='uptime, s', row=4, col=1)
    fig.write_html(out, include_plotlyjs='cdn')
    for i, (s, e) in enumerate(falls, 1):
        print(f'drop {i}: {s:.1f}-{e:.1f} s ({e - s:.1f} s)')


if __name__ == '__main__':
    main(*sys.argv[1:4])
