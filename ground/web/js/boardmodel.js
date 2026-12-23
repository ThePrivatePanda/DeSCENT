// What the ChipSats screen and the bar say about boards, in words: the list, the steps of
// a running job, the radio table and which flight image a board may be given.
// No page in here, so it can be tested.
(function (root, factory) {
  const mod = factory();
  if (typeof module === 'object' && module.exports) module.exports = mod;
  else (root.DG = root.DG || {}).boardmodel = mod;
})(typeof self !== 'undefined' ? self : this, function () {
  'use strict';

  const MODULE = { le: 'LE', hp: 'HP' };
  const CSID_UNSET = 255;   // what a board is built with before anyone gives it an id

  function uidWords(uid) {
    return String(uid || '').replace(/(.{4})(?=.)/g, '$1 ');
  }

  // A board's id is 24 hex digits. The files the app saves carry only its last eight, so
  // one id matches another when the shorter is the end of the longer.
  function sameBoard(a, b) {
    const x = String(a || '').toLowerCase();
    const y = String(b || '').toLowerCase();
    if (x.length < 8 || y.length < 8) return false;
    return x.length >= y.length ? x.endsWith(y) : y.endsWith(x);
  }

  function chipName(chip) {
    return chip.name || 'Unnamed board …' + String(chip.uid || '').slice(-4);
  }

  // What was read is only known to be under the clip while its probe stays plugged in.
  function stillOnProbe(read, probes) {
    return !!(read && read.probe && (probes || []).some((p) => p.serial === read.probe.serial));
  }

  // The app cannot see a board being swapped under a probe that stays plugged in, so what
  // was read is dropped as soon as the probes plugged in change in any way: one appears,
  // one goes, one is replaced.
  function probesChanged(before, after) {
    const key = (list) => (list || []).map((p) => p.serial).sort().join('|');
    return key(before) !== key(after);
  }

  // Which probe a read goes to. picked is the serial of the probe whose row is selected.
  // why is what to say when there is none to read.
  function probeToRead(probes, picked) {
    const all = probes || [];
    if (!all.length) return { serial: null, why: 'No probe found' };
    const open = all.filter((p) => p.access !== false);
    if (!open.length) return { serial: null, why: 'No permission to open the probe' };
    if (open.length === 1) return { serial: open[0].serial, why: '' };
    const mine = open.find((p) => p.serial === picked);
    if (mine) return { serial: mine.serial, why: '' };
    return { serial: null, why: (open.length === 2 ? 'Two' : open.length) + ' probes are plugged in. Pick one in the list.' };
  }

  // Which probe is read without the button being pressed: one that has been plugged in
  // since the last look. handled is the probes already read, or tried, while they have
  // stayed plugged in; one that has gone is dropped, so it is new again when it comes
  // back. Several new at once are left for the operator to pick between.
  function probeToAutoRead(probes, handled) {
    const all = probes || [];
    const kept = (handled || []).filter((serial) => all.some((p) => p.serial === serial));
    const fresh = all.filter((p) => !kept.includes(p.serial) && p.access !== false);
    if (fresh.length === 1) return { serial: fresh[0].serial, handled: kept };
    return { serial: null, handled: kept.concat(fresh.map((p) => p.serial)) };
  }

  // Whether what answered under the clip calls for a read. peeked is the id it gave, or
  // null when nothing answered, which says nothing. shown is the id the sheet has for that
  // probe. tried is the id the last read nobody asked for was started on, so a board that
  // answers and then fails its read is not read again and again.
  function swapSeen(peeked, shown, tried) {
    return !!peeked && peeked !== shown && peeked !== tried;
  }

  // The button at the head of the list. It reads the board when there is a probe to read
  // it through, and otherwise only looks for one.
  function readButton(probes, busy) {
    return (probes || []).length
      ? { label: 'Read the board', title: 'Reads the board on the ST-Link. Can reset the board.', disabled: !!busy }
      : { label: 'Look for a probe', title: 'Looks for an ST-Link on USB', disabled: !!busy };
  }

  // What a read answers with. chips is the remembered boards from before the read, so a
  // board met for the first time is said to be new.
  function readToast(uid, chips) {
    const known = (chips || []).find((c) => c.uid === uid);
    return (known ? chipName(known) : 'New board …' + String(uid).slice(-4)) + ' on the ST-Link';
  }

  // An image chosen to be written, or a refusal, belongs to the board it was chosen on.
  // It goes when a different board is read. One chosen before any board was read waits.
  function dropChoice(chosenOn, readBefore, readNow) {
    return (!!chosenOn && chosenOn !== readNow) || (!!readBefore && readBefore !== readNow);
  }

  // What a board is running, in words. fw is what a read found, {kind, current, module,
  // id}, or what was remembered of it, {kind, module}. remembered is the module the
  // operator set for the board. Only the dump firmware and the flight images this app
  // carries can be told; anything else is said to be not recognised, which is not the
  // same as flight software and not the same as fine.
  // fw.built e.g. "flight LE built here 14:02 from abc1234"
  function firmwareWords(fw, remembered) {
    const none = { kind: '', head: '', value: '', note: '', mismatch: '', bad: false, built: '' };
    if (!fw || !fw.kind) return none;
    const built = fw.built && fw.built.words ? String(fw.built.words) : '';
    const cap = (t) => t.charAt(0).toUpperCase() + t.slice(1);
    if (fw.kind === 'dump') {
      // A build that does not say which dump it found is taken to mean its own. The id goes in the
      // same way the flight case carries one, so two dump images can be told apart on sight.
      const id = fw.id ? ' ' + String(fw.id).slice(0, 8) : '';
      const which = fw.current === false ? 'Earlier dump firmware' + id : 'Dump firmware' + id;
      return Object.assign({}, none, {
        kind: 'dump',
        head: 'running ' + which.charAt(0).toLowerCase() + which.slice(1) + ', not flight software',
        value: which,
        built,
        note: 'Not flight software. This board transmits nothing until flight software is on it.',
        bad: true,
      });
    }
    if (fw.kind === 'bench') {
      const forModule = MODULE[fw.module] || '';
      return Object.assign({}, none, {
        kind: 'bench',
        head: 'running the sensor bench, not flight software',
        value: 'Sensor bench' + (forModule ? ' for the ' + forModule + ' module' : ''),
        note: 'Not flight software. It tests the sensors and sends as board 254. Write flight software before it flies.',
        bad: true,
        built,
      });
    }
    if (fw.kind === 'flight') {
      const forModule = MODULE[fw.module] || '';
      return Object.assign({}, none, {
        kind: 'flight',
        value: built ? cap(built) : (fw.downlink === 'lrfhss' ? 'LR-FHSS flight software' : 'Flight software') + (fw.id ? ' ' + String(fw.id).slice(0, 8) : '') + (forModule ? ' for the ' + forModule + ' module' : ''),
        mismatch: forModule && MODULE[remembered] && remembered !== fw.module
          ? 'This image is for the ' + forModule + ' module and the board is marked ' + MODULE[remembered] + '.' : '',
        built,
      });
    }
    return Object.assign({}, none, {
      kind: 'unknown', value: 'Not recognised', note: 'Not the dump firmware and not a flight image this app carries or this computer built.',
    });
  }

  // Remembered boards in name order, so the list does not shuffle when one is read, then
  // any probe whose board has not been read yet. fw is what is known of a board's
  // firmware: the read itself while it is on the probe, else the kind and module the app
  // remembered.
  function chipList(chips, probes, read) {
    const rows = (chips || []).map((c) => {
      const on = !!read && read.uid === c.uid;
      const kept = c.firmware ? Object.assign({ kind: c.firmware }, c.firmwareModule ? { module: c.firmwareModule } : {}) : null;
      const fw = on && read.firmware ? read.firmware : kept;
      return {
        id: c.uid, uid: c.uid, name: c.name || '', module: c.module || null,
        firmware: fw ? fw.kind : null, fw,
        lastSeen: c.lastSeen || 0, onProbe: on, probe: on ? read.probe : null, unread: false,
      };
    });
    if (read && read.uid && !rows.some((r) => r.uid === read.uid)) {
      rows.push({
        id: read.uid, uid: read.uid, name: '', module: null,
        firmware: read.firmware ? read.firmware.kind : null, fw: read.firmware || null,
        lastSeen: 0, onProbe: true, probe: read.probe || null, unread: false,
      });
    }
    rows.sort((a, b) => chipName(a).localeCompare(chipName(b), 'en', { numeric: true }));
    for (const p of probes || []) {
      if (read && read.probe && read.probe.serial === p.serial) continue;
      rows.push({
        id: 'probe:' + p.serial, uid: null, name: '', module: null, firmware: null, fw: null, lastSeen: 0,
        onProbe: false, probe: p, unread: true,
      });
    }
    return rows;
  }

  // The app reports a job as the notes it has said so far. Every one but the last is
  // finished; the last is what it is doing, or what it was doing when it failed.
  function stepList(steps, running, error) {
    const said = [];
    for (const s of steps || []) if (said[said.length - 1] !== s) said.push(s);
    return said.map((text, i) => ({
      text,
      state: i < said.length - 1 ? 'done' : running ? 'now' : error ? 'failed' : 'done',
    }));
  }

  // radio is what /api/radio serves, written by the flight software build. The page
  // holds no list of its own, so it cannot offer a power the firmware would refuse.
  function powerOptions(radio, module) {
    const m = radio && module ? radio[module] : null;
    return m && Array.isArray(m.dbm) ? m.dbm.map((d) => d.dbm) : [];
  }

  function sfOptions(radio) {
    const r = radio && radio.spreadingFactor;
    if (!r || !Number.isFinite(r.min) || !Number.isFinite(r.max)) return [];
    const out = [];
    for (let n = r.min; n <= r.max; n++) out.push(n);
    return out;
  }

  const dbmWords = (n) => (n < 0 ? '−' + Math.abs(n) : '+' + n) + ' dBm';

  // How flight software gets onto a board from this screen. It follows from what the app
  // has beside it and is not a choice: with a flight software tree the image is built for
  // the board, and without one, as with a downloaded release, the image the app carries
  // for the board's module has the settings written into its block. health is
  // /api/health; a build of the app from before it said which is taken to have a tree,
  // since building was all it did. stop is why nothing can be flashed this way.
  function flashWay(health, module) {
    if (!health || health.fswTree !== false) {
      return { way: 'build', verb: 'Build and flash', column: 'Build with', stop: '',
        says: 'A flight software tree is here, so this builds the exact image.' };
    }
    const carried = { way: 'carried', verb: 'Patch and flash', column: 'Flash with', stop: '',
      says: 'No flight software tree, so this patches the image this app carries.' };
    if (!module) return carried;
    const images = Array.isArray(health.flightImages) ? health.flightImages : [];
    if (images.some((i) => i.module === module && i.downlink !== 'lrfhss')) return carried;
    const none = 'No flight software tree, and this build carries no flight image for the ' + MODULE[module] + ' module. Flash a file instead.';
    return Object.assign(carried, { says: none, stop: none });
  }

  // The LR-FHSS values the app and the firmware take, and the same sums as the app's (fhss.rs): the
  // bits a 55-byte packet's data becomes, and by bandwidth code the kHz and the carriers in it
  const CODED_BITS = { '5/6': 555, '2/3': 693, '1/2': 924, '1/3': 1386 };
  const CARRIERS = [80, 176, 280, 376, 688, 792, 1480, 1584, 3120, 3224];
  const KHZ = [39.1, 85.9, 136.7, 183.6, 335.9, 386.7, 722.7, 773.4, 1523.4, 1574.2];
  const STEP_HZ = 488.28125;
  const PRESET_NAME_MAX = 40;
  // what the firmware wants in a period beside the packet
  const SLOT_MARGIN_MS = 100;

  // What comes out of the values: positions to hop over, the highest fixed hop ID, the time on air
  // (rounded down as the firmware has it), the least period, and the carriers in MHz that keep every
  // hop in the US band. x is a draft, a preset or a board's block
  function fhssFacts(x) {
    const cell = String(x.grid) === '3.9' ? 8 : 52;
    const positions = Math.floor(CARRIERS[x.bw] / cell);
    const coded = CODED_BITS[x.cr];
    const airMs = Math.floor((Number(x.headers) * 114 + coded + 2 * Math.ceil(coded / 48)) * 256 / 125);
    const offset = Number(x.devoff) ? cell / 2 : 0;
    const inBy = Math.ceil(((positions - 1) * cell / 2 + offset + 1.5) * STEP_HZ / 1e5);
    return { positions, hopMax: positions <= 62 ? 383 : 511, airMs, leastMs: airMs + SLOT_MARGIN_MS, offsetKhz: cell / 2 * STEP_HZ / 1000,
      mhz: [(9020 + inBy) / 10, (9280 - inBy) / 10] };
  }
  // What 0 means for the boards and the period: the firmware's own
  const SLOT_BOARDS = 100;
  const SLOT_MS = 8000;
  const isFhss = (x) => !!x && x.downlink === 'lrfhss';

  // Why LR-FHSS cannot be written from here, '' when it can. fsw is /api/fsw
  function fhssMissing(health, fsw, module) {
    if (!health || health.fswTree !== false) {
      if (!fsw) return 'The app has not said yet whether its flight software tree has LR-FHSS.';
      return fsw.lrfhss ? '' : 'The flight software tree here is from before LR-FHSS.';
    }
    const images = (health.flightImages || []).filter(isFhss);
    if (!images.length) return 'This build of the app carries no LR-FHSS image.';
    return !module || images.some((i) => i.module === module) ? '' : 'This build of the app carries no LR-FHSS image for the ' + MODULE[module] + ' module.';
  }

  // The slots a draft asks for. Blank is 0, the firmware's own, as with the parked values
  function draftSlots(d) {
    const blank = (v) => v === undefined || String(v).trim() === '';
    return { boards: blank(d.slotn) ? 0 : typed(d.slotn), ms: blank(d.slott) ? 0 : toMs(d.slott) };
  }

  function fhssStop(d) {
    if (!CODED_BITS[d.cr]) return 'Pick an LR-FHSS preset first.';
    const f = fhssFacts(d);
    if (String(d.grid) !== '3.9' && Number(d.bw) < 6) return 'The 25.4 kHz grid needs a bandwidth of ' + KHZ[6] + ' kHz or more.';
    if (d.hop !== 'rotate') {
      for (const id of [typed(d.hopeven), typed(d.hopodd)]) {
        if (!Number.isInteger(id) || id < 0 || id > f.hopMax) return 'A fixed hop ID has to be 0 to ' + f.hopMax + ' with ' + f.positions + ' positions, for even and for odd board ids.';
      }
    }
    const { boards, ms } = draftSlots(d);
    if (!Number.isInteger(boards) || boards < 0 || boards > 255) return 'The boards per period have to be 1 to 255, a whole number, or 0 for the firmware\'s ' + SLOT_BOARDS + '.';
    if (Number.isNaN(ms) || (ms !== 0 && (ms < f.leastMs || ms > 65535))) {
      return 'The period has to be ' + f.leastMs / 1000 + ' to 65.535 s, or 0 for the firmware\'s ' + SLOT_MS / 1000 + ' s: a packet is ' + f.airMs / 1000 + ' s on air and needs 0.1 s to spare.';
    }
    return '';
  }

  // One board's values, from its block, from a preset or from a draft. The last two hold a hop ID for
  // even board ids and one for odd, and a board gets its own
  function fhssValues(x, csid) {
    const slots = x.slotBoards === undefined ? draftSlots(x) : { boards: Number(x.slotBoards), ms: Number(x.slotMs) };
    let hop = x.hop;
    if (x.hopEven !== undefined) hop = x.hopEven === null ? 'rotate' : Number(csid) % 2 ? x.hopOdd : x.hopEven;
    else if (hop === 'fixed') hop = typed(Number(csid) % 2 ? x.hopodd : x.hopeven);
    return { cr: x.cr, headers: Number(x.headers), grid: String(x.grid), bw: Number(x.bw), hop, devoff: Number(x.devoff),
      slotn: slots.boards || (slots.boards === 0 ? SLOT_BOARDS : NaN), slott: slots.ms || (slots.ms === 0 ? SLOT_MS : NaN) };
  }

  const orDash = (v) => (Number.isNaN(v) ? '—' : String(v));
  const FHSS_ROWS = [
    ['cr', 'Coding rate', (v) => v],
    ['headers', 'Headers', orDash],
    ['grid', 'Grid', (v) => v + ' kHz'],
    ['bw', 'Bandwidth', (v) => KHZ[v] + ' kHz'],
    ['hop', 'Hop ID', (v) => (v === 'rotate' ? 'new every packet' : orDash(v))],
    ['devoff', 'Device offset', (v) => (v ? 'on' : 'off')],
    ['slotn', 'Boards per period', orDash],
    ['slott', 'Period', (v) => (Number.isNaN(v) ? '—' : intervalWords(v))],
  ];
  // The rows of what a write changes on a board already sending LR-FHSS: {key, label, was, now, changed}
  function fhssRows(s, d) {
    const was = fhssValues(s, s.csid);
    const now = fhssValues(d, d.csid);
    return FHSS_ROWS.map(([key, label, say]) => ({ key, label, was: say(was[key]), now: say(now[key]), changed: was[key] !== now[key] }));
  }

  function fhssWords(v) {
    return 'LR-FHSS ' + v.cr + ', ' + v.headers + (v.headers === 1 ? ' header' : ' headers') + ', ' + v.grid + ' kHz grid over ' + KHZ[v.bw] + ' kHz, ' +
      (v.hop === 'rotate' ? 'a new hop ID every packet' : 'hop ID ' + orDash(v.hop)) + ', device offset ' + (v.devoff ? 'on' : 'off') + ', ' +
      orDash(v.slotn) + ' boards per ' + (Number.isNaN(v.slott) ? '—' : intervalWords(v.slott));
  }
  // What a board sends, off its block and as a draft has it
  const boardDownlink = (s) => (isFhss(s) ? fhssWords(fhssValues(s, s.csid)) : 'SF' + s.sf);
  function draftDownlink(d) {
    return isFhss(d) ? fhssWords(fhssValues(d, d.csid)) : 'SF' + (String(d.sf).trim() === '' ? '—' : d.sf);
  }

  // The preset a board's block holds the values of, -1 for none
  function presetOn(presets, s) {
    const on = JSON.stringify(fhssValues(s, s.csid));
    return presets.findIndex((p) => JSON.stringify(fhssValues(p, s.csid)) === on);
  }

  const secs = (ms) => String(Number((ms / 1000).toFixed(3)));
  // The draft's boxes from preset n
  function presetBoxes(presets, n) {
    const p = presets[n];
    const fixed = p.hopEven !== null;
    return { preset: n, cr: p.cr, headers: p.headers, grid: p.grid, bw: p.bw, hop: fixed ? 'fixed' : 'rotate', hopeven: fixed ? String(p.hopEven) : '',
      hopodd: fixed ? String(p.hopOdd) : '', devoff: p.devoff, slotn: String(p.slotBoards || SLOT_BOARDS), slott: secs(p.slotMs || SLOT_MS) };
  }
  // And from a board's block, which has one hop ID: the other half's is the preset's where these values
  // can have it. picked is the preset to stay on when the block has neither's values
  function blockBoxes(presets, s, picked) {
    const n = presetOn(presets, s);
    if (n >= 0) return presetBoxes(presets, n);
    const fixed = s.hop !== 'rotate';
    const preset = presets[picked] ? picked : 0;
    const p = presets[preset];
    const odd = Number(s.csid) % 2;
    const others = p && (odd ? p.hopEven : p.hopOdd);
    const other = p && others !== null && others <= fhssFacts(s).hopMax ? others : s.hop;
    return { preset, cr: s.cr, headers: s.headers, grid: s.grid, bw: s.bw, hop: fixed ? 'fixed' : 'rotate',
      hopeven: fixed ? String(odd ? other : s.hop) : '', hopodd: fixed ? String(odd ? s.hop : other) : '',
      devoff: s.devoff, slotn: s.slotBoards ? String(s.slotBoards) : '', slott: s.slotMs ? secs(s.slotMs) : '' };
  }

  // The draft's values as a preset, and a preset as its line in the app's file
  function presetOf(d, name) {
    const v = fhssValues(d, d.csid);
    const fixed = d.hop !== 'rotate';
    return { name, cr: v.cr, headers: v.headers, grid: v.grid, bw: v.bw, devoff: v.devoff, slotBoards: v.slotn, slotMs: v.slott,
      hopEven: fixed ? typed(d.hopeven) : null, hopOdd: fixed ? typed(d.hopodd) : null };
  }
  const presetLine = (p) => ['preset', p.cr, p.headers, p.grid, p.bw, p.hopEven === null ? 'rotate' : p.hopEven + '/' + p.hopOdd, p.devoff,
    p.slotBoards || SLOT_BOARDS, p.slotMs || SLOT_MS, p.name].join(' ');
  const offPreset = (d, p) => presetLine(presetOf(d, p.name)) !== presetLine(p);
  // Why a preset cannot have this name, '' when it can
  function presetNameStop(presets, n, name) {
    const clean = String(name).trim();
    if (!clean || [...clean].length > PRESET_NAME_MAX) return 'A preset\'s name has to be 1 to ' + PRESET_NAME_MAX + ' characters.';
    return presets.some((p, i) => i !== n && p.name === clean) ? 'The other preset is called that.' : '';
  }

  function intervalWords(ms) {
    if (!Number.isFinite(ms)) return '—';
    return ms === 0 ? 'back to back' : String(Number((ms / 1000).toFixed(2))) + ' s';
  }

  // The block's layouts this page writes, for LoRa and for LR-FHSS. The app refuses a page asking for
  // any other.
  const LAYOUT = 4;
  const FHSS_LAYOUT = 6;
  const PHASES = [
    { key: 'ground', label: 'Ground' },
    { key: 'air', label: 'Air' },
  ];
  // The page shows the ground's two slots as one ground rate, written to both (the user, 2026-11-16:
  // no more logs than transmissions). The air keeps a log and a transmit column
  const GROUND = 0;
  const BANDS = 5;
  // The thresholds the firmware is compiled with. Written only behind a battery switch that is
  // off, where the firmware never reads them; a switch that is on needs every box typed.
  const INERT_PERCENT = [75, 50, 35, 20];
  const FIXED = 'fixed';   // the row of a table that is no band: Always, or Gauge unread
  // A block from before the phases (layout 1) has one gap, used from switch-on to the end.
  const NO_PHASES = 'no phases in this firmware';

  // 0 means every IMU reading (20 Hz), on the ground as in the air
  function logZero() { return 'every reading'; }
  function logWords(ms) {
    return Number(ms) === 0 ? logZero() : 'every ' + intervalWords(ms);
  }

  // One rate as the page says it: "every 60 s", or what it follows on the battery and what it
  // falls back to. zero is what a gap of 0 means for this rate, back to back unless told.
  function rateWords(r, zero) {
    if (!r) return NO_PHASES;
    const gap = (ms) => (Number(ms) === 0 ? zero || 'back to back' : intervalWords(ms));
    if (!r.follow) return Number(r.fixedMs) === 0 ? gap(0) : 'every ' + intervalWords(r.fixedMs);
    const p = r.percent, ms = r.intervalMs;
    const parts = [gap(ms[0]) + ' above ' + p[0] + ' %'];
    for (let i = 1; i < p.length; i++) parts.push(gap(ms[i]) + ' to ' + p[i] + ' %');
    parts.push('then ' + gap(ms[ms.length - 1]));
    return 'by battery: ' + parts.join(', ') + ' (' + gap(r.fixedMs) + ' when the gauge cannot be read)';
  }

  // A row of the table as it reads: Above 75 %, To 50 %, To 35 %, To 20 %, Below 20 %.
  function bandLabel(percent, k) {
    return k === 0 ? 'Above ' + percent[0] + ' %'
      : k === BANDS - 1 ? 'Below ' + percent[BANDS - 2] + ' %'
        : 'To ' + percent[k] + ' %';
  }

  // What one cell holds: the gap the rate gives in that row.
  const gapIn = (r, k) => (k === FIXED || !r.follow ? r.fixedMs : r.intervalMs[k]);
  const secsOr = (ms, zero) => (Number(ms) === 0 ? zero : intervalWords(ms));
  // An LR-FHSS board sends only at its slot, so its gap of 0 is not back to back. x is a block or a draft
  const sendZero = (x) => (isFhss(x) ? 'every slot' : 'back to back');
  const zeroOf = (column, x) => (column === 'log' ? logZero() : column === 'ground' ? sendZero(x) + ', every reading' : sendZero(x));
  const typed = (v) => (/^\s*-?\d+(\.\d+)?\s*$/.test(String(v)) ? Number(v) : NaN);
  const toMs = (v) => Math.round(typed(v) * 1000);

  // The draft's rate for a phase's column. p<n>s and p<n>ms<k> are the transmit boxes, p<n>l and
  // p<n>lms<k> the log ones, in seconds; the ground's log is its transmit boxes, the ground rate. The
  // switch and the thresholds are the phase's, one set for both columns. A box that is empty or half
  // typed is NaN, never 0.
  function draftRate(d, n, column) {
    const log = column === 'log' && n !== GROUND;
    return {
      fixedMs: toMs(d['p' + n + (log ? 'l' : 's')]), follow: !!d['p' + n + 'f'],
      percent: [0, 1, 2, 3].map((k) => typed(d['p' + n + 'soc' + k])),
      intervalMs: [0, 1, 2, 3, 4].map((k) => toMs(d['p' + n + (log ? 'lms' : 'ms') + k])),
    };
  }

  // What 0 means for the two parked values: the firmware's compiled defaults (config.h
  // kParkedWakeMsDefault, kParkedFixEveryDefault). Only ever shown; the page writes the 0.
  const PARK_DEFAULT_MS = 600000;
  const PARK_DEFAULT_WAKES = 6;

  // The parked wake interval in ms and the wakes per GPS search the draft asks for. Unlike the
  // rates these have a default (the user, 2026-11-30): a blank box is 0, the firmware's own.
  // Half typed is NaN.
  function draftPark(d) {
    const blank = (v) => v === undefined || String(v).trim() === '';
    return { ms: blank(d.park) ? 0 : toMs(d.park), wakes: blank(d.parkn) ? 0 : typed(d.parkn) };
  }

  // The ranges the firmware's usable() takes (Settings.h). A block outside them is refused whole
  // and the board runs what it was built with, so they are held here as well as in the app.
  function parkStop(d) {
    const { ms, wakes } = draftPark(d);
    if (Number.isNaN(ms) || (ms !== 0 && (ms < 5000 || ms > 3600000))) {
      return 'The parked wake interval has to be 5 to 3600 s, or 0 for the firmware\'s ' + intervalWords(PARK_DEFAULT_MS) + '.';
    }
    if (!Number.isInteger(wakes) || wakes < 0 || wakes > 1000) {
      return 'The GPS search has to be every 1 to 1000 wakes, a whole number, or 0 for the firmware\'s ' + PARK_DEFAULT_WAKES + '.';
    }
    return '';
  }

  function parkWakeWords(ms) {
    return Number(ms) === 0 ? intervalWords(PARK_DEFAULT_MS) + ' (firmware default)' : intervalWords(Number(ms));
  }
  function parkGpsWords(n) {
    const k = Number(n) === 0 ? PARK_DEFAULT_WAKES : Number(n);
    return (k === 1 ? 'every wake' : 'every ' + k + ' wakes') + (Number(n) === 0 ? ' (firmware default)' : '');
  }

  // The four times in the block, in seconds: the box, the block's field, the app's form key, and
  // the firmware's default for 0 (config.h kAirMinMs, kFixFirstMs, kFixMoreMs, kParkedFixMs) and
  // the most usable() takes (Settings.h). No fix counts before 30 s after landing, so a first fix
  // time other than 0 starts at 31.
  const TIMES = [
    { key: 'airmin', field: 'airMinS', form: 'airmins', label: 'Air at least', what: 'air minimum', def: 180, max: 3600 },
    { key: 'fixfirst', field: 'fixFirstS', form: 'fixfirsts', label: 'First fix within', what: 'time for a first fix', def: 300, min: 31, max: 3600 },
    { key: 'fixmore', field: 'fixMoreS', form: 'fixmores', label: 'More fixes within', what: 'time for more fixes', def: 300, max: 3600 },
    { key: 'parkfix', field: 'parkFixS', form: 'parkfixs', label: 'Parked search', what: 'parked GPS search', def: 120, max: 1800 },
  ];

  // The times the draft asks for, in TIMES's order. Blank is 0, the firmware's own, as with the
  // parked values; half typed is NaN.
  function draftTimes(d) {
    return TIMES.map((t) => (d[t.key] === undefined || String(d[t.key]).trim() === '' ? 0 : typed(d[t.key])));
  }

  function timeStop(d) {
    const want = draftTimes(d);
    const t = TIMES.find((t, i) => !Number.isInteger(want[i]) || want[i] < 0 || want[i] > t.max || (want[i] > 0 && want[i] < t.min));
    if (t && t.min) return 'The ' + t.what + ' has to be ' + t.min + ' to ' + t.max + ' s, a whole number, or 0 for the firmware\'s ' + t.def + ' s: no fix counts before 30 s after landing.';
    return t ? 'The ' + t.what + ' has to be 0 to ' + t.max + ' s, a whole number, 0 for the firmware\'s ' + t.def + ' s.' : '';
  }

  function timeWords(t, s) {
    return Number(s) === 0 ? t.def + ' s (firmware default)' : Number(s) + ' s';
  }

  // The Write step's rows for the parked values and the times, [what, was, now]. A block from before them has
  // none, and the write gives it them.
  function parkChanges(settings, draft) {
    const want = draftPark(draft);
    const out = [];
    [['Parked wake interval', settings.parkMs, want.ms, parkWakeWords], ['GPS search', settings.parkWakes, want.wakes, parkGpsWords]]
      .concat(draftTimes(draft).map((now, i) => [TIMES[i].label, settings[TIMES[i].field], now, (v) => timeWords(TIMES[i], v)]))
      .forEach(([what, was, now, words]) => {
        const say = Number.isNaN(now) ? '—' : words(now);
        if (was == null) out.push([what, 'none in this firmware', say]);
        else if (Number(was) !== now) out.push([what, words(was), say]);
      });
    return out;
  }

  // Why the draft cannot be written yet: a box that is empty or half typed, or the id 255 that
  // every board is built with. The draft has no defaults (2026-10-31, the user's call, after a
  // one-press write put 255, SF7 and 14 dBm on a real board): a board read without a block
  // starts blank, and a blank must never become 0 or a default on the way to the board.
  function draftStop(d) {
    const bad = (v) => Number.isNaN(typed(v));
    const missing = [];
    if (bad(d.csid)) missing.push('the board id');
    if (!isFhss(d) && bad(d.sf)) missing.push('the spreading factor');
    if (bad(d.dbm)) missing.push('the transmit power');
    let boxes = 0;
    PHASES.forEach((ph, n) => {
      const logs = n !== GROUND;
      if (d['p' + n + 'f']) {
        for (let k = 0; k < BANDS - 1; k++) if (bad(d['p' + n + 'soc' + k])) boxes++;
        for (let k = 0; k < BANDS; k++) { if (bad(d['p' + n + 'ms' + k])) boxes++; if (logs && bad(d['p' + n + 'lms' + k])) boxes++; }
      } else {
        if (logs && bad(d['p' + n + 'l'])) boxes++;
        if (bad(d['p' + n + 's'])) boxes++;
      }
    });
    if (boxes) missing.push(boxes + (boxes === 1 ? ' box' : ' boxes') + ' in Phases');
    if (missing.length) {
      const list = missing.length === 1 ? missing[0] : missing.slice(0, -1).join(', ') + ' and ' + missing[missing.length - 1];
      return 'Fill in ' + list + ' first.';
    }
    if (typed(d.csid) === CSID_UNSET) return 'Set a board id first.';
    return (isFhss(d) ? fhssStop(d) : '') || parkStop(d) || timeStop(d);
  }

  // A board's phase whose two columns don't share a switch or thresholds. The firmware doesn't
  // mind, the page writes them the same, so this is only said.
  function columnsApart(tx, log) {
    if (!tx || !log) return '';
    if (!!tx.follow !== !!log.follow) {
      return 'On the board ' + (tx.follow ? 'transmit follows the battery and the log does not.' : 'the log follows the battery and transmit does not.');
    }
    if (tx.percent.join() !== log.percent.join()) {
      return 'On the board the thresholds differ: log ' + log.percent.join(', ') + ' %, transmit ' + tx.percent.join(', ') + ' %.';
    }
    return '';
  }

  // Two slots that give the same gap at every charge: the same fixed gap and switch, and with the
  // switch on the same thresholds and bands. A table behind a switch that is off is never read
  function sameRate(a, b) {
    if (!a || !b || Number(a.fixedMs) !== Number(b.fixedMs) || !!a.follow !== !!b.follow) return false;
    return !a.follow || (a.percent.join() === b.percent.join() && a.intervalMs.join() === b.intervalMs.join());
  }

  // What a read with no block in it is told. The dump firmware never has one; any other image
  // without one is taken to be flight software from before the block existed.
  const NO_BLOCK = 'This board\'s firmware predates the settings block, so the id, spreading factor, power and interval ' +
    'it was built with cannot be read off it. Flashing it from here gives it one.';
  const NO_BLOCK_DUMP = 'The dump firmware has no radio settings. Flashing from here puts flight software on this board.';

  // The "On the board" column. settings is the block /api/chip/read found, or null when
  // the firmware has none. remembered is the module the operator chose for this board,
  // firmware the kind the read found ('dump', 'flight', 'unknown').
  function settingsTable(settings, remembered, error, firmware) {
    const s = settings;
    const rows = [
      { key: 'csid', label: 'Board id', onBoard: s ? (Number(s.csid) === CSID_UNSET ? 'unconfigured (' + s.csid + ')' : String(s.csid)) : '—' },
      { key: 'sf', label: isFhss(s) ? 'Downlink' : 'Spreading factor', onBoard: s ? boardDownlink(s) : '—' },
      { key: 'dbm', label: 'Transmit power', onBoard: s ? dbmWords(s.dbm) : '—' },
    ];
    // A spare slot that differs (older firmware) is shown too. Layout 1 has one gap, shown
    // under air since it was the old falling gap. Layout 2 has no log gaps
    PHASES.forEach((ph, n) => {
      const tx = s && s.transmit ? s.transmit[n] : null;
      const log = s && s.log ? s.log[n] : null;
      const words = (rate, logMs) => rateWords(rate, sendZero(s)) + (logMs == null ? '' : ', log ' + logMs);
      const older = (s && s.olderSlots || []).filter((o) => o.phase === n)
        .map((o) => o.name + ' slot ' + words(o.rate, o.logMs == null ? null : logWords(o.logMs)));
      // the ground as one rate when its two slots agree, else both as they are
      const one = n === GROUND && sameRate(tx, log);
      const both = one ? rateWords(tx, zeroOf('ground', s)) : words(tx, log ? rateWords(log, logZero()) : null);
      const onBoard = !s ? '—' : tx ? [both].concat(older).join('; ')
        : ph.key === 'air' ? 'every ' + intervalWords(s.txIntervalMs) + ' (' + NO_PHASES + ')' : NO_PHASES;
      const apart = n !== GROUND ? columnsApart(tx, log) : tx && log && !one
        ? 'On the board the ground\'s transmit and log rates differ. A write sets both to the ground rate.' : '';
      rows.push({ key: ph.key, label: ph.label, onBoard, older, apart });
    });
    if (!s) {
      // What the app said about the block it could not give, as it said it.
      if (error) return { rows, module: '', setBy: '', disagree: '', line: String(error), damaged: /damaged/i.test(String(error)) };
      return { rows, module: '', setBy: '', disagree: '', damaged: false, line: firmware === 'dump' ? NO_BLOCK_DUMP : NO_BLOCK };
    }
    const onBoard = MODULE[s.module] || String(s.module || '');
    return {
      rows,
      module: onBoard,
      setBy: s.setBy === 'build' ? 'from the build, not set from here' : s.setBy === 'tool' ? 'set from this tool' : '',
      disagree: remembered && s.module && remembered !== s.module
        ? "The board's settings say " + onBoard + ' and this app has it down as ' + MODULE[remembered] +
          '. Check the label on the module.'
        : '',
      line: '',
      damaged: false,
    };
  }

  // What a write changes in one phase, row by row, as [what, was, now]. Compared as numbers: the
  // board's column reads "every 1 s" where the controls hold 1 (seconds). A box that is empty or
  // half typed is not what is on the board. A board with no phases, no log gaps or a spare slot
  // has that replaced whatever the boxes say: flashing gives it the block as it is now.
  function phaseChanges(settings, draft, n) {
    const s = settings;
    const ph = PHASES[n];
    const out = [];
    const want = { transmit: draftRate(draft, n, 'transmit'), log: draftRate(draft, n, 'log') };
    const sayRate = (column) => rateWords(want[column === 'ground' ? 'transmit' : column], zeroOf(column, draft));
    if (!s.transmit) {
      return [[ph.label, ph.key === 'air' ? 'every ' + intervalWords(s.txIntervalMs) + ' (' + NO_PHASES + ')' : NO_PHASES,
        n === GROUND ? sayRate('ground') : sayRate('transmit') + ', log ' + sayRate('log')]];
    }
    (s.olderSlots || []).filter((o) => o.phase === n).forEach((o) => {
      out.push([ph.label + ', ' + o.name + ' slot', rateWords(o.rate), 'gone: the block has one slot a phase']);
    });
    const board = { transmit: s.transmit[n], log: s.log ? s.log[n] : null };
    // A ground whose two slots agree changes as the one ground rate; one that doesn't, slot by slot
    const one = n === GROUND && sameRate(board.transmit, board.log);
    const columns = one ? ['transmit'] : ['log', 'transmit'];
    const named = (c) => (one ? 'ground rate' : c);
    columns.forEach((c) => {
      const was = board[c];
      if (!was) { out.push([ph.label + ', ' + c, 'no log gaps', sayRate(c)]); return; }
      if (!!was.follow !== want[c].follow) {
        out.push([ph.label + ', ' + named(c) + ' by battery level', was.follow ? 'on' : 'off', want[c].follow ? 'on' : 'off']);
      }
    });
    for (let k = 0; k < BANDS - 1; k++) {
      const off = columns.filter((c) => board[c] && Number(board[c].percent[k]) !== want[c].percent[k]);
      const was = off.map((c) => board[c].percent[k]);
      if (off.length === 2 && was[0] === was[1]) off.pop();
      const shared = (c) => one || (columns.every((x) => board[x]) && was[0] === board[columns[1 - columns.indexOf(c)]].percent[k]);
      off.forEach((c, i) => {
        out.push([ph.label + ', ' + (off.length === 1 && shared(c) ? '' : c + ' ') + 'threshold ' + (k + 1),
          was[i] + ' %', (Number.isNaN(want[c].percent[k]) ? '—' : want[c].percent[k]) + ' %']);
      });
    }
    const showing = want.log.follow ? want.log.percent : (board.log || board.transmit).percent;
    columns.forEach((c) => {
      const was = board[c];
      if (!was) return;
      const zero = (x) => zeroOf(one ? 'ground' : c, x);
      const row = (what, a, b) => { if (Number(a) !== b) out.push([ph.label + ', ' + what + ', ' + named(c), secsOr(a, zero(s)), secsOr(b, zero(draft))]); };
      row(want[c].follow ? 'gauge unread' : 'always', was.fixedMs, want[c].fixedMs);
      for (let k = 0; k < BANDS; k++) {
        const label = bandLabel(showing, k).toLowerCase();
        // What it gives there, or when neither side uses the table, what the table holds.
        if (want[c].follow || was.follow) row(label, gapIn(was, k), gapIn(want[c], k));
        else row(label + ' (not in use)', was.intervalMs[k], want[c].intervalMs[k]);
      }
    });
    return out;
  }

  // The rows the page draws for a phase, top down: each band and the gauge unread with the switch
  // on, one Always row with it off. For each, what the board holds and whether the box replaces
  // it. With no block read there is nothing known to be replaced.
  function phaseRows(settings, draft, n) {
    const follow = !!draft['p' + n + 'f'];
    const keys = follow ? [0, 1, 2, 3, 4, FIXED] : [FIXED];
    const board = settings && settings.transmit
      ? { transmit: settings.transmit[n], log: settings.log ? settings.log[n] : null } : null;
    const one = !!board && n === GROUND && sameRate(board.transmit, board.log);
    return keys.map((k) => {
      const cell = (column) => {
        const was = board && board[column];
        if (!was) return { was: '', changed: !!settings };
        const want = draftRate(draft, n, column);
        if (!follow && was.follow) return { was: 'by battery', changed: true };
        return { was: secsOr(gapIn(was, k), zeroOf(one ? 'ground' : column, settings)), changed: Number(gapIn(was, k)) !== gapIn(want, k) };
      };
      return { key: k, log: cell('log'), transmit: cell('transmit') };
    });
  }

  // Which controls would replace what the board holds. With no block read there is nothing known
  // to be replaced, so nothing differs.
  function buildDiffers(settings, remembered, draft) {
    const s = settings;
    const none = { module: false, csid: false, downlink: false, sf: false, dbm: false, ground: false, air: false, park: false, parkn: false };
    TIMES.forEach((t) => { none[t.key] = false; });
    FHSS_ROWS.forEach(([key]) => { none[key] = false; });
    if (!s || !draft) return none;
    const park = draftPark(draft);
    const out = {
      module: !!remembered && !!s.module && remembered !== s.module,
      csid: typed(draft.csid) !== Number(s.csid),
      downlink: isFhss(draft) !== isFhss(s),
      sf: !isFhss(draft) && !isFhss(s) && typed(draft.sf) !== Number(s.sf),
      dbm: typed(draft.dbm) !== Number(s.dbm),
      park: s.parkMs == null || Number(s.parkMs) !== park.ms,
      parkn: s.parkWakes == null || Number(s.parkWakes) !== park.wakes,
    };
    if (isFhss(draft) && isFhss(s)) fhssRows(s, draft).forEach((row) => { out[row.key] = row.changed; });
    else FHSS_ROWS.forEach(([key]) => { out[key] = false; });
    draftTimes(draft).forEach((want, i) => { out[TIMES[i].key] = s[TIMES[i].field] == null || Number(s[TIMES[i].field]) !== want; });
    PHASES.forEach((ph, n) => { out[ph.key] = phaseChanges(s, draft, n).length > 0; });
    return out;
  }

  // Who would hear a board on this spreading factor. receivers is receiverWords():
  // the receivers being read, each with the factor it last reported.
  function listeningOn(sf, receivers) {
    const names = (receivers || []).filter((r) => r.sf === 'SF' + sf).map((r) => r.name);
    if (!names.length) return { none: true, words: 'no receiver is on SF' + sf };
    const list = names.length === 1 ? names[0] : names.slice(0, -1).join(', ') + ' and ' + names[names.length - 1];
    return { none: false, words: list + (names.length === 1 ? ' is' : ' are') + ' on SF' + sf };
  }

  // What a receiver is called. Every receiver announces an id that is the same on any
  // port (from the ESP32's MAC), and newer firmware a name. port is its entry in
  // /api/ports, heard is what the page itself has read off it, board is its USB adapter's
  // entry, which may carry a name given before ids were used. The key (rx1, rx2) is the
  // order ports were found in, so it is only used when nothing else is known.
  // An SDR the app starts as a program (rxKind sdr, docs/sdr-receiver.md) goes by SDR and its id.
  function receiverName(key, port, heard, board) {
    const own = (port && port.rxName) || (heard && heard.info && heard.info.name);
    const id = (port && port.rxId) || (heard && heard.id);
    const sdr = (port && port.rxKind === 'sdr') || (heard && heard.info && heard.info.kind === 'sdr');
    return own || (port && port.name) || (board && board.name) || (id ? (sdr ? 'SDR ' : 'T-Beam ') + id : key);
  }

  // Where a receiver's name is kept: on the board when it reports one, on this computer
  // against its id when it has announced one, else against its USB adapter.
  function namedBy(port, heard) {
    const id = (port && port.rxId) || (heard && heard.id) || '';
    const own = (port && port.rxName) || (heard && heard.info && heard.info.name);
    return { by: !id ? 'port' : own ? 'board' : 'computer', id };
  }

  // Dot-separated numbers compared as numbers, so 1.10.0 is newer than 1.2.1. A pre-release is older
  // than its release (2.0.0-alpha.1, then 2.0.0), and two of one release go part by part, numbers
  // as numbers and below words.
  function isNewer(a, b) {
    const read = (v) => /^(\d+(?:\.\d+)*)(?:-([0-9A-Za-z.-]+))?$/.exec(String(v || ''));
    const x = read(a); const y = read(b);
    if (!x || !y) return false;
    const [n, m] = [x[1].split('.').map(Number), y[1].split('.').map(Number)];
    for (let i = 0; i < Math.max(n.length, m.length); i++) {
      const d = (n[i] || 0) - (m[i] || 0);
      if (d) return d > 0;
    }
    if (!x[2] || !y[2]) return !x[2] && !!y[2];
    const [p, q] = [x[2].split('.'), y[2].split('.')];
    for (let i = 0; i < Math.min(p.length, q.length); i++) {
      if (p[i] === q[i]) continue;
      const [pn, qn] = [/^\d+$/.test(p[i]), /^\d+$/.test(q[i])];
      return pn && qn ? Number(p[i]) > Number(q[i]) : pn !== qn ? qn : p[i] > q[i];
    }
    return p.length > q.length;
  }

  // Receivers report their version from this one on. One that has announced its id and
  // gives no version is older.
  const FIRST_VERSIONED = '1.2.1';

  // port is the receiver's entry in /api/ports, inApp the version of the image the app carries.
  function receiverFirmware(port, inApp) {
    const fw = port && port.rxFw;
    const old = !fw && !!(port && port.rxId);
    return {
      onBoard: fw || (old ? 'older than ' + FIRST_VERSIONED : '—'),
      inApp: inApp || '—',
      newer: !!inApp && (old || isNewer(inApp, fw)),
    };
  }

  // The receivers being read, for the bar on every screen. heard is the live fleet's
  // receivers: key -> {id, info: {sf}, lastT}.
  // A ChipSat's console is read too, and is no receiver
  function receiverWords(ports, boards, heard, now) {
    return (ports || []).filter((p) => p.role !== 'console').map((p) => {
      const b = (boards || []).find((x) => x.port === p.port);
      const r = heard.get(p.key);
      const name = receiverName(p.key, p, r, b);
      const sf = r && r.info && r.info.sf ? 'SF' + r.info.sf : '';
      // a program the page turned off (command.rs) is off, not a port that failed
      if (p.status === 'off') return { key: p.key, name, sf, word: 'off', cls: 'off' };
      if (p.status !== 'open') return { key: p.key, name, sf, word: p.status, cls: 'bad' };
      if (!r || r.lastT === null) return { key: p.key, name, sf, word: 'nothing heard', cls: 'warn' };
      const quiet = now - r.lastT;
      // an SDR's word is the one its sheet uses (the SDR program, command.rs)
      if (quiet < 7000) return { key: p.key, name, sf, word: p.rxKind === 'sdr' || p.key === 'cmd:sdr' ? 'listening' : 'reading', cls: 'good' };
      const min = Math.floor(quiet / 60000);
      return { key: p.key, name, sf, word: 'quiet for ' + (min ? min + ' min' : Math.floor(quiet / 1000) + ' s'), cls: 'off' };
    });
  }

  // From receiver firmware 1.2.2 a header also carries what the SX1276 itself is on (sfchip=) and
  // whether it is in continuous receive (rx=). Older firmware has only its own copy of the
  // setting (sf=), so a factor it reports is its word, not the chip's
  function headerSf(text) {
    const field = (key) => {
      const m = new RegExp(',' + key + '=(\\d+)').exec(text);
      return m ? Number(m[1]) : NaN;
    };
    const chip = field('sfchip');
    return { sf: Number.isFinite(chip) ? chip : field('sf'), chip: Number.isFinite(chip), listening: field('rx') !== 0 };
  }

  // A program the app starts (command.rs) is an SDR when it is the sdr = line's or its header
  // says kind=sdr; port is its entry in /api/ports.
  function isSdr(p, port) {
    return p.key === 'cmd:sdr' || (!!port && port.rxKind === 'sdr') || (!!p.header && p.header.fields.kind === 'sdr');
  }

  // The FATAL codes docs/sdr-receiver.md fixes. The program's own last words on stderr come
  // first; these are for one that said nothing.
  const FATAL = { 1: 'It stopped on an error', 2: 'No RTL-SDR plugged in', 3: 'The RTL-SDR is held by another program', 4: 'The RTL-SDR went away' };
  const ERR_WORDS = { '-7': 'bad CRC', '-24': 'header damaged', '-1': 'other error' };

  const clockS = (t) => new Date(t).toTimeString().slice(0, 8);

  // p is one of /api/programs. The mark, and when it is stopped the sentence that says why with
  // the program's own words, and when it will be started again.
  function programState(p, now) {
    if (p.state === 'off') return { cls: 'off', word: 'off', why: '' };
    if (p.state === 'starting') return { cls: 'warn', word: 'starting', why: '' };
    if (p.state === 'stopping') return { cls: 'warn', word: 'stopping', why: '' };
    if (p.state === 'running') return { cls: 'good', word: 'listening', why: '' };
    const said = p.fatal ? p.lastWords || FATAL[p.fatal] || 'It stopped on an error' : '';
    const left = p.nextAt ? Math.max(0, Math.ceil((p.nextAt - now) / 1000)) : null;
    const again = left === null ? '' : left ? ' Starts again in ' + left + ' s.' : ' Starting again.';
    return {
      cls: 'bad', word: said || 'stopped', again: again.trim(),
      why: (said ? said + '.' : 'It stopped.') + again,
      code: [p.fatal ? 'FATAL ' + p.fatal : '', p.lastExit && !p.lastExitByApp ? p.lastExit.replace(/^stopped, /, '') : ''].filter(Boolean).join(', '),
    };
  }

  // 10+11+12 from a header's sfs=, as numbers
  function headerSfs(p) {
    const sfs = p && p.header && p.header.fields.sfs;
    return sfs ? String(sfs).split('+').map(Number).filter(Number.isFinite) : [];
  }

  // lora+lrfhss from a header's mods=. A receiver from before LR-FHSS sends none
  const hearsFhss = (p) => !!(p && p.header && String(p.header.fields.mods || '').split('+').includes('lrfhss'));

  // SF10–12 for a run of factors, which fits a receiver row in the rail; any other set as a list
  function sfSpan(sfs, fhss) {
    const run = sfs.length > 2 && sfs.every((n, i) => !i || n === sfs[i - 1] + 1);
    return (run ? ['SF' + sfs[0] + '–' + sfs[sfs.length - 1]] : sfs.map((n) => 'SF' + n)).concat(fhss ? ['LR-FHSS'] : []).join(' · ');
  }

  function sfList(sfs, fhss) {
    const s = sfs.map((n) => 'SF' + n).concat(fhss ? ['LR-FHSS'] : []);
    return s.length > 1 ? s.slice(0, -1).join(', ') + ' and ' + s[s.length - 1] : s.join('');
  }

  const gainWords = (g) => (g === 'auto' ? 'automatic gain' : g + ' dB');
  const sameGain = (a, b) => a === b || (a !== 'auto' && b !== 'auto' && Math.abs(Number(a) - Number(b)) < 0.05);
  const GAIN_WAIT_MS = 15000;

  // What the program has said about the gain the page picked, as the receivers rule has it for
  // a T-Beam's SF: only a header printed since that run started, and since the gain was picked,
  // is proof (the old run's header can still be the last one just after the restart). null when
  // the page has picked none, and then the select alone shows what the program reports.
  function gainSaid(p, now) {
    if (!p.sdrLine || p.gain === null || p.gain === undefined) return null;
    const words = gainWords(p.gain);
    if (p.state === 'off') return { cls: 'warn', word: 'asked for ' + words, hint: 'Passed as --gain ' + p.gain + ' when it is turned on.' };
    const h = p.header;
    const since = Math.max(p.startedAt || 0, p.gainAt || 0);
    if (h && p.startedAt && h.t >= since) {
      if (sameGain(h.fields.gain, p.gain)) return { cls: 'good', word: words + ' confirmed', hint: "The program's header said so at " + clockS(h.t) + '.' };
      return { cls: 'bad', word: words + ' not confirmed', hint: 'Its header says ' + (h.fields.gain ? gainWords(h.fields.gain) : 'no gain') + '.' };
    }
    const ranSince = p.startedAt && p.startedAt >= (p.gainAt || 0);
    if (p.state === 'stopped' && ranSince) return { cls: 'bad', word: words + ' not confirmed', hint: 'It stopped before its header said so.' };
    if (!since || now - since <= GAIN_WAIT_MS) {
      return { cls: 'warn', word: 'asked for ' + words, hint: 'Started with --gain ' + p.gain + (ranSince ? ' at ' + clockS(p.startedAt) : '') + ". Waiting for its header." };
    }
    return { cls: 'bad', word: words + ' not confirmed', hint: 'No header in ' + GAIN_WAIT_MS / 1000 + ' s since it was started with --gain ' + p.gain + '.' };
  }

  // What a count by spreading factor is of: LR-FHSS packets have none and come in one row of their own
  const sfWord = (c) => (c.mod === 'lrfhss' ? 'LR-FHSS' : 'SF' + c.sf);

  // One line a spreading factor for an SDR's row on Live: its packets, then its errors in words
  function sfLines(stats) {
    return ((stats && stats.bySf) || []).map((c) => {
      const errs = [['-7', c.badCrc], ['-24', c.headerDamaged], ['-1', c.other]].filter(([, n]) => n)
        .map(([code, n]) => n + ' ' + ERR_WORDS[code] + (code === '-1' && n !== 1 ? 's' : '') + ' (' + code + ')');
      return sfWord(c) + ': ' + c.packets + (c.packets === 1 ? ' packet' : ' packets') + (errs.length ? ', ' + errs.join(', ') : '');
    });
  }

  // The app refuses to write an image that was read off another board unless told to.
  // Any other refusal has no override, so the two have to be told apart.
  function isOtherBoardRefusal(message) {
    return /different board|another board|other board|force=1/i.test(String(message || ''));
  }

  return {
    MODULE, uidWords, sameBoard, chipName, firmwareWords, stillOnProbe, probesChanged, probeToRead, probeToAutoRead, swapSeen, readButton, readToast, dropChoice, chipList, stepList, powerOptions, sfOptions, dbmWords,
    flashWay, KHZ, CODED_BITS, SLOT_BOARDS, SLOT_MS, PRESET_NAME_MAX, isFhss, fhssMissing, fhssFacts, fhssStop, fhssValues, fhssRows, draftSlots, boardDownlink, draftDownlink, presetOn, presetBoxes, blockBoxes, presetOf, presetLine, offPreset, presetNameStop, sendZero, settingsTable, buildDiffers, phaseChanges, phaseRows, draftRate, draftStop, draftPark, parkChanges, parkWakeWords, parkGpsWords, PARK_DEFAULT_MS, PARK_DEFAULT_WAKES, TIMES, draftTimes, timeWords, sameRate, INERT_PERCENT, bandLabel, rateWords, logWords, logZero, LAYOUT, FHSS_LAYOUT, PHASES, GROUND, BANDS, FIXED, listeningOn, receiverName, namedBy, isNewer, receiverFirmware, receiverWords, isOtherBoardRefusal, headerSf,
    isSdr, programState, headerSfs, hearsFhss, sfSpan, sfList, sfWord, gainWords, gainSaid, sfLines, ERR_WORDS, FATAL,
  };
});
