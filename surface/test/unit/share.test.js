'use strict';
// Shared pictures on macOS: share.js with a stand-in for the add-on, then the adapter with the add-on and the test producer, which
// needs the build of the surface and electron/native/build.sh --test. Without these the second part is skipped. The producer
// draws on the processor and the pictures are read there: nothing here needs a graphics card.
const test = require('node:test');
const assert = require('node:assert/strict');
const cp = require('node:child_process');
const fs = require('node:fs');
const path = require('node:path');
const { Window, assertPicture: assertShared, sleep, textures, until } = require('./stand_ins.js');
const { SurfaceHost } = require('../../electron/main.js');
const share = require('../../electron/share.js');

const nativeFile = (name) => path.join(__dirname, '../../electron/native/build', name);
const READER = nativeFile('read_surface.node');
const PRODUCER = process.env.HVP_TEST_PRODUCER || path.join(__dirname, '../../build/test_producer');
const isBuilt = fs.existsSync(nativeFile('share.node'));
const real = { skip: !(isBuilt && fs.existsSync(READER) && fs.existsSync(PRODUCER)) };

test('without the add-on there is no channel, and nothing is logged', { skip: isBuilt }, async () => {
  assert.deepEqual([share.isAvailable(assert.fail), await share.open(assert.fail, assert.fail)], [false, null]);
});

test('IOSurfaces that are not as announced are all given back, the others as often as anyone likes', () => {
  const freed = [];
  const picture = (held, more) => ({ width: 64, height: 48, format: 'bgra', ioSurface: held, held, ...more });
  const pools = [[picture('a'), picture('b', { width: 65 })], [picture('c', { format: '' }), picture('d')], [picture('e'), picture('f')]];
  const native = { open: () => 'channel', take: (...args) => { assert.deepEqual(args, ['channel', 7, 3, 2]); return pools.shift(); },
    free: (held) => freed.push(held) };
  const channel = new share.SurfaceChannel(native);
  const take = () => channel.take(7, { gen: 3, w: 64, h: 48, format: 'bgra', buffers: [{}, {}] });
  assert.throws(take, /^Error: a picture of 65x48 bgra, not 64x48 bgra$/);
  assert.throws(take, /^Error: a picture of 64x48 unknown, not/);
  assert.deepEqual(freed, ['a', 'b', 'c', 'd']);
  const taken = take();
  assert.deepEqual(taken.map(({ handle }) => handle), [{ ioSurface: 'e' }, { ioSurface: 'f' }]);
  taken[0].release();
  assert.deepEqual(freed.slice(4), ['e']);
});

// ------------------------------------------------------------------ with the add-on
function read(id) {
  const ioSurface = Buffer.alloc(8);
  ioSurface.writeBigUInt64LE(BigInt(id));
  return require(READER).read(ioSurface);
}
const assertPicture = (all, width, height) => assertShared(all, width, height, read);

function open(t, { args = ['--share-surfaces'], ...options } = {}) {
  const window = new Window(), lines = [];
  const host = new SurfaceHost({ webContents: window, producerPath: PRODUCER, producerArgs: args, restartDelaysMs: [10],
    log: (...text) => lines.push(text.join(' ')), ...options });
  const element = window.element({ width: 320, height: 200 });
  t.after(async () => {
    await host.stop();
    await until(() => !textures.size);
  });
  return { window, host, element, lines };
}

test('the pictures of the test producer arrive, also after a new size, a crash and CPU frames', real, async (t) => {
  const all = open(t);
  const { window, host, element } = all;
  for (let i = 0; i < 20; i++) await assertPicture(all, 320, 200);
  for (const [width, height] of [[200, 160], [333, 201], [640, 400]]) {
    element.setView({ width, height, dpr: 1 });
    for (let i = 0; i < 5; i++) await assertPicture(all, width, height);
  }
  const first = host.run;
  first.child.kill('SIGKILL');
  await until(() => host.run && host.run !== first);
  await assertPicture(all, 640, 400);

  host.fallback('any');
  do await window.drawNext(element); while (element.frames.at(-1).mode !== 'cpu');
  host.retryTexture();
  do await window.drawNext(element); while (element.frames.at(-1).mode !== 'texture');
  await assertPicture(all, 640, 400);

  const { child } = host.run;
  await host.stop();
  assert.deepEqual([child.exitCode, child.signalCode], [0, null]);
});

test('many sizes in a row, faster than the page takes them', real, async (t) => {
  const all = open(t);
  await assertPicture(all, 320, 200);
  for (let i = 0; i < 100; i++) {
    all.element.setView({ width: 100 + i, height: 100, dpr: 1 });
    if (i % 10 === 0) await sleep(10);
  }
  await assertPicture(all, 199, 100);
});

test('a producer that shares nothing, or may not, sends CPU frames', real, async (t) => {
  const cases = [
    [{ args: [] }, 'no-textures'],
    [{ env: { ...process.env, HVP_FRAMES: 'cpu' } }, 'no-textures'],
    [{ forceCpu: true }, ''],
  ];
  for (const [options, reason] of cases) {
    const { window, host, element } = open(t, options);
    await window.drawNext(element);
    assert.deepEqual([element.frames.at(-1).mode, host.fallbackReason], ['cpu', reason]);
    await host.stop();
  }
});

test('only the producer of this start gets the port', real, async (t) => {
  const { window, host, element } = open(t);
  await window.drawNext(element);
  const { open: openChannel } = share;
  // The next producer starts without a channel, as any other program that the app starts.
  t.mock.method(share, 'open', async (...args) => { const channel = await openChannel(...args); channel.spawn = (start) => start(); return channel; });
  host.restart();
  await until(() => host.fallbackReason);
  assert.equal(host.fallbackReason, 'no-textures');
});

test('nothing stays behind after many starts and sizes', real, async (t) => {
  const look = (program) => cp.execFileSync(program, ['-p', String(process.pid)], { stdio: ['ignore', 'pipe', 'ignore'] }).toString();
  const ports = () => look('/usr/bin/lsmp').split('\n').length;
  const surfaces = () => Number(/(\d+) +IOSurface/.exec(look('/usr/bin/footprint'))?.[1] || 0);  // regions of memory
  try { ports(); surfaces(); } catch { t.skip('the system does not show this process'); return; }
  const run = async () => {
    const all = open(t);
    await assertPicture(all, 320, 200);
    all.element.setView({ width: 640, height: 400, dpr: 1 });
    await assertPicture(all, 640, 400);
    await all.host.stop();
    await until(() => !textures.size);
  };
  for (let i = 0; i < 3; i++) await run();
  const portsBefore = ports(), surfacesBefore = surfaces();
  for (let i = 0; i < 15; i++) await run();
  assert.ok(ports() < portsBefore + 8, `${portsBefore} ports, then ${ports()}`);
  assert.ok(surfaces() < surfacesBefore + 8, `${surfacesBefore} surfaces, then ${surfaces()}`);
});
