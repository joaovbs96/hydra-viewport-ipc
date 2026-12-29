'use strict';
// Shared pictures on Linux: share.js, main.js and the add-on with files in place of dma-bufs, which also works on macOS. Needs the
// build of the surface and electron/native/build.sh --test, else most tests are skipped. Nothing here needs a graphics card.
const test = require('node:test');
const assert = require('node:assert/strict');
const cp = require('node:child_process');
const { once } = require('node:events');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { Window, assertPicture: assertShared, electron, sleep, sockets, textures, until } = require('./stand_ins.js');
const { SurfaceHost } = require('../../electron/main.js');
const share = require('../../electron/share.js');
const wire = require('../../electron/wire.js');

const ADDON = path.join(__dirname, '../../electron/native/build/share_files.node');
const PRODUCER = process.env.HVP_TEST_PRODUCER || path.join(__dirname, '../../build/test_producer');
const PYTHON = process.platform !== 'win32' && cp.spawnSync('python3', ['-c', 'import socket; socket.send_fds']).status === 0;
const real = { skip: !(fs.existsSync(ADDON) && fs.existsSync(PRODUCER)) };
const withPython = { skip: real.skip || !PYTHON };
const POOL = 1, FENCE = 2;  // kinds of messages
const isOpen = (fd) => { try { fs.fstatSync(fd); return true; } catch { return false; } };

// ------------------------------------------------------------------ without the add-on
test('the render node is that of the card that draws the page', (t) => {
  const folder = fs.mkdtempSync(path.join(os.tmpdir(), 'hvp-drm-'));
  t.after(() => fs.rmSync(folder, { recursive: true, force: true }));
  const add = (name, vendor) => {
    fs.mkdirSync(path.join(folder, name, 'device'), { recursive: true });
    fs.writeFileSync(path.join(folder, name, 'device/vendor'), `${vendor}\n`);
  };
  add('card0', '0x10de');
  add('renderD128', '0x8086');
  add('renderD129', '0x10de');
  fs.mkdirSync(path.join(folder, 'renderD130'));  // says nothing
  const nvidia = 'ANGLE (NVIDIA Corporation, NVIDIA GeForce RTX 4090/PCIe/SSE2, OpenGL ES 3.2)';
  const intel = 'ANGLE (Intel, Mesa Intel(R) Iris(R) Xe Graphics (ADL GT2), OpenGL ES 3.2)';
  const both = ['/dev/dri/renderD128', '/dev/dri/renderD129'];
  assert.equal(share.renderNode(nvidia, both, folder), '/dev/dri/renderD129');
  assert.equal(share.renderNode(intel, both, folder), '/dev/dri/renderD128');
  assert.equal(share.renderNode(nvidia, [], folder), '/dev/dri/renderD129', 'the only one, whatever is open');
  assert.throws(() => share.renderNode('ANGLE (AMD, AMD Radeon RX 7600, OpenGL ES 3.2)', both, folder), /^Error: 0 graphics cards/);
  for (const other of ['', 'ANGLE (Google, Vulkan 1.3.0 (SwiftShader Device), SwiftShader driver)', 'ANGLE (constructor, x)']) {
    assert.throws(() => share.renderNode(other, both, folder), /graphics card is not known/);
  }
  add('renderD131', '0x10de');
  assert.equal(share.renderNode(nvidia, both, folder), '/dev/dri/renderD129', 'the open one of two');
  assert.throws(() => share.renderNode(nvidia, [], folder), /^Error: 0 graphics cards/);
  assert.throws(() => share.renderNode(nvidia, [...both, '/dev/dri/renderD131'], folder), /^Error: 2 graphics cards/);
});

test('the open render nodes of a process', { skip: process.platform === 'win32' }, (t) => {  // reads links as /proc has them
  const folder = fs.mkdtempSync(path.join(os.tmpdir(), 'hvp-proc-'));
  t.after(() => fs.rmSync(folder, { recursive: true, force: true }));
  fs.mkdirSync(path.join(folder, '7/fd'), { recursive: true });
  const files = ['/dev/null', '/dev/dri/renderD129', '/dev/dri/card1', '/dev/dri/renderD128', '/dev/dri/renderD129', 'socket:[1]'];
  for (const [fd, target] of files.entries()) fs.symlinkSync(target, path.join(folder, '7/fd', String(fd)));
  fs.writeFileSync(path.join(folder, '7/fd/9'), '');  // no link: as one that was closed in between
  assert.deepEqual(share.openNodes(7, folder).sort(), ['/dev/dri/renderD128', '/dev/dri/renderD129']);
  assert.deepEqual(share.openNodes(8, folder), []);
});

test('the driver is asked again after an error, and not while it is still busy', async (t) => {
  const answers = [];
  const native = { formats: (_node, callback) => answers.push(callback) };
  const ask = () => share.importTarget(native, '/dev/dri/busy');
  const failed = ask();
  answers[0]('no driver');
  await assert.rejects(failed, /no driver/);
  t.mock.timers.enable({ apis: ['setTimeout'] });
  const slow = ask();
  t.mock.timers.tick(5000);
  await assert.rejects(slow, /the driver of .* does not answer/);
  const next = ask();
  assert.equal(answers.length, 2);
  answers[1]('', ['any']);
  assert.deepEqual([await next, await ask(), answers.length], [{ node: '/dev/dri/busy', formats: ['any'] }, { node: '/dev/dri/busy', formats: ['any'] }, 2]);
});

test('a pool becomes what Electron takes, and a wrong one is given back', { skip: process.platform === 'win32' }, (t) => {
  const freed = [];
  let size = 0;
  const native = { open: () => 'channel', free: (held) => freed.push(held),
    take: (_channel, _pid, _gen, count) => Array.from({ length: count }, (_, i) => ({ fd: 20 + i, size, held: i })) };
  const formats = [0n, 0x300000000606010n].map((modifier) => ({ fourcc: 0x34325241, modifier }));
  const channel = new share.DmabufChannel(native, { node: '', formats });
  t.after(() => channel.close());
  const announced = { gen: 1, w: 64, h: 48, format: 'bgra', fourcc: 0x34325241, modifier: '0', buffers: [{ stride: 256, offset: 64 }] };
  const take = (more) => channel.take(7, { ...announced, ...more });
  const plane = { fd: 20, stride: 256, offset: 64, size: 256 * 48 };
  const handle = (more, modifier) => ({ nativePixmap: { planes: [{ ...plane, ...more }], modifier, supportsZeroCopyWebGpuImport: false } });
  assert.deepEqual(take()[0].handle, handle({}, '0'));
  size = 20000;
  assert.deepEqual(take()[0].handle, handle({ size: 20000 - 64 }, '0'));
  // Tiles need not have the size of rows.
  assert.deepEqual(take({ modifier: '300000000606010', h: 1000 })[0].handle, handle({ size: 20000 - 64 }, '216172782120099856'));
  assert.deepEqual(freed, []);
  const wrong = [{ fourcc: 0x34324241 }, { format: 'other' }, { modifier: 'x' }, { h: 1000 }, { w: 65 }, { modifier: '300000000606011' }];
  const tiled = { modifier: '300000000606010' };
  for (const side of [NaN, null, '64', 0, -1, 1.5, 16385]) wrong.push({ ...tiled, w: side }, { ...tiled, h: side });
  for (const stride of [NaN, undefined, 0, -256, 2 ** 32]) wrong.push({ ...tiled, buffers: [{ stride, offset: 0 }] });
  for (const offset of [NaN, undefined, -64, 20000]) wrong.push({ ...tiled, buffers: [{ stride: 256, offset }] });
  for (const more of wrong) assert.throws(() => take(more), JSON.stringify(more));
  assert.deepEqual(freed, wrong.map(() => 0));
});

// ------------------------------------------------------------------ the test producer
async function openFiles() {
  const native = require(ADDON);
  return new share.DmabufChannel(native, await share.importTarget(native, '/dev/dri/test'));
}

function open(t, args = [], openChannel = openFiles) {
  t.mock.method(share, 'open', openChannel);
  const window = new Window(), lines = [];
  const host = new SurfaceHost({ webContents: window, producerPath: PRODUCER, producerArgs: ['--share-files', ...args], restartDelaysMs: [10],
    log: (...text) => lines.push(text.join(' ')) });
  Object.assign(host, { canShare: true, mode: 'texture' });
  const element = window.element({ width: 320, height: 200 });
  t.after(async () => {
    await host.stop();
    await until(() => !textures.size);
    assert.deepEqual(sockets(), []);
  });
  return { window, host, element, lines };
}

function read(fd, width, height) {
  const { stride, offset, modifier } = electron.pixmaps.get(fd);
  assert.equal(modifier, '0');
  return Buffer.concat(Array.from({ length: height }, (_, y) => {
    const row = Buffer.alloc(4 * width);
    fs.readSync(fd, row, 0, row.length, offset + y * stride);
    return row;
  }));
}
const assertPicture = (all, width, height) => assertShared(all, width, height, read);

for (const args of [[], ['--fence']]) {
  test(`the pictures of the test producer arrive${args.length ? ', with fences' : ''}`, real, async (t) => {
    const all = open(t, args);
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

    element.setView({ width: 250, height: 150, dpr: 1 });
    for (let i = 0; i < 60; i++) element.setView({ width: 251 + i, height: 150, dpr: 1 });
    await assertPicture(all, 310, 150);

    const { child } = host.run;
    await host.stop();
    assert.deepEqual([child.exitCode, child.signalCode], [0, null]);
  });
}

test('the end of the app leaves no folder, also when no picture has come', real, async (t) => {
  const { host } = open(t, ['--fail-pool', '1']);
  await until(() => host.run?.channel && host.run.child);
  const { child } = host.run;
  assert.ok(sockets().length);
  electron.app.emit('will-quit');
  assert.deepEqual(sockets(), []);
  await until(() => child.exitCode !== null);
});

test('nothing stays open after many starts and sizes', real, async (t) => {
  const run = async () => {
    const all = open(t, ['--fence']);
    await assertPicture(all, 320, 200);
    all.element.setView({ width: 640, height: 400, dpr: 1 });
    await assertPicture(all, 640, 400);
    await all.host.stop();
    await until(() => !textures.size);
    await sleep(20);
  };
  const count = () => fs.readdirSync('/dev/fd').length;
  await run();
  const before = count();
  for (let i = 0; i < 10; i++) await run();
  assert.ok(count() <= before + 2, `${before} descriptors, then ${count()}`);
});

test('a pool that the producer cannot make ends in CPU frames', real, async (t) => {
  const failing = open(t, ['--fail-pool', '2']);
  await assertPicture(failing, 320, 200);
  failing.element.setView({ width: 200, height: 100, dpr: 1 });
  await until(() => failing.host.mode === 'cpu');
  assert.equal(failing.host.fallbackReason, 'no-textures: no pictures, as asked');
});

test('a producer on another graphics card sends CPU frames', real, async (t) => {
  const other = open(t, [], async () => new share.DmabufChannel(require(ADDON), { node: '/dev/dri/other', formats: [{ fourcc: 0x34325241, modifier: 0n }] }));
  await until(() => other.host.mode === 'cpu');
  assert.match(other.host.fallbackReason, /^no-textures: the app draws on another graphics card/);
  await other.window.drawNext(other.element);
  assert.equal(other.element.frames.at(-1).mode, 'cpu');
});

test('the status says why there is no way for the pictures', real, async (t) => {
  const { window, host, element } = open(t, [], async () => { throw new Error('no answer'); });
  await window.drawNext(element);
  assert.deepEqual([host.mode, host.fallbackReason, element.frames.at(-1).mode], ['cpu', 'no-textures: Error: no answer', 'cpu']);
});

test('a fence that does not come, or does not end, gives the slot back and ends in CPU frames', real, async (t) => {
  for (const [takeFence, reason] of [
    [() => { throw new Error('none'); }, 'import-error: Error: none'],
    [() => ({ wait: async () => 'too slow', release() {} }), 'import-error: too slow'],
    [() => ({ wait: async () => { throw new Error('broken'); }, release() {} }), 'import-error: Error: broken'],
  ]) {
    const { window, host, element } = open(t, ['--fence'], async () => Object.assign(await openFiles(), { takeFence }));
    const released = t.mock.method(wire, 'release');
    await until(() => host.mode === 'cpu');
    assert.equal(host.fallbackReason, reason);
    assert.ok(released.mock.callCount() >= 1);
    released.mock.restore();
    do await window.drawNext(element); while (element.frames.at(-1).mode !== 'cpu');
    await host.stop();
  }
});

test('a few pictures that are late are left out, and the next ones are shared again', real, async (t) => {
  let late = 4, waits = 0;
  const { window, host, element } = open(t, ['--fence'], async () => {
    const channel = await openFiles();
    const takeFence = channel.takeFence.bind(channel);
    return Object.assign(channel, { takeFence: (...args) => {
      const fence = takeFence(...args);
      return { ...fence, wait: async (ms) => { waits++; if (!late) return fence.wait(ms); late--; fence.release(); return 'too slow'; } };
    } });
  });
  await window.drawNext(element);
  assert.deepEqual([late, host.mode, host.fallbackReason, element.frames.at(-1).mode], [0, 'texture', '', 'texture']);
  assert.ok(waits >= 5);
  late = 4;  // counted from zero again
  await until(() => { window.refresh(); return !late; });
  await window.drawNext(element);
  assert.equal(host.mode, 'texture');
});

test('a frame that cannot be shown gives its slot back and does not stop the next ones', real, async (t) => {
  const { window, host, element, lines } = open(t, ['--fence']);
  await window.drawNext(element);
  const release = t.mock.method(wire, 'release');
  let gone;
  t.mock.method(host, 'showFrame', (frame) => { gone = frame; throw new Error('no page'); }, { times: 1 });
  await until(() => lines.some((line) => /^frame \d+: Error: no page$/.test(line)));
  assert.ok(release.mock.calls.some(({ arguments: [gen, slot] }) => gen === gone.gen && slot === gone.slot));
  await window.drawNext(element);
  await window.drawNext(element);
  assert.equal(host.mode, 'texture');
});

test('frames keep their order while one waits for its fence', real, async (t) => {
  const ends = [];
  const { host } = open(t, ['--fence'], async () => Object.assign(await openFiles(), {
    takeFence: () => ({ wait: () => new Promise((resolve) => { ends.push(resolve); }), release() {} }) }));
  const shown = t.mock.method(host, 'showFrame');
  await until(() => host.run?.waiting >= 2 && ends.length === 1);
  host.onFrame(host.run, { gen: 999, slot: 0, seq: 1e6 });  // without a fence: of no pool, so that it goes back
  assert.equal(shown.mock.callCount(), 0);
  while (shown.mock.calls.at(-1)?.arguments[0].seq !== 1e6) { ends.splice(0).forEach((end) => end('')); await sleep(1); }
  const numbers = shown.mock.calls.map(({ arguments: [{ seq }] }) => seq);
  assert.deepEqual(numbers, numbers.toSorted((a, b) => a - b));
  // Then let everything through.
  const timer = setInterval(() => ends.splice(0).forEach((end) => end('')), 1);
  t.after(() => clearInterval(timer));
});

// ------------------------------------------------------------------ any messages
async function receive(t, messages) {
  const native = require(ADDON);
  const folder = share.makeFolder();
  t.after(() => fs.rmSync(folder, { recursive: true, force: true }));
  const socket = path.join(folder, 'p');
  const channel = native.open(socket);
  const child = cp.spawn('python3', ['-I', path.join(__dirname, 'send_handles.py'), socket, JSON.stringify(messages)], { stdio: ['pipe', 'pipe', 'inherit'] });
  t.after(() => { child.stdin.end(); native.free(channel); });
  await once(child.stdout, 'data');
  return { native, channel, child, pid: child.pid };
}

test('descriptors of earlier pools and frames are left out and closed', withPython, async (t) => {
  const open = () => fs.readdirSync('/dev/fd').length;
  const { native, channel, pid } = await receive(t, [[POOL, 1, 2, 2], [FENCE, 1, 5, 1], [POOL, 2, 3, 3], [FENCE, 2, 6, 1], [FENCE, 2, 7, 1], [POOL, 3, 1, 1]]);
  const before = open();
  const pictures = native.take(channel, pid, 2, 3);
  assert.equal(open(), before + 3);
  assert.deepEqual(pictures.map(({ fd, size }) => [isOpen(fd), size]), Array(3).fill([true, 7]));
  const fence = native.takeFence(channel, pid, 2, 7);
  native.free(fence);
  native.free(fence);
  assert.throws(() => native.wait(fence, 1, () => {}), /gone/);
  native.free(pictures[0].held);
  assert.deepEqual(pictures.map(({ fd }) => isOpen(fd)), [false, true, true]);
  native.free(channel);
  assert.deepEqual(pictures.map(({ fd }) => isOpen(fd)), [false, true, true], 'the pictures stay without the channel');
  for (const { held } of pictures) native.free(held);
  assert.throws(() => native.take(channel, pid, 3, 1), /closed/);
});

test('whatever is wrong ends the sharing', withPython, async (t) => {
  const cases = [
    [[[POOL, 2, 1, 1]], /a later message/],
    [[[POOL, 1, 2, 1]], /1 descriptors, not 1/],
    [[[POOL, 1, 1, 0]], /0 descriptors, not 1/],
    [[[POOL, 1, 1, 2]], /2 descriptors, not 1/],
    [[[3, 1, 1, 1]], /unknown kind/],
    [['short'], /cut short/],
    [[[FENCE, 1, 1, 1]], /a later message/],
    [[], /did not come/],
  ];
  for (const [messages, reason] of cases) {
    const { native, channel, pid } = await receive(t, messages);
    assert.throws(() => native.take(channel, pid, 1, 1), reason, JSON.stringify(messages));
    assert.throws(() => native.take(channel, pid, 1, 1), /the socket for the pictures is closed/);
  }
  const gone = await receive(t, []);
  gone.child.stdin.end();
  await once(gone.child, 'exit');
  assert.throws(() => gone.native.take(gone.channel, gone.pid, 1, 1), /closed the socket|did not connect/);
  const other = await receive(t, [[POOL, 1, 1, 1]]);
  assert.throws(() => other.native.take(other.channel, process.pid, 1, 1), /did not connect/);
});

test('a fence is waited for on another thread, with a limit', withPython, async (t) => {
  const { native, channel, pid } = await receive(t, [[POOL, 1, 1, 1], [FENCE, 1, 1, 1], [FENCE, 1, 2, -1]]);
  native.free(native.take(channel, pid, 1, 1)[0].held);
  const wait = (fence, ms) => new Promise((resolve) => { native.wait(fence, ms, resolve); });
  assert.equal(await wait(native.takeFence(channel, pid, 1, 1), 1000), '');  // a file is always ready
  let turns = 0;
  const timer = setInterval(() => turns++, 5);
  assert.equal(await wait(native.takeFence(channel, pid, 1, 2), 100), 'a picture was not finished in time');
  clearInterval(timer);
  assert.ok(turns > 3, 'this thread went on');
});
