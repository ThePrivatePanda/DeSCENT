// The app reads the ports and decodes what they say; the page hears it over /api/stream
// (stream.js) and asks for everything else over /api.
(function (root, factory) {
  const S = typeof require === 'function' ? require('./stream.js') : root.DG.stream;
  const mod = factory(root, S);
  if (typeof module === 'object' && module.exports) module.exports = mod;
  else Object.assign(root.DG = root.DG || {}, mod);
})(typeof self !== 'undefined' ? self : globalThis, function (root, S) {
  'use strict';

  // A build of the app from before a call existed answers 404 with no JSON. That is said
  // in words on the screen, so it is told apart from the app refusing.
  async function answered(r) {
    const j = await r.json().catch(() => null);
    if (j) return j;
    const e = new Error(r.status === 404 ? 'this build of the app cannot do that yet' : 'HTTP ' + r.status);
    e.missing = r.status === 404;
    throw e;
  }

  class NativeHub {
    // o: {onLine(m), onPacket(m), onSettings(m), onStream(kind), onChange(), note(msg), cfg}.
    // onChange is for the ports: one opens, closes or errors.
    constructor(o) {
      this.o = o;
      this.onChange = o.onChange || function () {};
      this.note = o.note || function () {};
      this.found = [];   // {key, status, error, usb}
      this.boards = []; // every usb serial port, and what we do about it
      this.log = null;
      this.onFlash = null;   // the setup panel sets this while it is open
      this.stream = new S.StreamClient(S.wsUrl(location, '/api/stream'), {
        cfg: o.cfg,
        onLine: o.onLine, onPacket: o.onPacket, onSettings: o.onSettings, onChange: o.onStream,
        onPorts: () => this.refresh(),
        onFlash: (m) => { if (this.onFlash) this.onFlash(m); },
        onReady: () => this.refresh(),
        historyUrl: (label) => '/api/history?label=' + encodeURIComponent(label),
        log: (s) => { if (root.console) root.console.warn(s); },
      });
      this.refresh();
      this.stream.start();
    }

    get ports() { return this.found; }
    // Every screen used to ask whether this was the app or the browser's own serial ports.
    // It is always the app now.
    get native() { return true; }
    get supported() { return true; }

    async refresh() {
      try {
        const r = await fetch('/api/ports');
        if (!r.ok) throw new Error('HTTP ' + r.status);
        const j = await r.json();
        if (!Array.isArray(j.ports)) throw new Error('not our /api/ports');
        this.found = j.ports;
        this.boards = j.boards || [];
        this.log = j.log || null;
      } catch (err) {
        // Said once: the stream keeps trying, and so does the next ports frame
        if (!this.unreachable) this.note('The app did not answer (' + (err.message || err) + ').');
        this.unreachable = true;
        return;
      }
      this.unreachable = false;
      this.onChange();
    }

    // Discovery is automatic, so Connect is a rescan
    async add() {
      await this.refresh();
      if (!this.ports.length) throw { name: 'NotFoundError', message: 'no receiver found' };
      return this.ports[0];
    }

    async close(p) {
      await fetch('/api/receiver/' + p.key + '/close', { method: 'POST' });
      await this.refresh();
    }

    // Say what a board is. Until this, it is left alone: opening a port pulses DTR
    // and can reset whatever is on the other end, and the chip cannot tell a T-Beam
    // from a ChipSat. Remembered by board, so a replug needs no second answer.
    async setBoard(port, isReceiver) {
      const where = isReceiver ? '/api/board/receiver' : '/api/board/ignore';
      const r = await fetch(where, { method: 'POST', body: JSON.stringify({ port }) });
      const j = await r.json().catch(() => ({ ok: false }));
      if (!j.ok) throw new Error(j.error || 'HTTP ' + r.status);
      await this.refresh();
    }

    // Every T-Beam-shaped port, whether or not we are reading it: reflashing a
    // working receiver is the normal case.
    async candidates() {
      const r = await fetch('/api/flash/candidates');
      if (!r.ok) throw new Error('HTTP ' + r.status);
      return r.json();
    }

    // Writes the firmware in the app unless image names a file on this machine.
    async flash(port, sf, image, keepBackup) {
      const body = { port, sf: Number(sf) };
      if (image) body.image = image;
      body.backup = keepBackup ? 1 : 0;
      const r = await fetch('/api/flash', { method: 'POST', body: JSON.stringify(body) });
      const j = await r.json().catch(() => ({ ok: false, error: 'HTTP ' + r.status }));
      if (!j.ok) throw new Error(j.error || 'flash failed');
      return j;
    }

    // json.rs reads a string up to the first quote and does not unescape, so a quote or
    // a backslash would arrive truncated. Take them out here rather than corrupt the file.
    async setName(port, name) {
      const clean = String(name).replace(/["\\\r\n]/g, '').trim().slice(0, 40);
      const r = await fetch('/api/board/name', { method: 'POST', body: JSON.stringify({ port, name: clean }) });
      const j = await r.json().catch(() => ({ ok: false }));
      if (!j.ok) throw new Error(j.error || 'HTTP ' + r.status);
      await this.refresh();
      return clean;
    }

    // Drops what the app keeps about a serial board: whether to read it, and its names.
    // Nothing is sent to the board.
    async forgetBoard(port) {
      const r = await fetch('/api/board/forget', { method: 'POST', body: JSON.stringify({ port }) });
      const j = await answered(r);
      if (!j.ok) throw new Error(j.error || 'HTTP ' + r.status);
      await this.refresh();
    }

    // A name kept against the receiver's own id, so it follows the board to any port.
    // onBoard says the name was also sent to the board, which newer receiver firmware
    // keeps; the board's own report of it arrives with the next ports frame.
    async setReceiverName(id, name) {
      const clean = String(name).replace(/["\\\r\n]/g, '').trim().slice(0, 24);
      const r = await fetch('/api/receiver/name', { method: 'POST', body: JSON.stringify({ id, name: clean }) });
      const j = await answered(r);
      if (!j.ok) throw new Error(j.error || 'HTTP ' + r.status);
      await this.refresh();
      return { name: clean, onBoard: !!j.onBoard };
    }

    // Nothing is opened for this: the app watches which port disappears and comes back.
    async identifyStart() {
      const r = await fetch('/api/board/identify', { method: 'POST' });
      return r.json();
    }

    // A build without the call answers 404; the page then just stops asking.
    async identifyStop() {
      const r = await fetch('/api/board/identify/stop', { method: 'POST' });
      return answered(r);
    }

    async identifyState() {
      const r = await fetch('/api/board/identify');
      return r.json();
    }

    // Opens the port and listens without writing to it. Five seconds.
    async testPort(port) {
      const r = await fetch('/api/board/test', { method: 'POST', body: JSON.stringify({ port }) });
      const j = await r.json().catch(() => ({ ok: false }));
      if (!j.ok) throw new Error(j.error || 'HTTP ' + r.status);
      return j;
    }

    // Pull a flight log off a chip. port is the board's serial console; keepFsw says
    // whether the flight software now on the board is saved and put back. more names the
    // probe and the board the sheet was showing: {probe, uid}, and wipe: 1 clears the
    // chip instead of reading it (the flight software always goes back on then).
    async pull(port, keepFsw, more) {
      const r = await fetch('/api/pull', {
        method: 'POST',
        body: JSON.stringify(Object.assign({ port, keepFsw: keepFsw ? 1 : 0 }, more)),
      });
      const j = await r.json().catch(() => ({ ok: false }));
      if (!j.ok) throw new Error(j.error || 'HTTP ' + r.status);
      return j;
    }

    // pull keeps what arrived and puts the flight software back
    async pullStop() {
      const r = await fetch('/api/pull/stop', { method: 'POST' });
      const j = await r.json().catch(() => ({ ok: false }));
      if (!j.ok) throw new Error(j.error || 'HTTP ' + r.status);
      return j;
    }

    // Asked for rather than pushed, so closing the panel or reloading the tab during a
    // pull that takes minutes does not lose it.
    async pullState() {
      const r = await fetch('/api/pull/state');
      if (!r.ok) throw new Error('HTTP ' + r.status);
      return r.json();
    }

    // Every log sitting beside the app, newest first.
    async logs() {
      const r = await fetch('api/logs');
      if (!r.ok) throw new Error('HTTP ' + r.status);
      return (await r.json()).logs || [];
    }

    // ---------- ChipSats, over the debug probe ----------
    // Listing probes and remembered boards attaches to nothing.
    async chipProbes() {
      return (await answered(await fetch('/api/chip/probes'))).probes || [];
    }

    async chips() {
      return (await answered(await fetch('/api/chips'))).chips || [];
    }

    // Which board is under the clip, asked without the reset a read can fall back to.
    // null when nothing answered.
    async chipPeek(probe) {
      const j = await answered(await fetch('/api/chip/peek', { method: 'POST', body: JSON.stringify(probe ? { probe } : {}) }));
      return j.uid || null;
    }

    // Attaches the probe, which can reset the board. Called from a button, and once
    // when a board is first seen under the clip.
    async chipRead(probe) {
      const r = await fetch('/api/chip/read', { method: 'POST', body: JSON.stringify(probe ? { probe } : {}) });
      const j = await answered(r);
      if (!j.ok) throw new Error(j.error || 'HTTP ' + r.status);
      return j;
    }

    // Same cleaning as setName, for the same reason.
    async chipSetName(uid, name) {
      const clean = String(name).replace(/["\\\r\n]/g, '').trim().slice(0, 40);
      const r = await fetch('/api/chip/name', { method: 'POST', body: JSON.stringify({ uid, name: clean }) });
      const j = await answered(r);
      if (!j.ok) throw new Error(j.error || 'HTTP ' + r.status);
      return clean;
    }

    // Drops a ChipSat from the list the app keeps. Nothing is done to the board.
    async chipForget(uid) {
      const r = await fetch('/api/chip/forget', { method: 'POST', body: JSON.stringify({ uid }) });
      const j = await answered(r);
      if (!j.ok) throw new Error(j.error || 'HTTP ' + r.status);
    }

    async chipSetModule(uid, module) {
      const r = await fetch('/api/chip/module', { method: 'POST', body: JSON.stringify({ uid, module }) });
      const j = await answered(r);
      if (!j.ok) throw new Error(j.error || 'HTTP ' + r.status);
    }

    // One of three images: bytes (a file the operator picked, with its name), saved (an
    // image the app read off a board earlier, by its name in logs()), or embedded: 'built'
    // (the flight software compiled for this board) or 'flight' (the image the app
    // carries, with the board's settings written into its block). uid is the board the
    // sheet is showing; the app checks the board under the probe is still that one
    // before it writes.
    async chipFlash(o) {
      const q = new URLSearchParams({ uid: o.uid, backup: o.backup ? '1' : '0' });
      if (o.saved) q.set('saved', o.saved);
      else if (o.embedded) q.set('embedded', o.embedded);
      else q.set('name', o.name || 'image.bin');
      if (o.force) q.set('force', '1');
      // Either way the board's settings go on the query. The module goes only with a
      // build: the carried image is picked by the module the app has for the board.
      if (o.embedded === 'bench' && o.module) q.set('module', o.module);
      if (o.embedded === 'built' || o.embedded === 'flight') {
        const keys = [['module', o.module], ['csid', o.csid], ['sf', o.sf], ['dbm', o.dbm], ['log', o.log], ['mhz', o.mhz],
          ['downlink', o.downlink], ['cr', o.cr], ['headers', o.headers], ['grid', o.grid], ['bw', o.bw], ['hop', o.hop], ['devoff', o.devoff], ['slotboards', o.slotboards], ['slotms', o.slotms]];
        // One rate per slot, ground transmit, air transmit, ground log, air log: fixed0..3 in
        // ms, follow0..3 as 0 or 1, soc0..3 the thresholds and socms0..3 the intervals, comma
        // separated. parkms is the parked wake interval and parkgps the wakes per GPS search, and
        // airmins, fixfirsts, fixmores and parkfixs the four times in seconds, 0 for the firmware's
        // own. layout says which block they are for.
        keys.push(['layout', o.layout], ['parkms', o.parkms], ['parkgps', o.parkgps],
          ['airmins', o.airmins], ['fixfirsts', o.fixfirsts], ['fixmores', o.fixmores], ['parkfixs', o.parkfixs]);
        for (let p = 0; p < 4; p++) {
          for (const k of ['fixed', 'follow', 'soc', 'socms']) keys.push([k + p, o[k + p]]);
        }
        for (const [key, value] of keys) {
          if (value !== null && value !== undefined && value !== '') q.set(key, String(value));
        }
      }
      const r = await fetch('/api/chip/flash?' + q.toString(), { method: 'POST', body: o.bytes || null });
      const j = await answered(r);
      if (!j.ok) throw new Error(j.error || 'HTTP ' + r.status);
      return j;
    }

    // sends R, the bench toggles its radio
    async benchRadio(port) {
      const j = await answered(await fetch('/api/bench/radio?' + new URLSearchParams({ port }), { method: 'POST' }));
      if (!j.ok) throw new Error(j.error || 'the board was not told');
      return j;
    }

    // one command line to the bench, the app adds the newline
    async benchSend(port, line) {
      const j = await answered(await fetch('/api/bench/send?' + new URLSearchParams({ port, line }), { method: 'POST' }));
      if (!j.ok) throw new Error(j.error || 'the board was not told');
      return j;
    }

    // Asked for rather than pushed, like pullState.
    async chipJob() {
      return answered(await fetch('/api/chip/job'));
    }

    // The powers and spreading factors the flight software accepts, written by its build.
    async radio() {
      return answered(await fetch('/api/radio'));
    }

    async health() {
      return answered(await fetch('/api/health'));
    }

    async fsw() {
      return answered(await fetch('/api/fsw'));
    }

    // The two LR-FHSS presets the app keeps, and the two saved again, as the lines of their file.
    async presets() {
      return answered(await fetch('/api/presets'));
    }

    async savePresets(lines) {
      const j = await answered(await fetch('/api/presets', { method: 'POST', body: lines }));
      if (!j.ok) throw new Error(j.error || 'the app did not save them');
      return j;
    }

    // Every pull folder, newest first, the ones that read nothing too.
    async pulls() {
      const r = await fetch('/api/pulls');
      if (!r.ok) throw new Error('HTTP ' + r.status);
      return (await r.json()).pulls || [];
    }

    // What the app reads off a pull's dump.txt or a log, by its name from the data folder down.
    async check(name) {
      const r = await fetch('/api/check/' + String(name).split('/').map(encodeURIComponent).join('/'));
      if (!r.ok) throw new Error((await r.json().catch(() => ({}))).error || 'HTTP ' + r.status);
      return r.json();
    }

    // A pull's report.json, by the name logs() gives the pull's folder.
    async report(name) {
      const r = await fetch('/api/log/' + String(name).split('/').map(encodeURIComponent).join('/'));
      if (!r.ok) throw new Error('HTTP ' + r.status);
      return r.json();
    }

    async rotateLog() {
      const r = await fetch('/api/log/rotate', { method: 'POST' });
      const j = await r.json().catch(() => ({ ok: false }));
      if (!j.ok) throw new Error(j.error || 'HTTP ' + r.status);
      await this.refresh();
      return j;
    }

    async setSf(key, sf) {
      const r = await fetch('/api/receiver/' + key + '/config', {
        method: 'POST',
        body: JSON.stringify({ sf: Number(sf) }),
      });
      if (!r.ok) throw new Error('receiver refused SF' + sf + ' (HTTP ' + r.status + ')');
    }

    // The T-Beam answers with its header, whose f= says whether it took it
    async setFreq(key, mhz) {
      const r = await fetch('/api/receiver/' + key + '/config', {
        method: 'POST',
        body: JSON.stringify({ freq: Number(mhz) }),
      });
      if (!r.ok) throw new Error((await r.json().catch(() => ({}))).error || 'HTTP ' + r.status);
    }
  }

  function makeHub(o) { return new NativeHub(o); }

  return { NativeHub, makeHub };
});
