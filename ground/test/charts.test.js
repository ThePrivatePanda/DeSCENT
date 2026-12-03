// Where js/charts.js draws a history line red. Only the arrays handed to uPlot: nothing is drawn.
const test = require('node:test');
const assert = require('node:assert');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');

const sandbox = {};
sandbox.self = sandbox;
vm.runInNewContext(fs.readFileSync(path.join(__dirname, '..', 'web', 'js', 'charts.js'), 'utf8'), sandbox);
const PANEL = { series: [{ key: 'battery', label: 'State of charge' }] };

// [t in s, counter] per packet, as stream.js keeps a run's history
function unit(points, intervalMs) {
  return { intervalMs, history: { t: points.map((p) => p[0]), counter: points.map((p) => p[1]), battery: points.map(() => 78) } };
}
// [from, to] in s of each red segment; the line itself is every packet, joined
function red(u) {
  const { data: [x, y], missed } = sandbox.DG.Charts.prototype.panelData.call({}, PANEL, u, -Infinity);
  assert.deepStrictEqual(Array.from(x), u.history.t);
  assert.ok(y.every((v) => v === 78));
  return Array.from(missed, (i) => [x[i - 1], x[i]]);
}
// n packets from t on, every s seconds, counter from c
const every = (n, t, s, c) => Array.from({ length: n }, (_, i) => [t + i * s, c + i]);

test('a board that slows from 1 s to 300 s is joined from its first slow packet', () => {
  const points = every(30, 0, 1, 0).concat(every(3, 329, 300, 30));
  for (let n = 31; n <= points.length; n++) assert.deepStrictEqual(red(unit(points.slice(0, n), 1000)), [], n + ' packets');
});

test('a pulled log whose counter is not one per record is joined from its third slow record', () => {
  const points = every(30, 0, 1, 0).map(([t]) => [t, 7]).concat(every(4, 89, 60, 0).map(([t], i) => [t, 9 + 5 * i]));
  // without the counter, the newest slow gaps look like an outage until another slow one follows
  assert.deepStrictEqual(red(unit(points.slice(0, 31), 1000)), [[29, 89]]);
  assert.deepStrictEqual(red(unit(points.slice(0, 32), 1000)), [[89, 149]]);
  assert.deepStrictEqual(red(unit(points.slice(0, 33), 1000)), []);
  assert.deepStrictEqual(red(unit(points, 1000)), []);
});

test('packets missing turn the line red, before and after a slow-down', () => {
  const points = every(10, 0, 1, 0).concat(every(10, 40, 1, 40), every(5, 109, 60, 50), every(3, 949, 60, 64));
  assert.deepStrictEqual(red(unit(points, 60000)), [[9, 40], [349, 949]]);
  // the newest packet after an outage is red while nothing follows it
  assert.deepStrictEqual(red(unit(every(10, 0, 1, 0).concat([[40, 40]]), 1000)), [[9, 40]]);
});
