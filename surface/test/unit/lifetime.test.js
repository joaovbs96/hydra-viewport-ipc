'use strict';
// How main.js starts, restarts and ends a producer: with stand-ins for Electron, and with processes that draw nothing.
const test = require('node:test');
const assert = require('node:assert/strict');
const cp = require('node:child_process');
const fs = require('node:fs');
const path = require('node:path');
const { Window, electron, sleep, sockets, until } = require('./stand_ins.js');
const { SurfaceHost } = require('../../electron/main.js');

const FAKE = path.join(__dirname, 'fake_producer.js');
const MISSING = path.join(__dirname, 'missing.exe');
const VIEW = { width: 8, height: 8, dpr: 1 };
// A stand-in that never answers is killed soon.
const SHORT = { shutdownLimitsMs: { answer: 1, renderer: 1, step: 1, exit: 1 }, forceAfterMs: 100 };

function make(t, mode, options) {
  const window = new Window();
  const host = new SurfaceHost({ webContents: window, producerPath: process.execPath, producerArgs: [FAKE, mode],
    restartDelaysMs: [10], log: () => {}, ...options });
  host.states = [];
  host.on('state', (state) => host.states.push(state));
  host.on('failed', (failure) => { host.gaveUp = failure; });
  host.starts = () => host.states.filter((state) => state === 'starting').length;
  host.statuses = [];
  window.send = (_channel, _page, name, status) => { if (name === 'status') host.statuses.push(status); };
  t.after(() => host.stop());
  return host;
}
const show = (host, visible = true) => host.attach('page', VIEW, visible);
async function failed(host) {
  await until(() => host.gaveUp);
  return host.gaveUp;
}
const framed = (host) => until(() => host.run && host.run.framed);

function assertReleased(host) {
  assert.deepEqual([host.run, host.pool], [null, null]);
  assert.deepEqual(sockets(), []);
}

test('a producer that crashes at the start is restarted maxRestarts times, then the host gives up', async (t) => {
  const h = make(t, 'crash', { maxRestarts: 2 });
  show(h);
  const f = await failed(h);
  assert.deepEqual(f, { reason: 'exited', exitCode: 7, signal: null, detail: '', failures: 3 });
  assert.equal(h.starts(), 3);
  assertReleased(h);
  assert.deepEqual([h.statuses.at(-1).state, h.statuses.at(-1).failure], ['failed', f]);
  await sleep(100);
  assert.equal(h.starts(), 3, 'no start after giving up');
});

test('by default there are two new starts, after 250 ms and after 1 s', async (t) => {
  const window = new Window(), waits = [];
  window.send = (_channel, _page, _name, { inMs }) => { if (inMs) waits.push(inMs); };
  const h = new SurfaceHost({ webContents: window, producerPath: process.execPath, producerArgs: [FAKE, 'crash'], log: () => {} });
  t.after(() => h.stop());
  show(h);
  await until(() => h.state === 'failed');
  assert.deepEqual([waits, h.failures], [[250, 1000], 3]);
});

test('a number that the producer does not take is refused when the host is made', (t) => {
  const window = new Window();
  const make = (options) => new SurfaceHost({ webContents: window, producerPath: MISSING, log: () => {}, ...options });
  for (const poolSize of [2.5, 1, 17, -1, NaN, '6', null]) assert.throws(() => make({ poolSize }), /^RangeError: poolSize must be/);
  for (const answer of [1.5, -1, 2 ** 32, Infinity, '1', undefined]) {
    assert.throws(() => make({ shutdownLimitsMs: { answer } }), /^RangeError: shutdownLimitsMs\.answer must be/);
  }
  for (const shutdownLimitsMs of [null, 1000]) {
    assert.throws(() => make({ shutdownLimitsMs }), /^TypeError: shutdownLimitsMs must be an object, not/);
  }
  assert.throws(() => make({ shutdownLimitsMs: { anwser: 1000 } }), /^RangeError: shutdownLimitsMs has no "anwser", only answer,/);
  // The refused ones left no host for this viewport behind.
  const host = make({ poolSize: 16, shutdownLimitsMs: { answer: 0, renderer: 0, step: 0, exit: 2 ** 32 - 1 } });
  t.after(() => host.stop());
});

test('a missing program fails at once', async (t) => {
  const h = make(t, 'crash', { producerPath: MISSING });
  show(h);
  const f = await failed(h);
  assert.equal(f.reason, 'spawn-error');
  assert.match(f.detail, /ENOENT/);
  assert.equal(h.starts(), 1);
  assertReleased(h);
});

test('a producer runs in its own folder; a name alone is looked for on the PATH', async (t) => {
  const { execPath } = process, folder = path.dirname(execPath), env = { ...process.env, PATH: folder };
  const programs = [[execPath, folder], [path.relative('', execPath), folder], [path.basename(execPath), process.cwd()]];
  for (const [producerPath, expected] of programs) {
    const lines = [];
    const h = make(t, 'frames', { producerPath, env, log: (...text) => lines.push(text.join(' ')) });
    show(h);
    const printed = () => lines.find((line) => line.startsWith('producer: '));
    await until(printed);
    assert.equal(printed(), `producer: ${expected}`);
    await h.stop();
  }
});

test('stop() does not wait for a program that never started', async (t) => {
  const h = make(t, 'crash', { producerPath: MISSING });
  const stopped = new Promise((resolve) => {
    h.spawn = (...args) => { SurfaceHost.prototype.spawn.apply(h, args); resolve(h.stop()); };
  });
  show(h);
  await stopped;
  assertReleased(h);
});

test('a file that is not a program ends in a failure, not in an exception', async (t) => {
  const h = make(t, 'crash', { producerPath: FAKE });
  show(h);
  assert.equal((await failed(h)).reason, 'spawn-error');
});

test('a pipe that cannot be made ends in a failure too', { skip: process.platform === 'win32' }, async (t) => {
  const h = make(t, 'frames');
  const { TMPDIR } = process.env;
  process.env.TMPDIR = path.join(TMPDIR, 'missing');
  try { show(h); } finally { process.env.TMPDIR = TMPDIR; }
  const f = await failed(h);
  assert.equal(f.reason, 'pipe-error');
  assert.match(f.detail, /ENOENT/);
});

test('another version of the protocol fails at once', async (t) => {
  const h = make(t, 'old-protocol');
  show(h);
  assert.equal((await failed(h)).reason, 'protocol-mismatch');
  assert.equal(h.starts(), 1);
});

test('a producer that never connects is ended and started again', async (t) => {
  const h = make(t, 'silent', { helloTimeoutMs: 300, maxRestarts: 1, ...SHORT });
  show(h);
  assert.equal((await failed(h)).reason, 'start-timeout');
  assert.equal(h.starts(), 2);
  assertReleased(h);
});

test('a producer that never sends a frame is ended, if there is a limit for that', async (t) => {
  const h = make(t, 'no-frame', { firstFrameTimeoutMs: 300, maxRestarts: 0 });
  show(h);
  assert.equal((await failed(h)).reason, 'no-frame');
  assertReleased(h);
});

test('the limit for the first frame does not run while the window is hidden, and is off by default', async (t) => {
  const h = make(t, 'no-frame', { firstFrameTimeoutMs: 5000 });
  show(h, false);
  await until(() => h.state === 'running');
  h.tick(60000);
  assert.equal(h.run.endReason, '');
  h.setPageVisible(true);
  h.tick(4000);
  assert.equal(h.run.endReason, '');
  h.tick(1000);
  assert.equal(h.run.endReason, 'no-frame');
  const other = make(t, 'no-frame');
  show(other);
  await until(() => other.state === 'running');
  other.tick(1e9);
  assert.equal(other.run.endReason, '');
});

test('a slow start inside the limit is no failure, and the limit for the first frame starts at the hello', async (t) => {
  const h = make(t, 'no-frame', { helloTimeoutMs: 60000, firstFrameTimeoutMs: 60000 });
  show(h);
  h.tick(50000);
  await until(() => h.state === 'running');
  h.tick(50000);
  assert.deepEqual([h.run.endReason, h.failures], ['', 0]);
});

test('a long healthy run resets the count, a short one does not', async (t) => {
  const h = make(t, 'frames', { healthyMs: 100000 });
  show(h);
  await framed(h);
  h.run.child.kill();
  await until(() => h.starts() === 2);
  await framed(h);
  assert.equal(h.failures, 1);
  h.tick(50000);
  assert.equal(h.failures, 1);
  h.tick(60000);
  assert.equal(h.failures, 0);
});

test('crashes after a few frames reach the limit as well', async (t) => {
  const h = make(t, 'frames-crash', { maxRestarts: 1 });
  show(h);
  assert.deepEqual([(await failed(h)).exitCode, h.starts()], [9, 2]);
});

test('restart() after giving up starts from zero, and while running it is no failure', async (t) => {
  const h = make(t, 'crash', { maxRestarts: 0 });
  show(h);
  await failed(h);
  h.options.producerArgs = [FAKE, 'frames'];
  h.restart();
  await framed(h);
  assert.deepEqual([h.state, h.status().failure], ['running', null]);
  const first = h.run;
  h.restart();
  await until(() => h.run && h.run !== first && h.state === 'running');
  assert.equal(h.failures, 0);
});

test('stop() during the wait for a restart starts nothing more', async (t) => {
  const h = make(t, 'crash', { restartDelaysMs: [100] });
  show(h);
  await until(() => h.state === 'restarting');
  await h.stop();
  await sleep(200);
  assert.deepEqual([h.starts(), h.state], [1, 'stopped']);
  assertReleased(h);
});

test('a window that closes ends its producer', async (t) => {
  for (const [mode, state] of [['crash', 'restarting'], ['frames', 'running']]) {
    const h = make(t, mode, { restartDelaysMs: [100] });
    show(h);
    await until(() => h.state === state);
    h.webContents.destroy();
    await until(() => h.state === 'stopped');
    await sleep(200);
    assert.equal(h.starts(), 1);
    assertReleased(h);
  }
});

test('stop() right after the start leaves no process and no socket', async (t) => {
  const h = make(t, 'frames');
  show(h);
  await h.stop();
  await until(() => !sockets().length);
  await sleep(100);
  assertReleased(h);
  assert.equal(h.starts(), 1);
});

test('stop() waits for a producer that finishes its work, and does not kill it', async (t) => {
  const h = make(t, 'slow-end');
  show(h);
  await framed(h);
  const { child } = h.run;
  await Promise.all([h.stop(), h.stop()]);
  assert.deepEqual([child.exitCode, child.signalCode], [0, null]);
  assertReleased(h);
});

test('restart() waits for it too, and starts no second producer beside it', async (t) => {
  const h = make(t, 'slow-end');
  show(h);
  await framed(h);
  const { run } = h;
  h.restart();
  assert.equal(h.statuses.at(-1).ending, 'restart');
  await sleep(100);
  assert.deepEqual([h.run === run, h.starts()], [true, 1]);
  await until(() => h.starts() === 2);
  assert.deepEqual([run.child.exitCode, run.child.signalCode], [0, null]);
});

test('only a producer past all its limits is killed', async (t) => {
  const lines = [];
  const shutdownLimitsMs = { answer: 2000, renderer: 1000, step: 100, exit: 500 };
  const h = make(t, 'deaf', { shutdownLimitsMs, forceAfterMs: 1000, log: (...text) => lines.push(text.join(' ')) });
  show(h);
  await framed(h);
  const { child } = h.run;
  const limits = '--hvp-answer-limit 2000 --hvp-renderer-limit 1000 --hvp-step-limit 100 --hvp-exit-limit 500';
  assert.ok(child.spawnargs.join(' ').includes(limits));
  const stopped = h.stop();
  h.tick(5000);
  assert.equal(child.killed, false);
  h.tick(100);
  await stopped;
  assert.equal(child.signalCode, 'SIGKILL');
  assert.ok(lines.some((line) => line.includes('does not end: killed')));
});

test('with a limit of 0 a producer is never killed', async (t) => {
  for (const options of [{ shutdownLimitsMs: { renderer: 0 } }, { forceAfterMs: 0 }]) {
    const h = make(t, 'deaf', options);
    show(h);
    await framed(h);
    const { child } = h.run;
    const stopped = h.stop();
    h.tick(1e9);
    assert.equal(child.killed, false);
    child.kill('SIGKILL');
    await stopped;
  }
});

test('a producer that has lost its connection and does not end is killed too', async (t) => {
  const h = make(t, 'cut', { maxRestarts: 0, ...SHORT });
  show(h);
  const f = await failed(h);
  assert.deepEqual([f.reason, f.signal], ['exited', 'SIGKILL']);
});

test('a producer that connects after its start limit is told to end', async (t) => {
  const h = make(t, 'late', { helloTimeoutMs: 100, maxRestarts: 0 });
  show(h);
  h.tick(100);
  const f = await failed(h);
  assert.deepEqual([f.reason, f.exitCode, f.signal], ['start-timeout', 0, null]);
});

test('the end of the main process leaves the producer to finish its work', async (t) => {
  const folder = fs.mkdtempSync(path.join(process.env.TMPDIR, 'end-'));
  t.after(() => fs.rmSync(folder, { recursive: true, force: true }));
  for (const how of ['exit', 'kill']) {
    const file = path.join(folder, how);
    const main = cp.fork(path.join(__dirname, 'fake_main.js'), { env: { ...process.env, TMPDIR: folder, FAKE_END_FILE: file } });
    await new Promise((resolve) => { main.once('message', resolve); });
    if (how === 'exit') main.send('exit'); else main.kill('SIGKILL');
    await new Promise((resolve) => { main.once('exit', resolve); });
    assert.equal(fs.existsSync(file), false);
    await until(() => fs.existsSync(file));
  }
});

test('two hosts count on their own', async (t) => {
  const bad = make(t, 'crash', { maxRestarts: 1 }), good = make(t, 'frames');
  show(bad);
  show(good);
  await failed(bad);
  await framed(good);
  assert.deepEqual([good.state, good.failures], ['running', 0]);
});

test('a cancelled quit keeps the producer, a real one ends it', async (t) => {
  const h = make(t, 'frames'), starting = make(t, 'late');
  show(h);
  show(starting);
  await framed(h);
  await until(() => starting.run.child);
  const { child } = h.run;
  electron.app.emit('before-quit');
  assert.equal(h.stopped, false);
  electron.app.emit('will-quit');
  assert.deepEqual(sockets(), [], 'nothing stays when the process ends here');
  await until(() => child.exitCode !== null || child.signalCode !== null);
  await sleep(50);
  assert.deepEqual([h.starts(), starting.starts()], [1, 1]);
});
