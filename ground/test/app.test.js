// app.js in test/mock/fakedom.js: the requests the page makes of the app, and what it draws
// from the stream. Words and requests only.
const test = require('node:test');
const assert = require('node:assert');
const { dashboard } = require('./mock/fakedom.js');
const { numbered } = require('./mock/fakestream.js');

const VALID = { accel: true, gyro: true, mag: true, quat: true, gps: true, soc: true, env: true, fresh: true };
const unit = (csid, more) => Object.assign({ kind: 'unit', csid, label: String(csid), live: true, firstT: Date.now() - 5000, lastT: Date.now() - 100,
  packets: 12, missed: 0, resets: 0, repeats: 0, intervalMs: 1000, bestRssi: -80, bestSnr: 9, receptions: [{ rx: 'rx1', rssi: -80, snr: 9 }],
  lastValid: {}, saturatedCount: 0, state: 'OK', issues: [],
  latest: { crcOk: true, crcReceived: 0x1234, values: { csid, counter: 12, battery: 78, validity: 0xff, ax: 0, ay: 0, az: 9.8 }, valid: VALID, saturated: false } }, more);
const text = (html) => String(html).replace(/<[^>]*>/g, ' ').replace(/\s+/g, ' ').trim();

test('the page loads without the old decoder and sends nothing on load', async () => {
  const p = dashboard();
  await p.settle();
  for (const gone of ['packet.js', 'lines.js', 'fleet.js', 'recorder.js', 'exportcsv.js', 'serial.js']) assert.ok(!p.scripts.includes(gone), gone);
  assert.deepStrictEqual(p.posts(), [], 'never POST on load');
  assert.ok(p.calls.some((c) => c.url === '/api/model-settings' && c.method === 'GET'));
  assert.deepStrictEqual(p.net.urls, ['ws://127.0.0.1:8791/api/stream']);
});

test('live: the unit list is drawn from the stream, and a unit the app calls lost beeps and says so', async () => {
  const p = dashboard();
  await p.settle();
  const ws = p.net.last().open();
  const t0 = Date.now() - 5000;   // the run's first packet: the same on every row of the run, as the app sends it
  ws.send(numbered([unit(9, { firstT: t0 }), { kind: 'receiver', id: 'rx1', name: 'Mast', sf: 9, packets: 12, dups: 0, badCrc: 0, errors: 0, lastLine: Date.now() }, { kind: 'snapshot-end' }]));
  await p.every(250);
  const cards = text(p.$('fleet').querySelector('tbody').innerHTML);
  assert.match(cards, /CSID 9 OK/);
  assert.match(cards, /12 pkts/);
  assert.match(text(p.$('summary').innerHTML), /1 unit · 12 packets/);
  assert.ok(p.calls.some((c) => c.url === '/api/history?label=9'), 'the selected unit\'s graph is asked for');
  ws.send(Object.assign(unit(9, { state: 'LOST', firstT: t0 }), { seq: 4 }));
  await p.every(250);
  assert.match(p.$('toast').textContent, /^CSID 9 lost after/);
  assert.match(text(p.$('fleet').querySelector('tbody').innerHTML), /CSID 9 Lost/);
  assert.deepStrictEqual(p.sounds, [[660, 'sine', 0.18, 'eased'], [660, 'sine', 0.18, 'eased'], [660, 'sine', 0.18, 'eased']], 'three low notes, and nothing for the snapshot');
});

// The user, 2026-11-01: "beep every time it hears a chipsat. not on every transmission, but
// basically every time it gets the 0 counter packet ... so I also know if a new 'run' started"
test('a run starting is one plain beep: a board heard for the first time, or its counter starting again', async () => {
  const p = dashboard();
  await p.settle();
  const ws = p.net.last().open();
  const t0 = Date.now() - 60000;
  ws.send(numbered([unit(9, { firstT: t0 }), unit(12, { firstT: t0 }), { kind: 'receiver', id: 'rx1', name: 'Mast', sf: 9, packets: 24, dups: 0, badCrc: 0, errors: 0, lastLine: Date.now() }, { kind: 'snapshot-end' }]));
  await p.every(250);
  assert.deepStrictEqual(p.sounds, [], 'the snapshot on load is not news');
  let seq = 10;
  const send = (m) => ws.send(Object.assign(m, { seq: seq++ }));
  // packets and a repeat of the same run from a second receiver: nothing
  send({ kind: 'packet', csid: 9, label: '9', rx: 'rx1', t: Date.now(), rssi: -80, snr: 9, crcOk: true, values: { csid: 9, counter: 13 }, valid: VALID });
  send({ kind: 'packet', csid: 9, label: '9', rx: 'rx2', t: Date.now(), rssi: -85, snr: 7, crcOk: true, dup: true, values: { csid: 9, counter: 13 }, valid: VALID });
  send(unit(9, { firstT: t0, packets: 13, receptions: [{ rx: 'rx1', rssi: -80, snr: 9 }, { rx: 'rx2', rssi: -85, snr: 7 }] }));
  await p.every(250);
  assert.deepStrictEqual(p.sounds, []);
  // a board never heard before
  send(unit(15, { firstT: Date.now() - 500, packets: 1 }));
  await p.every(250);
  assert.deepStrictEqual(p.sounds, [[1000, 'square', 0.15, 'hard']], 'one 1 kHz square beep, switched on and off, no slide, nothing like the lost alarm');
  await p.every(250);
  assert.equal(p.sounds.length, 1, 'said once');
  // 9 restarts: the app retires its run and sends a new live row with a new first packet time.
  // Its first packet was missed, so the counter seen is 1, and it still counts
  p.sandbox.Date = Date;
  send(unit(9, { label: '9@' + t0, live: false, firstT: t0, state: 'LOST' }));
  send(unit(9, { firstT: Date.now() - 200, packets: 1 }));
  await p.every(250);
  assert.equal(p.sounds.length, 1, 'held off: a second sound within two seconds would be a burst');
  // after the hold-off the restart is heard
  const realNow = Date.now;
  Date.now = () => realNow() + 2500;
  try {
    send(unit(9, { firstT: realNow() - 100, packets: 2 }));
    await p.every(250);
    assert.equal(p.sounds.length, 2, 'the restart beeps');
    assert.deepStrictEqual(p.sounds[1], [1000, 'square', 0.15, 'hard']);
    // two boards up in one pass: one sound
    Date.now = () => realNow() + 6000;
    send(unit(21, { firstT: realNow() + 5000, packets: 1 }));
    send(unit(22, { firstT: realNow() + 5000, packets: 1 }));
    await p.every(250);
    assert.equal(p.sounds.length, 3, 'two new boards in one pass are one beep');
  } finally { Date.now = realNow; }
});

test('a reconnect\'s snapshot and a replay make no run sound', async () => {
  const p = dashboard();
  await p.settle();
  let ws = p.net.last().open();
  const t0 = Date.now() - 5000;
  ws.send(numbered([unit(9, { firstT: t0 }), { kind: 'snapshot-end' }]));
  await p.every(250);
  // the socket drops; the next connection's snapshot has a board that came up meanwhile
  ws.close();
  await p.every(250);
  ws = p.net.last().open();
  ws.send(numbered([unit(9, { firstT: t0 }), unit(12), { kind: 'snapshot-end' }]));
  await p.every(250);
  assert.deepStrictEqual(p.sounds, [], 'a snapshot is never news, also after a reconnect');
  ws.send(Object.assign(unit(15), { seq: 20 }));
  await p.every(250);
  assert.equal(p.sounds.length, 1);
  // in a replay the live fleet is not listened to
  await p.fire('file-open', 'change', { files: [{ name: 'drop.log', size: 4, text: async () => 'x' }], value: '' });
  await p.settle();
  ws.send(Object.assign(unit(33), { seq: 21 }));
  p.app.view.mode = 'replay';
  await p.every(250);
  p.net.last().open().send(numbered([unit(9, { firstT: t0 }), unit(44), { kind: 'snapshot-end' }]));
  await p.every(250);
  assert.equal(p.sounds.length, 1, 'nothing while replaying');
});

// The user, 2026-11-01: "I need confirmation from the tbeam that it's listening to the new SF
// and not just 'asked tbeam for x SF'". The firmware answers #SET,sf with its header, or #DG,ERR,sf.
test('a spreading factor counts only when the board\'s own header says so', async () => {
  const p = dashboard();
  await p.settle();
  const ws = p.net.last().open();
  const rxRow = (sf) => ({ kind: 'receiver', id: 'rx1', name: 'Mast', sf, packets: 12, dups: 0, badCrc: 0, errors: 0, lastLine: Date.now() });
  const header = (sf) => '#DG,RX,v1,id=72E53C,f=915.0,bw=125.0,sf=' + sf + ',cr=7,sync=0x12,pre=8,name=Mast,fw=1.2.2,sfchip=' + sf + ',rx=1';
  ws.send(numbered([rxRow(7), { kind: 'snapshot-end' }]));
  await p.every(250);
  let seq = 10;
  const send = (m) => ws.send(Object.assign(m, { seq: seq++ }));
  const rows = () => text(p.$('receivers').innerHTML);
  await p.fire('receivers', 'change', { dataset: { sf: 'rx1' }, value: '9' });
  assert.deepStrictEqual(p.posts().map((c) => c.url + ' ' + c.body), ['/api/receiver/rx1/config {"sf":9}']);
  assert.strictEqual(p.$('toast').textContent, 'Asked Mast for SF9, waiting for its header');
  assert.match(rows(), /Mast SF7 .*asked for SF9/, 'the row keeps what the board last said, and says the ask is pending');
  // a header still saying 7, printed before the command landed, decides nothing
  send({ kind: 'line', rx: 'rx1', t: Date.now(), text: header(7) });
  await p.settle();
  assert.match(rows(), /asked for SF9/);
  // the board's answer: its header with the new value, and the app's row following it
  send({ kind: 'line', rx: 'rx1', t: Date.now(), text: header(9) });
  send(rxRow(9));
  await p.every(250);
  assert.strictEqual(p.$('toast').textContent, 'Mast is listening on SF9');
  assert.match(rows(), /Mast SF9 .*SF9 confirmed/);
  // refused outright
  await p.fire('receivers', 'change', { dataset: { sf: 'rx1' }, value: '12' });
  send({ kind: 'line', rx: 'rx1', t: Date.now(), text: '#DG,ERR,sf' });
  await p.every(250);
  assert.strictEqual(p.$('toast').textContent, 'Mast refused SF12 and stays on SF9');
  assert.match(rows(), /Mast SF9 .*refused SF12/);
  assert.doesNotMatch(rows(), /confirmed/);
  // nothing back within the wait
  await p.fire('receivers', 'change', { dataset: { sf: 'rx1' }, value: '10' });
  assert.match(rows(), /asked for SF10/);
  p.net.runTimers();
  await p.every(250);
  assert.strictEqual(p.$('toast').textContent, 'No header from Mast in 4 s, so SF10 is not confirmed');
  assert.match(rows(), /Mast SF9 .*SF10 not confirmed/);
  // the chip on the factor but out of receive is not listening, whatever was asked
  await p.fire('receivers', 'change', { dataset: { sf: 'rx1' }, value: '11' });
  send({ kind: 'line', rx: 'rx1', t: Date.now(), text: header(11).replace('rx=1', 'rx=0') });
  p.net.runTimers();
  await p.every(250);
  assert.strictEqual(p.$('toast').textContent, 'Mast is on SF11 but its radio is not in receive');
  // firmware before 1.2.2 has no chip fields: its word, said as such
  await p.fire('receivers', 'change', { dataset: { sf: 'rx1' }, value: '8' });
  send({ kind: 'line', rx: 'rx1', t: Date.now(), text: '#DG,RX,v1,id=72E53C,f=915.0,bw=125.0,sf=8,cr=7,sync=0x12,pre=8,name=Mast,fw=1.2.1' });
  send(rxRow(8));
  await p.every(250);
  assert.strictEqual(p.$('toast').textContent, 'Mast says it is on SF8; its firmware does not read the radio chip back');
  assert.match(rows(), /Mast SF8 .*SF8 said, chip not read/);
});

test('the replay bar drives the replay in the app', async () => {
  const p = dashboard();
  await p.settle();
  await p.fire('file-open', 'change', { files: [{ name: 'drop.log', size: 4, text: async () => 'x' }], value: '' });
  const open = p.posts()[0];
  assert.strictEqual(open.url, '/api/replay/open?name=drop.log&size=4');
  assert.deepStrictEqual(p.net.urls.slice(-1), ['ws://127.0.0.1:8791/api/replay/r1/stream']);
  assert.strictEqual(p.$('replay').hidden, false);
  assert.ok(p.calls.some((c) => c.url === '/api/replay/r1' && c.method === 'GET'), 'where it is, asked');
  p.net.last().open().send(numbered([unit(9), { kind: 'snapshot-end' }]));
  await p.every(250);
  assert.match(p.$('toast').textContent, /^Opened drop\.log: 10 lines, 3 packets/);
  assert.match(text(p.$('rp-file').innerHTML), /line 10 of 10 · 3 packets/);
  const before = p.posts().length;
  // at the end, so Play starts again from the top
  await p.fire('rp-play', 'click');
  assert.deepStrictEqual(p.posts().slice(before).map((c) => c.url + ' ' + (c.body || '')), [
    '/api/replay/r1/speed {"speed":60}', '/api/replay/r1/seek {"position":0}', '/api/replay/r1/play ']);
  await p.fire('rp-speed', 'change', { value: '600' });
  await p.fire('rp-pos', 'change', { value: '4' });
  assert.deepStrictEqual(p.posts().slice(-2).map((c) => c.url + ' ' + c.body), ['/api/replay/r1/speed {"speed":600}', '/api/replay/r1/seek {"position":4}']);
  await p.fire('rp-csv', 'click');
  assert.ok(p.calls.some((c) => c.url === '/api/replay/r1/csv'));
  assert.match(p.$('toast').textContent, /Saved 2 rows to drop\.csv/);
  assert.ok(!p.calls.some((c) => c.url.startsWith('/api/stream')), 'the live stream is never asked to replay');
  await p.fire('rp-exit', 'click');
  assert.strictEqual(p.posts().slice(-1)[0].url, '/api/replay/r1/close');
  assert.strictEqual(p.$('replay').hidden, true);
});

test('Open in Replay names the app\'s own file', async () => {
  const p = dashboard();
  await p.settle();
  await p.app.openServerLog('pull-1/ground.log', { dir: '/data/pull-1' });
  assert.strictEqual(p.posts()[0].url, '/api/replay/open?path=pull-1%2Fground.log');
  assert.strictEqual(p.$('rp-raw').hidden, false, 'a pull has its dump beside it');
});

test('the drawer: a status field posts to the app, a graph field stays in this browser', async () => {
  const p = dashboard({ model: { lostAfterMs: 120000 } });
  await p.settle();
  const input = (key, value) => ({ tagName: 'INPUT', type: 'number', value, dataset: { key } });
  await p.fire('settings-form', 'change', input('lostMin', '3'));
  assert.deepStrictEqual(p.posts().map((c) => c.url + ' ' + c.body), ['/api/model-settings {"lostAfterMs":180000}']);
  assert.strictEqual(p.$('toast').textContent, 'Lost after silence of (min): 3');
  await p.fire('settings-form', 'change', input('maxPoints', '500'));
  assert.strictEqual(p.posts().length, 1, 'no request for a display setting');
  assert.strictEqual(JSON.parse(p.stored['dg-settings-v1']).maxPoints, 500);
  assert.ok(!('lostAfterMs' in JSON.parse(p.stored['dg-settings-v1'])));
  // another screen changes one; it arrives on the stream
  p.net.last().open().send(numbered([{ kind: 'snapshot-end' }, { kind: 'settings', lowBatteryPct: 30 }]));
  await p.settle();
  assert.strictEqual(p.app.model.values.lowBatteryPct, 30);
  assert.strictEqual(p.app.live.cfg.lowBatteryPct, 30);
});

// 2026-11-16: the ChipSat's console on the ST-Link sat in the receivers strip as rx2
test('a ChipSat console is never in the receivers strip', async () => {
  const ports = {
    ports: [
      { key: 'rx1', port: '/dev/ttyUSB0', usb: '10c4:ea60', status: 'open', rxId: '72E53C', rxName: 'Mast', role: 'receiver', csid: null },
      { key: 'rx2', port: '/dev/ttyACM2', usb: '0483:3754', status: 'open', rxId: null, role: 'console', csid: 9 },
    ],
    boards: [],
    log: null,
  };
  const p = dashboard({ answer: (url) => (url === '/api/ports' ? { ok: true, status: 200, json: async () => ports } : null) });
  await p.settle();
  const ws = p.net.last().open();
  // a receiver row for the console's key, as lines before it said what it was would leave
  ws.send(numbered([{ kind: 'receiver', id: 'rx1', name: 'Mast', sf: 9, packets: 12, dups: 0, badCrc: 0, errors: 0, lastLine: Date.now() },
    { kind: 'receiver', id: 'rx2', name: null, packets: 0, dups: 0, badCrc: 0, errors: 0, lastLine: Date.now() }, { kind: 'snapshot-end' }]));
  await p.every(250);
  const rows = p.$('receivers').innerHTML;
  assert.match(rows, /data-rx="rx1"/);
  assert.doesNotMatch(rows, /data-rx="rx2"/);
  await p.fire('btn-connect', 'click');
  assert.strictEqual(p.$('toast').textContent, '1 receiver found');
});

test("an SDR's row on Live lists its factors instead of an SF select, its counts by factor, and follows the program's state", async () => {
  const ports = {
    ports: [{ key: 'cmd:sdr', port: 'python3 sdr_rx.py', usb: '', status: 'open', rxId: 'EEF522', rxKind: 'sdr', role: 'receiver', csid: null }],
    boards: [],
    log: null,
  };
  const prog = {
    key: 'cmd:sdr', command: 'python3 sdr_rx.py', sdrLine: true, on: true, gain: null, state: 'running', startedAt: Date.now() - 9000, nextAt: null,
    starts: 1, lastExit: null, fatal: null, lastWords: null, said: [],
    header: { t: Date.now() - 8000, fields: { id: 'EEF522', kind: 'sdr', sfs: '10+11+12', gain: 'auto', fw: '0.2.0' } },
    stats: { beat: null, bySf: [{ sf: 12, packets: 3, badCrc: 1, headerDamaged: 2, other: 0, lastT: Date.now(), lastSnr: 8.4, boards: [9] }] },
  };
  const programs = { sdrLine: true, programs: [prog] };
  const json = (j) => ({ ok: true, status: 200, json: async () => j });
  const p = dashboard({ answer: (url) => (url === '/api/ports' ? json(ports) : url === '/api/programs' ? json(programs) : null) });
  await p.settle();
  const ws = p.net.last().open();
  ws.send(numbered([{ kind: 'receiver', id: 'cmd:sdr', boardId: 'EEF522', name: null, sf: null, info: { id: 'EEF522', kind: 'sdr', sfs: '10+11+12' },
    packets: 3, unique: 3, dups: 0, badCrc: 0, errors: 3, lastLine: Date.now(), lastT: Date.now() }, { kind: 'snapshot-end' }]));
  await p.every(2000);
  await p.fire('receivers', 'click', { closest: (sel) => (sel === '.rx[data-rx]' ? { dataset: { rx: 'cmd:sdr' } } : null) });
  let row = p.$('receivers').innerHTML;
  assert.match(text(row), /SDR EEF522 SF10–12 · 3 pkts live/);
  assert.match(text(row), /SDR, listens on SF10, SF11 and SF12 · SF12: 3 packets, 1 bad CRC \(-7\), 2 header damaged \(-24\)/);
  assert.doesNotMatch(row, /started by/);
  assert.doesNotMatch(row, /<select|data-close/);

  const fields = Object.assign({}, prog.header.fields, { mods: 'lora+lrfhss' });
  programs.programs = [Object.assign({}, prog, { header: Object.assign({}, prog.header, { fields }) })];
  await p.every(2000);
  assert.match(text(p.$('receivers').innerHTML), /SDR EEF522 3 pkts live SF10–12 · LR-FHSS SDR, listens on SF10, SF11, SF12 and LR-FHSS/);
  // a click inside rx-more is its controls' own, so the list the row is opened by stays out of it
  assert.match(p.$('receivers').innerHTML, /<\/span><span class="rx-meta rx-heard">SF10–12 · LR-FHSS<\/span><div class="rx-more">/);

  programs.programs = [Object.assign({}, prog, { state: 'stopped', fatal: '2', lastWords: 'No RTL-SDR plugged in', nextAt: Date.now() + 30500 })];
  await p.every(2000);
  row = text(p.$('receivers').innerHTML);
  assert.match(row, /SF10–12 · 3 pkts stopped/);
  assert.match(row, /No RTL-SDR plugged in\. Starts again in 3\d s\./);
  programs.programs = [Object.assign({}, prog, { state: 'off', on: false })];
  await p.every(2000);
  assert.match(p.$('receivers').innerHTML, /<span class="mark off">off<\/span>/);
});

// The Map tab with a flight view that keeps what it is shown, since the map needs WebGL
async function mapPage(o) {
  const p = dashboard(o);
  const shown = [];
  p.sandbox.DG.FlightView = class { show(flights) { shown.push(flights); } };
  await p.settle();
  p.$('tabs').children.find((b) => b.dataset.tab === 'map').handlers.click[0]();
  return Object.assign(p, { shown });
}

test('the Find card reads a parked board\'s charge and position off its ground packet', async () => {
  const p = await mapPage();
  const packet = { csid: 21, lat: 42.443, lon: -76.501, chargePct: 80.6, tempC: 21.5, fixAgeMin: [2, 4] };
  const ground = (g) => ({ packet: Object.assign({}, packet, g), firstT: Date.now(), lastT: Date.now(), copies: 1, expected: 8 });
  p.net.last().open().send(numbered([unit(21, { packets: 0, latest: null, ground: ground() }), unit(9, { ground: ground({ csid: 9, lat: null, lon: null, chargePct: null }) }), unit(12), { kind: 'snapshot-end' }]));
  p.app.redraw();
  const card = (key) => p.shown.at(-1).find((f) => f.key === key).card;
  assert.deepEqual([card('21').battery, card('21').held], [80.6, { lat: 42.443, lon: -76.501, age: '2 min to 4 min' }]);
  assert.deepEqual([card('9').battery, card('9').held], [null, null], 'not the flight packet\'s from before it parked');
  assert.equal(card('12').battery, 78);
  assert.deepEqual(['21', '9', '12'].map((k) => card(k).parked), [true, true, false]);
});

test('a replay\'s table keeps its log\'s name when another log is opened while it loads', async () => {
  let table;
  const p = dashboard({ answer: (url) => (url === '/api/replay/r1/csv' ? new Promise((r) => { table = r; }) : null) });
  await p.settle();
  await p.app.openServerLog('a.log');
  const saving = p.fire('rp-csv', 'click');
  await p.settle();
  await p.app.openServerLog('b.log');
  table({ ok: true, status: 200, text: async () => 'time_ms,csid\n1,9\n' });
  await saving;
  assert.match(p.$('toast').textContent, /^Saved 1 rows to a\.csv/);
});

test('the 3D markers go when the last flight does', async () => {
  const p = dashboard();
  await p.settle();
  const did = [];
  const view = Object.assign(Object.create(p.sandbox.DG.FlightView.prototype), { flights: [], mode: '3d',
    air: { scene: {}, build: (flights) => did.push(['build', flights.length]), glyphs: () => {} }, map: { triggerRepaint: () => did.push('repaint') } });
  view.drawAir();
  assert.deepEqual(did, [['build', 0], 'repaint']);
});

test('Station here takes the last fix, from an earlier run when this one has none', async () => {
  const p = dashboard();
  await p.settle();
  const at = (t, lat, gps) => ({ t, lat, lon: -76.5, ok: { gps } });
  const station = (before, samples) => {
    let set = null;
    const view = Object.assign(Object.create(p.sandbox.DG.FlightView.prototype), {
      flights: [{ key: '9', name: 'CSID 9', before, samples, trail: p.sandbox.DG.flight.trail(samples, [], null) }],
      setStation: (lat, lon, from) => { set = [lat, lon, from]; } });
    view.onSide({ target: { closest: () => ({ dataset: { stationFrom: '9' } }) } });
    return set && set.slice(0, 2);
  };
  const old = { samples: [at(100, 42.1, true)] };
  const landed = { samples: [at(200, 42.2, true), at(201, 42.3, true), at(202, 42.9, false)] };
  assert.deepEqual(station([old, landed], [at(300, 42.9, false)]), [42.3, -76.5]);
  assert.deepEqual(station([old, landed], [at(300, 42.4, true)]), [42.4, -76.5], 'this run\'s own fix comes first');
  assert.equal(station([], [at(300, 42.9, false)]), null);
});

test('opening a replay leaves the unit picked on Live picked', async () => {
  const p = dashboard();
  await p.settle();
  p.net.last().open().send(numbered([unit(9), unit(12), { kind: 'snapshot-end' }]));
  await p.fire('sel-unit', 'change', { value: '12' });
  await p.app.openServerLog('a.log');
  assert.equal(p.app.view.sel, null);
  p.net.last().open().send(numbered([unit(30), unit(31), { kind: 'snapshot-end' }]));
  await p.fire('sel-unit', 'change', { value: '31' });
  await p.app.openServerLog('b.log');
  assert.equal(p.app.view.sel, null, 'nor does a second log start on the first one\'s unit');
  await p.fire('rp-exit', 'click');
  assert.equal(p.app.view.sel, '12');
});
