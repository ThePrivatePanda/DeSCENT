// The Live screen's cards, summary, detail and runs, from js/livecards.js, over units that
// came off the app's stream (test/mock/fakestream.js). Words only: how they look is the
// browser's business.
const test = require('node:test');
const assert = require('node:assert');
const S = require('../web/js/stream.js');
const V = require('../web/js/livecards.js');
const { page } = require('./mock/fakepage.js');
const { fakeNet, numbered } = require('./mock/fakestream.js');

const VALID = Object.fromEntries(S.VALIDITY_BITS.map((b) => [b.key, true]));
const validOf = (mask) => Object.fromEntries(S.VALIDITY_BITS.map((b) => [b.key, ((mask >> b.bit) & 1) === 1]));
const VALUES = { lat: 0, lon: 0, gpsAlt: -17, envAlt: 233.79, ax: -0.03, ay: 0, az: -0.03, gx: 0.1, gy: -0.1, gz: -0.1,
  mx: -8.4, my: -23.2, mz: -55.6, qi: 0.0497, qj: 0.0199, qk: -0.9805, qr: 0.2057, temp: 26.82, pressure: 983.9,
  humidity: 43.35, counter: 4, csid: 9, battery: 54.5, validity: 0xff };
// A unit row as the app sends it: fleet.js's unit, plus its state and issues
function unit(more, latest) {
  const m = Object.assign({ csid: 9, packets: 1, missed: 0, resets: 0, repeats: 0, firstT: 0, lastT: 0, intervalMs: null,
    bestRssi: -80, bestSnr: 10, receptions: [{ rx: 'A', rssi: -80, snr: 10 }], lastValid: {}, saturatedCount: 0,
    state: 'OK', issues: [] }, more);
  const values = Object.assign({}, VALUES, { csid: m.csid }, latest);
  return Object.assign({ kind: 'unit', label: String(m.csid), live: true,
    latest: { crcOk: true, crcReceived: 0x2309, values, valid: validOf(values.validity), saturated: false } }, m);
}
const rx = (id, packets) => ({ kind: 'receiver', id, name: id, sf: 9, packets, dups: 0, badCrc: 0, errors: 0, lastLine: 0 });
// The fleet a page has once the app's snapshot is in
function fleetFrom(msgs) {
  const net = fakeNet();
  const c = new S.StreamClient('ws://x/api/stream', { WebSocket: net.WebSocket, setTimeout: net.setTimeout }).start();
  net.last().open().send(numbered(msgs.concat([{ kind: 'snapshot-end' }])));
  return c.fleet;
}

// CSID 9 as in the design frame: 425 packets, 79.5 %, heard by two receivers, interval 250 ms
function nine() {
  return fleetFrom([rx('A', 425), rx('B', 1),
    unit({ packets: 425, firstT: 0, lastT: 424 * 250 + 100, intervalMs: 250, staleAfterMs: 5000, bestRssi: -73,
      receptions: [{ rx: 'A', rssi: -73, snr: 10 }, { rx: 'B', rssi: -88.5, snr: 10 }] }, { battery: 79.5, validity: 0x6f, counter: 424 })]);
}
const text = (html) => html.replace(/<[^>]*>/g, ' ')
  .replace(/&lt;/g, '<').replace(/&gt;/g, '>').replace(/&quot;/g, '"').replace(/&amp;/g, '&')
  .replace(/\s+/g, ' ').trim();
const count = (s, re) => (s.match(re) || []).length;


test('a unit card has the words of the frame and no missed count', () => {
  const f = nine();
  const u = f.units.get(9);
  const t = u.lastT + 200;
  const html = V.unitCardHtml(u, f.state(u, t), t - u.lastT, 2, { runs: 3, staleMs: f.staleAfterMs(u), sel: true, cfg: f.cfg });
  const s = text(html);
  for (const w of ['CSID 9', 'OK', '3 runs', '0.2 s ago', '79.5 %', '-73.0 dBm', '425 pkts', '2 of 2 rx']) assert.ok(s.includes(w), w + ' in ' + s);
  assert.doesNotMatch(s, /missed/i);
  assert.match(html, /data-runs="9"/, 'the runs pill opens the Runs tab');
  assert.match(html, /class="ucard card sel"/);
  assert.equal(count(html, /NOT valid/g), 2, '0x6F clears two bits');
});

test('a 2.7.2 board shows its sun sensors on its card, an older one nothing', () => {
  const card = (latest) => text(V.unitCardHtml(fleetFrom([rx('A', 1), unit({ staleAfterMs: 5000 }, latest)]).units.get(9), 'OK', 100, 1,
    { runs: 1, staleMs: 5000, cfg: { lowBatteryPct: 20, weakRssiDbm: -115 } }));
  assert.match(card({ sunTopMv: 124, sunBottomMv: null }), /Sun 124 \/ — mV/);
  assert.doesNotMatch(card({}), /Sun/);
});

test('a unit says the spreading factor its last packet came in on', () => {
  const on = (...sf) => fleetFrom([rx('A', 1), rx('B', 1), unit({ staleAfterMs: 5000,
    receptions: sf.map((n, i) => ({ rx: 'AB'[i], rssi: -80, snr: 10, sf: n })) })]).units.get(9);
  const card = (u) => text(V.unitCardHtml(u, 'OK', 100, 2, { runs: 1, staleMs: 5000, cfg: { lowBatteryPct: 20, weakRssiDbm: -115 } }));
  const detail = (u) => text(V.detailHtml(u, { state: 'OK', t: 100, run: 1, runs: 1, rx: [], cfg: {} }));
  assert.match(card(on(12)), /SF12/);
  assert.match(detail(on(12)), /Spreading factor SF12/);
  assert.match(detail(on(12, 12)), /Spreading factor SF12 /, 'two receivers on one SF say it once');
  assert.match(detail(on(9, 12)), /Spreading factor SF9, SF12/);
  // No header from the receiver yet, or a row from before the field
  assert.doesNotMatch(card(on(null)), /SF/);
  assert.match(detail(on(null)), /Spreading factor —/);
  const fhss = fleetFrom([unit({ bestRssi: null, receptions: [{ rx: 'cmd:sdr', rssi: null, snr: 12.3, mod: 'lrfhss', cr: '1/3', hop: 137 }] })]).units.get(9);
  assert.match(detail(fhss), /Downlink LR-FHSS, CR 1\/3/);
  assert.doesNotMatch(detail(fhss), /SF|NaN|undefined/);
  assert.match(detail(fleetFrom([unit({})]).units.get(9)), /Spreading factor —/);
});

test("a unit card marks a charge under the low battery limit, and shows an old log's volts byte as the number it reads", () => {
  const card = (battery) => V.unitCardHtml(fleetFrom([unit({}, { battery })]).units.get(9), 'OK', 100, 1, { runs: 1, staleMs: 5000, cfg: { lowBatteryPct: 20, weakRssiDbm: -115 } });
  assert.match(card(19.5), /class="low" title="Below 20\.0 %, the low battery limit"><b>19\.5<\/b> %/);
  assert.doesNotMatch(card(20), /title="Below/);
  assert.match(text(card(127.5)), /127\.5 %/);
});

test('a unit card and its runs pill keep keyboard focus across the 250 ms repaint', () => {
  const f = nine();
  const u = f.units.get(9);
  const html = V.unitCardHtml(u, f.state(u, u.lastT), 0, 2, { runs: 3, staleMs: f.staleAfterMs(u), sel: false, cfg: f.cfg });
  // shell.paint puts focus back on the element with the same data-keep
  assert.match(html, /class="ucard"[^>]*data-keep="card-9"/);
  assert.match(html, /data-runs="9"[^>]*data-keep="runs-9"|data-keep="runs-9"[^>]*data-runs="9"/);
});

test('the issues line counts lost, stale and low battery as the app said them, or says there are none', () => {
  const f = fleetFrom([rx('A', 9),
    unit({ csid: 7, state: 'LOST' }), unit({ csid: 3, state: 'STALE' }),
    unit({ csid: 12, state: 'OK', issues: ['low battery'] }, { battery: 12 })]);
  const t = 762500;
  assert.equal(V.issuesText(f, t), '1 lost · 1 stale · 1 low battery');
  const ok = fleetFrom([rx('A', 3), unit({ csid: 1 }, { battery: 80 })]);
  assert.equal(V.issuesText(ok, 2500), 'No issues');
});

test('the summary counts units and packets with one number format', () => {
  const f = { summary: () => ({ heard: 4, packets: 2588 }) };
  assert.equal(text(V.summaryHtml(f, 0)), '4 units · 2,588 packets');
  assert.equal(text(V.summaryHtml({ summary: () => ({ heard: 1, packets: 425 }) }, 0, 318)), '1 unit · 318 lines read');
});

// Review focus 1
test('no packets yet: 0 units, no stray CSID, a connected receiver with 0 packets', () => {
  const f = fleetFrom([]);
  assert.equal(text(V.summaryHtml(f, 0)), '0 units · 0 packets');
  assert.equal(V.fleetHtml(f, 0, { sort: 'attention', sel: null }), '');
  const none = text(V.detailHtml(null));
  assert.match(none, /Select a unit/);
  assert.doesNotMatch(none, /CSID/);
  const st = V.receiverState(null, { status: 'open' }, 1000);
  const row = text(V.receiverRowHtml({ key: 'rx1', name: 'Mast', id: '', packets: 0, word: st.word, cls: st.cls, index: 0 }));
  assert.match(row, /Mast/);
  assert.match(row, /0 pkts/);
  assert.match(row, /nothing heard/);
});

// Review focus 2
test('a unit with every validity bit clear: every group says not valid, values are dashes', () => {
  const f = fleetFrom([rx('A', 3), unit({ csid: 5, packets: 3, lastT: 2000 }, { validity: 0 })]);
  const u = f.units.get(5);
  const html = V.detailHtml(u, { state: 'OK', t: 2100, run: 1, runs: 1, rx: [{ name: 'Mast', rssi: -80, snr: 10 }], cfg: f.cfg });
  assert.equal(count(html, /kicker bad">Not valid/g), 6, 'GPS, Environment, Accelerometer, Gyroscope, Magnetometer, Orientation');
  assert.doesNotMatch(html, /NaN|undefined/);
  const s = text(html);
  for (const w of ['Latitude — °', 'Temperature — °C', 'X — m/s²', 'real —', 'State of charge — %']) assert.ok(s.includes(w), w + ' in ' + s);
  const card = V.unitCardHtml(u, 'OK', 100, 1, { runs: 1, staleMs: f.staleAfterMs(u), cfg: f.cfg });
  assert.equal(count(card, /NOT valid/g), 8);
  assert.match(text(card), /— %/);
});

test('the detail head says when, which run, and offers the join', () => {
  const f = nine();
  const u = f.units.get(9);
  const t = u.lastT + 200;
  const s = text(V.detailHtml(u, { state: 'OK', t, run: 3, runs: 3, rx: [], cfg: f.cfg }));
  assert.match(s, /^CSID 9 OK Last packet \d\d:\d\d:\d\d · 0\.2 s ago · run 3 of 3 join runs/);
  // the validity letters and the mask in hex, on their own line under the head
  assert.match(V.detailHtml(u, { state: 'OK', t, run: 3, runs: 3, rx: [], cfg: f.cfg }), /<div class="validity-line"><span class="bits">(<span[^>]*>[A-Z]<\/span>){8}<\/span><span class="hex">0x6F<\/span><\/div><\/div>/);
  assert.match(V.detailHtml(u, { state: 'OK', t, run: 1, runs: 1, rx: [], cfg: f.cfg }), /^(?![\s\S]*join runs)/);
  assert.match(text(V.detailHtml(u, { state: 'OK', t, run: 2, runs: 3, rx: [], cfg: f.cfg, replay: true })), /Packet at \d\d:\d\d:\d\d · run 2 of 3/);
});

// Review focus 3
test('thirty runs of one board: the pill says 30 runs and the list has one card', () => {
  const runs = [];
  for (let run = 0; run < 29; run++) {
    runs.push(unit({ csid: 4, label: '4' + String.fromCharCode(97 + (run % 26)) + (run >= 26 ? run : ''), live: false, gen: run,
      packets: 3, firstT: run * 3000 + 1000, lastT: run * 3000 + 3000 }));
  }
  const t = 90000;
  const f = fleetFrom([rx('A', 90), ...runs, unit({ csid: 4, packets: 3, firstT: 88000, lastT: t })]);
  assert.equal(f.earlierRuns(4).length, 29);
  const html = V.fleetHtml(f, t + 100, { sort: 'attention', sel: '4' });
  assert.equal(count(html, /<tr\b/g), 1);
  assert.match(text(html), /30 runs/);
});

test('deleting a run takes a second click that says what goes', () => {
  const f = fleetFrom([rx('A', 5), unit({ label: '9a', live: false, gen: 0, packets: 3, firstT: 1000, lastT: 3000 }),
    unit({ packets: 2, firstT: 4000, lastT: 5000 })]);
  const runs = f.earlierRuns(9).concat([f.units.get(9)]);
  const first = V.runsHtml(9, runs, { sel: '9', ask: null });
  assert.match(first, /data-drop="9a"/);
  assert.doesNotMatch(first, /data-dropgo/);
  const asked = V.runsHtml(9, runs, { sel: '9', ask: '9a' });
  assert.match(text(asked), /Delete run 9a\? Its 3 packets go from this page/);
  assert.match(asked, /data-dropgo="9a"/);
  assert.match(asked, /data-dropno/);
  assert.match(text(asked), /Join into the next run/);
});

test('the module loads into a page and registers as DGLive', () => {
  // fakepage does not hand its window back, so this only shows it runs there
  assert.doesNotThrow(() => page(['stream.js', 'livecards.js'], {}, {}));
});

test('a held fix: the last fresh fix stays the position and the held one is shown as old with its age', () => {
  const f = fleetFrom([rx('A', 2), unit({ csid: 13, packets: 2, lastT: 600000, fixT: 30000, lastValid: { lat: 42.5, lon: -76.5, gpsAlt: 250 } },
    { lat: 42.25, lon: -76.25, gpsAlt: 240, validity: 0xef })]);
  const u = f.units.get(13);
  const html = V.detailHtml(u, { state: 'OK', t: 630000, run: 1, runs: 1, rx: [], cfg: f.cfg });
  const s = text(html);
  assert.match(html, /<h3>GPS<span class="kicker off"[^>]*>Old<\/span>/);
  assert.equal(count(html, /kicker bad">Not valid/g), 0);
  for (const w of ['Latitude 42.500000 °', 'Longitude -76.500000 °', 'Held in this packet 42.250000, -76.250000', 'Last fresh fix 10m 0s ago']) assert.ok(s.includes(w), w + ' in ' + s);
  assert.match(text(V.detailHtml(u, { state: 'OK', t: 630000, run: 1, runs: 1, rx: [], cfg: f.cfg, replay: true })), /Last fresh fix 9m 30s before this packet/);
  const none = fleetFrom([rx('A', 1), unit({ csid: 14 }, { lat: 42.25, lon: -76.25, validity: 0xef })]).units.get(14);
  assert.match(text(V.detailHtml(none, { state: 'OK', t: 100, run: 1, runs: 1, rx: [], cfg: f.cfg })), /Last fresh fix none heard/);
});

test('a board parked with no fix sends 0, 0 with the GPS flag clear, which is no held position', () => {
  const f = fleetFrom([rx('A', 1), unit({ csid: 15 }, { lat: 0, lon: 0, gpsAlt: 0, validity: 0xef })]);
  const html = V.detailHtml(f.units.get(15), { state: 'OK', t: 100, run: 1, runs: 1, rx: [], cfg: f.cfg });
  assert.doesNotMatch(html, /Held in this packet|Last fresh fix|>Old</);
  assert.match(html, /<h3>GPS<span class="kicker bad">Not valid<\/span>/);
});

// A parked board heard only by its ground packet: the row the app sends (fleet.rs) has no
// latest packet, and the card and the detail read the merged burst instead
test('a parked board heard by its ground packet shows the burst merged, each code as its range', () => {
  const packet = { csid: 21, lat: 42.44335055351257, lon: -76.50187969207764, charge: 50, chargePct: 80.64516129032258,
    sunTop: 3, sunTopMv: [4.5, 6.75], sunBottom: 14, sunBottomMv: [389.239013671875, null], fixAge: 2, fixAgeMin: [2, 4],
    fixAcc: 2, fixAccM: [4, 6], copy: 0, temp: 123, tempC: 21.5 };
  const row = (g) => ({ kind: 'unit', csid: 21, label: '21', live: true, packets: 0, missed: 0, resets: 0, repeats: 0,
    firstT: 0, lastT: 38000, intervalMs: null, bestRssi: -98, bestSnr: 7.5, receptions: [{ rx: 'A', rssi: -98, snr: 7.5, sf: 7 }],
    lastValid: {}, saturatedCount: 0, state: 'OK', issues: [], latest: null,
    ground: { packet: Object.assign({}, packet, g), firstT: 0, lastT: 38000, copies: 3, expected: 8 } });
  const cfg = { lowBatteryPct: 20, weakRssiDbm: -115 };
  const card = (g) => text(V.unitCardHtml(fleetFrom([rx('A', 3), row(g)]).units.get(21), 'OK', 100, 1, { runs: 1, staleMs: 5000, cfg }));
  const s = card({});
  for (const w of ['CSID 21', 'parked', '81 %', '-98.0 dBm', 'SF7', '21.5 °C', 'copies 3 of 8', '42.443351, -76.501880',
    'fix 2 min to 4 min old', '4 m to 6 m', 'Sun 4.5–6.8 / ≥389 mV']) assert.ok(s.includes(w), w + ' in ' + s);

  const none = card({ lat: null, lon: null, chargePct: null, sunTopMv: null, sunBottomMv: null, fixAgeMin: null, tempC: null });
  assert.match(none, /— % .* — .* no position Sun — \/ — mV/);
  assert.doesNotMatch(none, /fix .* old|m to/);

  const u = fleetFrom([rx('A', 3), row({ fixAgeMin: [128, 256], fixAccM: [30, null] })]).units.get(21);
  const d = text(V.detailHtml(u, { state: 'OK', t: 38100, run: 1, runs: 1, rx: [{ name: 'Mast', rssi: -98, snr: 7.5 }], cfg }));
  for (const w of ['Last ground packet', 'Latitude 42.443351 °', 'Longitude -76.501880 °', 'Fix age 2.1 h to 4.3 h', 'Fix accuracy 30 m and over',
    'State of charge 80.6 %', 'Temperature 21.5 °C', 'Sun Top 4.5–6.8 mV', 'Copies heard 3 of 8', 'Spreading factor SF7', 'Mast -98.0 / 7.50']) {
    assert.ok(d.includes(w), w + ' in ' + d);
  }
});
