// paint() of js/screens.js: when a redraw waits for the operator, and that it comes afterwards
const test = require('node:test');
const assert = require('node:assert');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const { makeEl } = require('./mock/fakedom.js');

function shell() {
  const els = {};
  const $ = (id) => (els[id] = els[id] || makeEl('div', id));
  const on = {};
  const document = { activeElement: null, body: { dataset: {} }, querySelector: () => makeEl('div'),
    addEventListener: (type, fn) => { (on[type] = on[type] || []).push(fn); } };
  const sandbox = { document, setTimeout, clearTimeout, setInterval() {}, URLSearchParams, DG: { boardmodel: {}, datamodel: {} },
    DGApp: { hub: { native: false }, showView() {}, ui: { $, esc: String, toast() {}, logUrl: String } } };
  sandbox.window = sandbox;
  vm.createContext(sandbox);
  vm.runInContext(fs.readFileSync(path.join(__dirname, '..', 'web', 'js', 'screens.js'), 'utf8'), sandbox);
  const fire = (type, target) => { for (const fn of on[type] || []) fn({ target }); };
  return { document, fire, paint: sandbox.DGApp.shell.paint, settle: () => new Promise((r) => setTimeout(r, 5)) };
}

test('a sheet held for an open select is drawn once the select has changed and let go of the focus', async () => {
  // with and without a pointerup: a list that opens over the page can take it
  for (const pointerup of [true, false]) {
    const p = shell();
    const select = makeEl('select');
    const sheet = makeEl('div');
    sheet.contains = (x) => x === select;
    p.paint(sheet, 'board A');
    p.fire('pointerdown', select);
    p.document.activeElement = select;
    if (pointerup) p.fire('pointerup', select);
    p.paint(sheet, 'board B');
    await p.settle();
    assert.equal(sheet.innerHTML, 'board A', 'not under an open list');
    p.fire('change', select);
    p.document.activeElement = null;   // the handler's blur
    p.paint(sheet, 'board B');
    assert.equal(sheet.innerHTML, 'board B', 'pointerup ' + pointerup);
  }
});

test('a press on another control still holds the redraw when a text box changes under it', () => {
  const p = shell();
  const button = makeEl('button');
  const sheet = makeEl('div');
  sheet.contains = (x) => x === button;
  p.paint(sheet, 'before');
  p.fire('pointerdown', button);
  p.fire('change', makeEl('input'));   // the box loses the focus to the button
  p.paint(sheet, 'after');
  assert.equal(sheet.innerHTML, 'before');
});
