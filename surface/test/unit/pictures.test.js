'use strict';
// main.js with a channel for the producer's pictures, as on macOS: each picture is let go of exactly once, whatever happens to
// its texture. With stand-ins for Electron, for the producer and for the channel.
const test = require('node:test');
const assert = require('node:assert/strict');
const path = require('node:path');
const { Window, electron, textures, until } = require('./stand_ins.js');
const { SurfaceHost } = require('../../electron/main.js');
const share = require('../../electron/share.js');
const wire = require('../../electron/wire.js');

const SIZE = { w: 64, h: 48, bottomUp: false };
const { pool, frame, mode } = wire.FROM_PRODUCER;
const WELCOME = 101, SET_MODE = 108;
const CPU = 2, IOSURFACE = 4;

async function open(t, hello) {
  const held = new Set(), arrived = [], channels = [];  // arrived: the numbers of the pictures of each pool
  const released = [];  // the number of each picture that was let go of, and how many textures of it there still were
  const picture = (id) => {
    const ioSurface = Buffer.alloc(8);
    ioSurface.writeBigUInt64LE(BigInt(id));
    held.add(id);
    const release = () => {
      held.delete(id);
      released.push([id, [...textures].filter((texture) => texture.id === id).length]);
    };
    return { handle: { ioSurface }, release };
  };
  t.mock.method(share, 'open', () => {
    const channel = {
      closed: 0,
      spawn: (start) => start(),
      cap: IOSURFACE,
      take(pid, message) {
        assert.equal(pid, host.run.child.pid);
        const ids = arrived.shift();
        if (!ids || ids.length !== message.buffers.length) throw new Error('no pictures');
        return ids.map(picture);
      },
      close() { this.closed++; },
    };
    channels.push(channel);
    return channel;
  });
  const window = new Window();
  const host = new SurfaceHost({ webContents: window, producerPath: process.execPath,
    producerArgs: [path.join(__dirname, 'fake_producer.js'), 'scripted'], restartDelaysMs: [10], log: () => {},
    env: { ...process.env, FAKE_HELLO: JSON.stringify({ vmax: 2, capsMask: CPU | IOSURFACE, ...hello }) } });
  Object.assign(host, { canShare: true, mode: 'texture' });
  const messages = [];
  host.send = (message) => { messages.push(message); SurfaceHost.prototype.send.call(host, message); };
  // The bodies of the messages to the producer.
  const sent = (type) => messages.filter((m) => m.readUInt16LE(4) === type).map((m) => m.subarray(8));
  const tell = (type, json) => host.send(wire.app(Buffer.from(JSON.stringify({ type, json }))));
  const sendPool = (gen, ids, count = ids.length) => {
    arrived.push(ids);
    tell(pool, { gen, ...SIZE, format: 'bgra', colorSpace: 'srgb', buffers: Array(count).fill({}) });
  };
  const sendFrame = (gen, slot) => tell(frame, { gen, slot, seq: 0, ...SIZE, cs: 'srgb' });
  t.after(async () => {
    await host.stop();
    await until(() => !textures.size);
    assert.equal(held.size, 0);
    assert.equal(new Set(released.map(([id]) => id)).size, released.length, 'let go of once');
    assert.ok(channels.every((channel) => channel.closed === 1));
  });
  const element = window.element();
  await until(() => host.state === 'running');
  return { window, host, element, held, released, channels, sent, tell, sendPool, sendFrame };
}

test('both sides say that they share IOSurfaces', { skip: process.platform === 'win32' }, async (t) => {
  // hello, then the version of the welcome, its mode, its caps and the way of the frames
  const cases = [
    [{}, 2, 0, CPU | IOSURFACE, 'texture'],
    [{ vmax: 3 }, 2, 0, CPU | IOSURFACE, 'texture'],
    [{ capsMask: CPU }, 2, 1, CPU | IOSURFACE, 'cpu'],
    [{ capsMask: 3 }, 2, 1, CPU | IOSURFACE, 'cpu'],
    [{ vmax: undefined }, 1, 1, undefined, 'cpu'],
    [{ vmax: 1 }, 1, 1, undefined, 'cpu'],
  ];
  for (const [hello, version, cpu, caps, way] of cases) {
    const { host, sent } = await open(t, hello);
    const [welcome] = sent(WELCOME);
    assert.deepEqual([welcome.readUInt32LE(0), welcome[20], welcome.length > 22 ? welcome.readUInt32LE(22) : undefined, host.mode],
      [version, cpu, caps, way], JSON.stringify(hello));
    assert.equal(host.fallbackReason, way === 'cpu' ? 'no-textures' : '');
  }
});

test('each side tells the other why there are CPU frames', { skip: process.platform === 'win32' }, async (t) => {
  const { host, sent, tell } = await open(t);
  tell(mode, { mode: 'cpu', gen: 1, why: 'no memory' });
  await until(() => host.mode === 'cpu');
  assert.equal(host.fallbackReason, 'no-textures: no memory');
  host.retryTexture();
  assert.deepEqual([host.mode, sent(SET_MODE).at(-1).toString('hex')], ['texture', '00']);
  host.fallback('draw-error');
  assert.equal(sent(SET_MODE).at(-1).toString(), '\x01draw-error');
});

test('the pictures of a pool stay until the page has let go of its textures', { skip: process.platform === 'win32' }, async (t) => {
  const { window, host, element, held, released, sendPool, sendFrame } = await open(t);
  sendPool(1, [11, 12]);
  sendFrame(1, 0);
  await window.drawNext(element);
  sendFrame(1, 1);  // replaced by the next pool before it is shown
  sendPool(2, [21, 22]);
  await until(() => released.length === 2);
  assert.deepEqual(released, [[11, 0], [12, 0]]);
  sendFrame(2, 1);
  await window.drawNext(element);
  assert.deepEqual([host.mode, element.canvas.drawn, [...held]], ['texture', [11, 22], [21, 22]]);
});

test('CPU frames let go of the pictures, also of those that come later', { skip: process.platform === 'win32' }, async (t) => {
  const { host, held, channels, sendPool } = await open(t);
  sendPool(1, [11, 12]);
  await until(() => held.size === 2);
  host.fallback('test');
  assert.equal(held.size, 0);
  const take = t.mock.method(channels[0], 'take');
  sendPool(2, [21, 22]);
  await until(() => take.mock.callCount() === 1);
  assert.deepEqual([held.size, host.pool], [0, null]);
});

test('pictures that do not arrive or cannot be imported end in CPU frames', { skip: process.platform === 'win32' }, async (t) => {
  const missing = await open(t);
  missing.sendPool(1, [11], 2);
  await until(() => missing.host.mode === 'cpu');
  assert.equal(missing.host.fallbackReason, 'import-error: Error: no pictures');

  const { host, held, sendPool } = await open(t);
  const { importSharedTexture } = electron.sharedTexture.subtle;
  let imports = 0;
  t.mock.method(electron.sharedTexture.subtle, 'importSharedTexture', (info) => {
    if (++imports === 2) throw new Error('no');
    return importSharedTexture(info);
  });
  sendPool(1, [11, 12, 13]);
  await until(() => host.mode === 'cpu');
  assert.deepEqual([host.fallbackReason, held.size, textures.size], ['import-error: Error: no', 0, 0]);
});

test('after the GPU process the same pictures are imported again', { skip: process.platform === 'win32' }, async (t) => {
  const { window, host, element, held, sendPool, sendFrame } = await open(t);
  sendPool(1, [11, 12]);
  sendFrame(1, 0);
  await window.drawNext(element);
  electron.app.emit('child-process-gone', {}, { type: 'GPU' });
  await until(() => !textures.size);
  assert.deepEqual([...held], [11, 12]);
  await until(() => textures.size === 4);
  sendFrame(1, 1);
  await window.drawNext(element);
  assert.deepEqual([host.mode, element.canvas.drawn], ['texture', [11, 12]]);
});

test('a producer that dies and a window that closes leave no picture', { skip: process.platform === 'win32' }, async (t) => {
  const { window, host, held, channels, sendPool } = await open(t);
  sendPool(1, [11, 12]);
  await until(() => held.size === 2);
  host.run.child.kill();
  await until(() => channels.length === 2 && host.state === 'running');
  assert.deepEqual([held.size, channels[0].closed], [0, 1]);
  sendPool(1, [21, 22]);
  await until(() => held.size === 2);
  window.page.window.dispatchEvent(new Event('pagehide'));
  window.destroy();
  await until(() => host.state === 'stopped');
  assert.deepEqual([held.size, channels[1].closed], [0, 1]);
});
