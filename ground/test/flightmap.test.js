// The flight view's markup and its tile arithmetic. The map itself needs WebGL and is looked at
// in a browser.
const test = require('node:test');
const assert = require('node:assert');
const M = require('../web/js/flightmap.js');

const LAT = 42.457705;
const LON = -76.384733;
const AROUND = { west: LON - 0.006, east: LON + 0.006, north: LAT + 0.0045, south: LAT - 0.0045 };

test('the tiles a save asks for cover the view at every zoom it saves', () => {
  // counts worked out separately in Python for this box: 2 at z14, 4 at z15, 9 at z16
  const z16 = M.tilesFor(AROUND, 'imagery-usgs', 16, 16);
  assert.strictEqual(z16.length, 9);
  assert.ok(z16.some((t) => t.x === 18862 && t.y === 24215), 'the drop site\'s own tile');
  assert.strictEqual(M.tilesFor(AROUND, 'imagery-usgs', 14, 16).length, 2 + 4 + 9);
});

test('a save says its size from the tiles already saved, or from typical sizes and says so', () => {
  const typical = M.saveEstimate(AROUND, null);
  assert.strictEqual(typical.measured, false);
  assert.deepStrictEqual(typical.parts.map((p) => p.layer), ['imagery-usgs', 'terrain'], 'never Esri');
  const im = typical.parts[0];
  assert.strictEqual(im.bytes, im.tiles.length * 22000);
  assert.ok(im.tiles.every((t) => t.z >= 14 && t.z <= 16));
  assert.ok(typical.parts[1].tiles.every((t) => t.z >= 10 && t.z <= 15));
  const stored = { layers: { 'imagery-usgs': { tiles: 10, bytes: 300000 }, terrain: { tiles: 2, bytes: 100000 } } };
  const measured = M.saveEstimate(AROUND, stored);
  assert.strictEqual(measured.measured, true);
  assert.strictEqual(measured.parts[0].bytes, measured.parts[0].tiles.length * 30000);
  assert.strictEqual(M.mb(1234567), '1.2 MB');
});

const CARD = {
  key: '17', name: 'CSID 17', colour: '#2a78d6', why: 'down', td: { t: 1794159592.7 },
  spot: { lat: LAT, lon: LON, n: 61, half: 1.4, all: 4.2, rule: 'median of the 61 fixes in the first 60 s after touchdown' },
  station: { lat: LAT - 0.001, lon: LON, from: 'set on the map' }, lastT: 1794159700, now: 1794159730, battery: 78.5,
  rx: [{ name: 'SF12', rssi: -97.5, snr: 6.25 }, { name: 'LNA SF10', rssi: -110, snr: -2 }],
};

test('a Find card says where to walk, from where, and that touchdown is derived', () => {
  const html = M.findCardHtml(CARD);
  assert.match(html, /CSID 17/);
  assert.match(html, /on the ground/);
  assert.match(html, /derived: IMU still \(under 0\.3 m\/s², 2 deg\/s\) for 20 s/);
  assert.match(html, /42\.457705, -76\.384733/);
  assert.match(html, /half within 1\.4 m, all within 4\.2 m/);
  assert.match(html, /<b>111 m at 0° N<\/b>/, 'the station is 0.001 degrees south');
  assert.match(html, /station set on the map/);
  assert.match(html, /href="geo:42\.457705,-76\.384733"/);
  assert.match(html, /data-copy="42\.457705, -76\.384733"/);
  assert.match(html, /SF12 <b>-98<\/b> dBm, 6\.3 dB<br>LNA SF10 <b>-110<\/b> dBm/);
  assert.match(html, /<b>78\.5<\/b> %/);
  assert.match(html, /30 s ago/);
});

test('a silent board with no fix and no station says so rather than guessing', () => {
  const html = M.findCardHtml(Object.assign({}, CARD, { why: 'silent', td: null, spot: null, station: null, battery: null, rx: [] }));
  assert.match(html, /silent 30 s/);
  assert.match(html, /none found: no 20 s still since it last moved off/);
  assert.match(html, /no GPS fix with its flag set/);
  assert.match(html, /flag clear/);
  assert.doesNotMatch(html, /geo:/);
});

test('the readout gives each value with its flag, its age and how a derived one was made', () => {
  const html = M.readoutHtml({
    when: 'up 228.0 s, 12:19:40.1', source: 'baro',
    height: { v: 58.04, ok: false }, vs: { v: -5.2, dt: 1.05 }, hs: null,
    fix: { lat: LAT, lon: LON, held: true }, o: { tilt: 92, heading: null, ok: true }, gyro: { v: 612, ok: true },
    ages: { height: 0, fix: 0.4, quat: 0.05 },
  });
  assert.match(html, /Barometer height/);
  assert.match(html, /<b>58\.0<\/b> m <span class="note">flag clear<\/span>/);
  assert.match(html, /derived: height difference over 1\.05 s/);
  assert.match(html, /Ground speed<\/span><span class="fv-val">—/);
  assert.match(html, /held fix/);
  assert.match(html, /0\.40 s before/);
  assert.match(html, /Magnetic heading<\/span><span class="fv-val">—/, 'no heading with the board on its edge');
  assert.match(html, /<b>612<\/b> deg\/s/);
  assert.match(M.readoutHtml(null), /No sample at or before this time/);
});

// A run in the history shape stream.js keeps: t s, a field null where its flag was clear
function run(t0, n, o) {
  const F = require('../web/js/flight.js');
  const keys = ['t', 'counter', 'lat', 'lon', 'gpsAlt', 'envAlt', 'ax', 'ay', 'az', 'gx', 'gy', 'gz', 'qi', 'qj', 'qk', 'qr'];
  const h = Object.fromEntries(keys.map((k) => [k, []]));
  for (let i = 0; i < n; i++) {
    const p = Object.assign({ t: t0 + i, counter: i, ax: 0, ay: 0, az: 0.05, gx: 0.5, gy: 0, gz: 0 }, o(i));
    if (p.lat !== undefined && p.gpsAlt === undefined) p.gpsAlt = 250;   // one flag covers all three
    for (const k of keys) h[k].push(p[k] === undefined ? null : p[k]);
  }
  return { samples: F.fromHistory(h), firstT: t0 };
}

test('a board that restarted with no fix is found by the landing before the restart, and the card says so', () => {
  // carried, then lying still with fixes; then a brown-out restart on the ground with no fix
  const landed = run(1000, 120, (i) => Object.assign({ lat: LAT, lon: LON }, i < 30 ? { ax: 1, gx: 20 } : {}));
  const after = run(1500, 10, () => ({}));
  const l = M.landing({ samples: after.samples, firstT: after.firstT, before: [landed] });
  assert.strictEqual(l.td.t, 1030);
  assert.strictEqual(l.spot.lat, LAT);
  assert.deepStrictEqual(l.restart, { t: 1500, fixes: 0 });
  const html = M.findCardHtml(Object.assign({}, CARD, { td: l.td, spot: l.spot, restart: l.restart }));
  assert.match(html, /Restarted<\/dt><dd><b>[0-9:]{8}<\/b> <span class="note">after this, in a new run with no fix since/);
  // the same board with fixes again after the restart: those are newer, and the card says how many
  const moved = run(1500, 90, () => ({ lat: LAT + 0.001, lon: LON }));
  const m = M.landing({ samples: moved.samples, firstT: moved.firstT, before: [landed] });
  assert.strictEqual(m.spot.lat, LAT + 0.001);
  assert.strictEqual(m.td, null, '111 m from where it lay: not where it is any more');
  const near = run(1500, 90, () => ({ lat: LAT + 0.0002, lon: LON }));
  const n = M.landing({ samples: near.samples, firstT: near.firstT, before: [landed] });
  assert.strictEqual(n.td.t, 1030);
  assert.match(n.spot.rule, /up to the last fix, heard after it restarted/);
  assert.strictEqual(m.restart, null, 'the fixes are from the run transmitting now');
  assert.strictEqual(M.landing({ samples: landed.samples, firstT: 1000 }).restart, null);
});

test('a Find card shows a held fix as old, beside the place to walk to', () => {
  const html = M.findCardHtml(Object.assign({}, CARD, { fixT: 1794159130, held: { lat: LAT + 0.001, lon: LON } }));
  assert.match(html, /Held fix/);
  assert.match(html, /42\.458705, -76\.384733/);
  assert.match(html, /GPS flag clear; last fresh fix 10 min ago/);
  assert.match(html, /href="geo:42\.457705,-76\.384733"/, 'the place to walk to is still the fresh fixes');
  assert.match(M.findCardHtml(Object.assign({}, CARD, { fixT: null, held: { lat: LAT, lon: LON } })), /not heard in this run/);
  assert.doesNotMatch(M.findCardHtml(Object.assign({}, CARD, { fixT: 1794159130, held: null })), /Held fix/);
});

test('a rest at the pad is no landing once the board has flown off, by its fixes or its altitude', () => {
  // carried 5 s, still 40 s at the pad, then up at 5 m/s going east and heard no more
  const flown = (o) => run(1000, 245, (i) => (i < 5 ? { lat: LAT, lon: LON, envAlt: 233, ax: 1, gx: 20 }
    : i < 45 ? { lat: LAT, lon: LON, envAlt: 233 }
      : Object.assign({ ax: 3, gx: 90 }, o(i - 45))));
  const far = flown((s) => ({ lat: LAT, lon: LON + s * 0.00003, envAlt: 233 }));
  const l = M.landing({ samples: far.samples, firstT: 1000, before: [] });
  assert.strictEqual(l.td, null);
  assert.ok(l.spot.lon > LON + 0.004, 'its last minute of fixes, not the pad');
  const noFix = flown((s) => ({ envAlt: 233 + 5 * s }));
  assert.strictEqual(M.landing({ samples: noFix.samples, firstT: 1000, before: [] }).td, null);
  // the take-off heard only in the run after a restart
  const pad = { samples: far.samples.slice(0, 45), firstT: 1000 };
  assert.strictEqual(M.landing({ samples: far.samples.slice(45), firstT: 1045, before: [pad] }).td, null);
  // the flight not heard at all, only the board lying still 330 m off
  const atPad = run(1000, 45, (i) => Object.assign({ lat: LAT, lon: LON }, i < 5 ? { ax: 1, gx: 20 } : {}));
  const later = run(1200, 90, (i) => ({ counter: 200 + i, lat: LAT, lon: LON + 0.004 }));
  assert.strictEqual(M.landing({ samples: atPad.samples.concat(later.samples), firstT: 1000, before: [] }).spot.lon, LON + 0.004);
  // picked up at the end of that
  const picked = run(1200, 95, (i) => Object.assign({ counter: 200 + i, lat: LAT, lon: LON + 0.004 }, i < 90 ? {} : { ax: 1, gx: 20 }));
  assert.strictEqual(M.landing({ samples: atPad.samples.concat(picked.samples), firstT: 1000, before: [] }).spot.lon, LON + 0.004);
  // heard all along and never moving, its first fixes 66 m off: that is still the landing
  const poor = run(1000, 245, (i) => (i < 5 ? { lat: LAT, lon: LON, ax: 1, gx: 20 } : { lat: LAT + (i < 30 ? 0.0006 : 0), lon: LON }));
  assert.strictEqual(M.landing({ samples: poor.samples, firstT: 1000, before: [] }).td.t, 1005);
  // knocked about by the wind where it lies: still the landing
  const knocked = flown(() => ({ lat: LAT + 0.0001, lon: LON, envAlt: 235 }));
  assert.strictEqual(M.landing({ samples: knocked.samples, firstT: 1000, before: [] }).td.t, 1005);
});

test('the position in a parked board\'s ground packets is a held fix, not where it lies now', () => {
  // no altitude: only a ground packet's point has a position without one
  const ground = run(5000, 3, () => ({ counter: null, lat: LAT + 0.001, lon: LON, gpsAlt: null }));
  assert.strictEqual(ground.samples[0].held, true);
  const alone = M.landing({ samples: ground.samples, firstT: ground.firstT, before: [] });
  assert.strictEqual(alone.spot, null);
  const html = M.findCardHtml(Object.assign({}, CARD, { spot: null, held: { lat: LAT + 0.001, lon: LON, age: '10 h' } }));
  assert.match(html, /data-copy="42\.458705, -76\.384733"/, 'the held fix is what there is to walk to');
  assert.doesNotMatch(html, /Station here/);
  const landed = run(1000, 120, (i) => Object.assign({ lat: LAT, lon: LON }, i < 30 ? { ax: 1, gx: 20 } : {}));
  const l = M.landing({ samples: landed.samples.concat(ground.samples), firstT: 1000, before: [] });
  assert.strictEqual(l.spot.lat, LAT);
});

test('a parked board\'s held fix is the one to walk to when it is far from the ones heard', () => {
  const falling = run(1000, 40, () => ({ lat: LAT, lon: LON, ax: 1, gx: 20 }));
  const held = { lat: LAT + 0.001, lon: LON, age: '2 min to 4 min' };
  const l = M.landing({ samples: falling.samples, firstT: 1000, before: [], card: { held } });
  assert.strictEqual(l.spot.lat, LAT + 0.001);
  const html = M.findCardHtml(Object.assign({}, CARD, { spot: l.spot, held }));
  assert.match(html, /the fix it holds, over 50 m from the ones heard before<\/span>/);
  assert.doesNotMatch(html, /Station here/, 'that sets the last fresh fix');
  assert.match(html, /data-copy="42\.458705, -76\.384733"/);
  const near = { lat: LAT + 0.0002, lon: LON };
  assert.strictEqual(M.landing({ samples: falling.samples, firstT: 1000, before: [], card: { held: near } }).spot.lat, LAT, 'the median of many');
});

test('a position from before a restart is kept when the touchdown is in the later run', () => {
  const falling = run(1000, 40, () => ({ lat: LAT, lon: LON, ax: 1, gx: 20 }));
  const landed = run(1500, 60, (i) => (i < 20 ? { ax: 1, gx: 20 } : {}));
  const l = M.landing({ samples: landed.samples, firstT: landed.firstT, before: [falling] });
  assert.strictEqual(l.td.t, 1520);
  assert.strictEqual(l.spot.lat, LAT);
  assert.match(l.spot.rule, /up to the last fix, none after touchdown/);
  assert.deepStrictEqual(l.restart, { t: 1500, fixes: 0 });
  const html = M.findCardHtml(Object.assign({}, CARD, { td: l.td, spot: l.spot, restart: l.restart }));
  assert.match(html, /with no fix since; the fixes above are from before it/);
});

test('a held fix off a ground packet says so, with the age the packet gave it', () => {
  const html = M.findCardHtml(Object.assign({}, CARD, { fixT: 1794159130, held: { lat: LAT + 0.001, lon: LON, age: '2 min to 4 min' } }));
  assert.match(html, /42\.458705, -76\.384733<\/b> <span class="note">in the last ground packet; the fix was 2 min to 4 min old when sent/);
  assert.doesNotMatch(html, /GPS flag clear/);
});

test('a ground packet with no charge says the gauge gave no reading, since it has no flag to be clear', () => {
  const cell = (o) => M.findCardHtml(Object.assign({}, CARD, o)).match(/<dt>Cell<\/dt><dd>(.*?)<\/dd>/)[1];
  assert.equal(cell({ battery: null, parked: true }), '<span class="note">no reading from the gauge</span>');
  assert.equal(cell({ battery: null, parked: false }), '<span class="note">flag clear</span>');
  assert.equal(cell({ battery: 80.6, parked: true }), '<b>80.6</b> %');
});
