'use strict';
// main.js and preload.js together: how frames and messages go from the producer to the page and back. With stand-ins for
// Electron and for the producer.
const test = require('node:test');
const assert = require('node:assert/strict');
const { EventEmitter } = require('node:events');
const path = require('node:path');
const { Window, electron, sleep, textures, until } = require('./stand_ins.js');
const { SurfaceHost } = require('../../electron/main.js');
const share = require('../../electron/share.js');
const wire = require('../../electron/wire.js');

const RELEASE = 102, INPUT = 103, RESIZE = 104, VISIBILITY = 105, READY = 106, APP = 107, SET_MODE = 108;
const HIDDEN = '00', SHOWN = '01', TEXTURES = '00', ROWS = '01';

// A host whose producer sends what the test says, with shared textures as on Windows or without them.
function makeHost(t, window, { shared = true, openChannel = () => null, ...options } = {}) {
  t.mock.method(share, 'open', openChannel);
  const host = new SurfaceHost({ webContents: window, producerPath: process.execPath,
    producerArgs: [path.join(__dirname, 'fake_producer.js'), 'scripted'], restartDelaysMs: [10], log: () => {}, ...options });
  Object.assign(host, { canShare: shared, mode: shared ? 'texture' : 'cpu' });
  host.messages = [];
  host.send = (message) => { host.messages.push(message); SurfaceHost.prototype.send.call(host, message); };
  // The bodies of the messages to the producer since open().
  host.sent = (type) => host.messages.filter((m) => m.readUInt16LE(4) === type).map((m) => m.toString('hex', 8));
  t.after(async () => {
    await host.stop();
    await until(() => !textures.size);
  });
  return host;
}

async function open(t, options, look) {
  const window = new Window();
  const host = makeHost(t, window, options);
  const element = window.element(look);
  await isRunning(element);
  host.messages = [];
  return { window, host, element };
}
const isRunning = (element) => until(() => element.statuses.at(-1)?.state === 'running');

// What the producer sends. A test names its textures by their handles.
const tell = (host, type, json, rows) => host.send(wire.app(Buffer.from(JSON.stringify({ type, json, rows }))));
const { pool, frame, cpuFrame, mode } = wire.FROM_PRODUCER;
const SIZE = { w: 64, h: 48, bottomUp: false };
const sendPool = (host, gen, ids) => tell(host, pool, { gen, ...SIZE, format: 'bgra', colorSpace: 'srgb', handles: ids.map(String) });
const sendFrame = (host, gen, slot, seq = 0) => tell(host, frame, { gen, slot, seq, ...SIZE, cs: 'srgb' });
const sendRows = (host, seq, rows) => tell(host, cpuFrame, { seq, w: 1, h: 1, bottomUp: false, fmt: 'bgra8', cs: 'srgb' }, rows);
const slotOf = (gen, slot) => wire.release(gen, slot).toString('hex', 8);
const imported = () => [...textures].map((texture) => texture.id).sort();

test('a texture goes back to the producer when the page has drawn another one', async (t) => {
  const { window, host, element } = await open(t);
  sendPool(host, 1, [11, 12, 13]);
  sendFrame(host, 1, 0, 100);
  await window.drawNext(element);
  assert.deepEqual(imported(), [11, 11, 12, 12, 13, 13], 'imported in both processes');
  sendFrame(host, 1, 1, 101);
  sendFrame(host, 1, 2, 102);
  await until(() => host.sent(RELEASE).length);
  assert.deepEqual(host.sent(RELEASE), [slotOf(1, 1)], 'a newer frame came before the screen could show it');
  window.refresh();
  await until(() => host.sent(RELEASE).length === 2 && host.sent(READY).length === 2);
  assert.deepEqual(host.sent(RELEASE), [slotOf(1, 1), slotOf(1, 0)]);
  assert.deepEqual(element.canvas.drawn, [11, 13]);
  assert.deepEqual(element.frames.map((f) => f.frame), [100, 102]);
});

test('new textures replace the old ones, whose frames go back', async (t) => {
  const { window, host, element } = await open(t);
  sendPool(host, 1, [11, 12]);
  sendFrame(host, 1, 0);
  await window.drawNext(element);
  sendFrame(host, 1, 1);
  sendPool(host, 2, [21, 22]);
  await until(() => host.sent(RELEASE).length === 2);
  assert.deepEqual(host.sent(RELEASE).sort(), [slotOf(1, 0), slotOf(1, 1)]);
  await until(() => textures.size === 4);
  assert.deepEqual(imported(), [21, 21, 22, 22]);
  sendFrame(host, 2, 1);
  await window.drawNext(element);
  assert.deepEqual(element.canvas.drawn, [11, 22]);
});

test('a page that is loaded again gets the textures and a new picture', async (t) => {
  const { window, host, element: old } = await open(t);
  sendPool(host, 1, [11, 12]);
  sendFrame(host, 1, 0);
  await window.drawNext(old);
  window.load();
  const element = window.element();
  await until(() => host.sent(VISIBILITY).length === 2 && textures.size === 4);
  assert.deepEqual(host.sent(VISIBILITY), [HIDDEN, SHOWN]);
  assert.deepEqual([host.sent(RELEASE), host.slots.size], [[slotOf(1, 0)], 0]);
  assert.equal(element.statuses.at(-1).state, 'running');
  sendFrame(host, 1, 1);
  await window.drawNext(element);
  assert.deepEqual(element.canvas.drawn, [12]);
});

test('the frames of a page whose process is gone go back, and its late messages count no more', async (t) => {
  const { window, host, element: old } = await open(t);
  sendPool(host, 1, [11, 12]);
  sendFrame(host, 1, 0);
  await window.drawNext(old);
  const { page } = host;
  window.emit('render-process-gone');
  assert.deepEqual([host.sent(RELEASE), host.sent(VISIBILITY)], [[slotOf(1, 0)], [HIDDEN]]);
  sendFrame(host, 1, 1);
  await until(() => host.sent(RELEASE).length === 2);
  window.load();
  const element = window.element();
  window.toMain([page, 'fallback', 'late']);
  window.toMain([page, 'detach']);
  await until(() => element.statuses.length && textures.size === 4);
  assert.deepEqual([host.mode, host.view.visible, host.sent(RELEASE).length], ['texture', true, 2]);
});

test('an element finds a host that is made later, and a viewport has one host', async (t) => {
  const window = new Window();
  const element = window.element();
  await until(() => element.statuses.length);
  assert.deepEqual(element.statuses, [{ state: 'no-host' }]);
  makeHost(t, window);
  await isRunning(element);
  assert.throws(() => makeHost(t, window), /has a host for the viewport "main" already/);
});

test('a hidden element keeps no texture', async (t) => {
  const { window, host, element } = await open(t);
  sendPool(host, 1, [11, 12]);
  sendFrame(host, 1, 0);
  await window.drawNext(element);
  element.setVisible(false);
  await until(() => host.sent(RELEASE).length === 1);
  sendFrame(host, 1, 1);
  await until(() => host.sent(RELEASE).length === 2);
  element.setVisible(true);
  await until(() => host.sent(VISIBILITY).length === 2);
  assert.deepEqual(host.sent(VISIBILITY), [HIDDEN, SHOWN]);
});

test('watchWindow() hides the viewport together with its window', async (t) => {
  const { host } = await open(t);
  const state = { visible: false, minimized: false };
  const window = Object.assign(new EventEmitter(), { isVisible: () => state.visible, isMinimized: () => state.minimized });
  host.watchWindow(window);
  state.visible = true;
  window.emit('show');
  state.minimized = true;
  window.emit('minimize');
  assert.deepEqual(host.sent(VISIBILITY), [HIDDEN, SHOWN, HIDDEN]);
  await host.stop();
  assert.equal(window.eventNames().length, 0);
});

test('a lost WebGL context gets a new picture when it is back, or a new canvas', async (t) => {
  const { window, host, element } = await open(t);
  sendPool(host, 1, [11, 12]);
  sendFrame(host, 1, 0);
  await window.drawNext(element);
  element.canvas.loseContext();
  sendFrame(host, 1, 1);
  await until(() => host.sent(RELEASE).length === 2);
  element.canvas.restoreContext();
  await until(() => host.sent(VISIBILITY).length === 1);
  element.canvas.loseContext();
  await until(() => host.sent(VISIBILITY).length === 2);
  assert.deepEqual(host.sent(VISIBILITY), [SHOWN, SHOWN]);
  sendFrame(host, 1, 1);
  await window.drawNext(element);
  assert.deepEqual([element.canvas.drawn, element.canvas.replacement.drawn], [[11], [12]]);
});

test('the textures are imported again after the GPU process', async (t) => {
  const { window, host, element } = await open(t);
  sendPool(host, 1, [11, 12]);
  sendFrame(host, 1, 0);
  await window.drawNext(element);
  electron.app.emit('child-process-gone', {}, { type: 'GPU' });
  await until(() => !textures.size);
  sendPool(host, 2, [21, 22]);
  sendFrame(host, 2, 0);
  await until(() => host.sent(RELEASE).length === 2);
  assert.equal(textures.size, 0, 'not while it starts');
  await until(() => host.sent(VISIBILITY).length);
  assert.deepEqual(host.sent(VISIBILITY), [SHOWN]);
  sendFrame(host, 2, 1);
  await window.drawNext(element);
  assert.deepEqual([host.mode, element.canvas.drawn], ['texture', [11, 22]]);
});

test('a producer that dies takes its textures along, and the next one brings others', async (t) => {
  const { window, host, element } = await open(t);
  sendPool(host, 1, [11, 12]);
  sendFrame(host, 1, 0);
  await window.drawNext(element);
  element.statuses.length = 0;
  host.run.child.kill();
  await until(() => element.statuses.some((status) => status.state === 'restarting') && !textures.size);
  await isRunning(element);
  assert.deepEqual(element.statuses.slice(-3).map((status) => status.state), ['restarting', 'starting', 'running']);
  sendPool(host, 1, [21, 22]);
  sendFrame(host, 1, 0);
  await window.drawNext(element);
  assert.deepEqual(element.canvas.drawn, [11, 21]);
});

test('textures that cannot be used are replaced by CPU frames', async (t) => {
  const subtle = electron.sharedTexture.subtle;
  for (const [name, reason] of [['importSharedTexture', 'import-error'], ['finishTransferSharedTexture', 'transfer-error']]) {
    const { window, host, element } = await open(t);
    const failing = t.mock.method(subtle, name, () => { throw new Error('no'); });
    sendPool(host, 1, [11]);
    await until(() => host.mode === 'cpu');
    failing.mock.restore();
    assert.equal(host.fallbackReason, `${reason}: Error: no`);
    assert.deepEqual(host.sent(SET_MODE), [ROWS]);
    sendRows(host, 1, '01020304');
    await window.drawNext(element);
    assert.deepEqual(element.canvas.drawn.map((rows) => Buffer.from(rows).toString('hex')), ['01020304']);
    assert.equal(element.statuses.at(-1).fallbackReason, host.fallbackReason);
  }
});

test('a page that keeps a texture while it draws others gets CPU frames', async (t) => {
  const { window, host } = await open(t, { slotTimeoutMs: 10 });
  sendPool(host, 1, [11, 12]);
  sendFrame(host, 1, 0);
  await until(() => window.page.refresh.size);
  await sleep(20);
  host.tick(0);
  assert.equal(host.mode, 'texture', 'it draws nothing: its window may be covered');
  host.options.slotTimeoutMs = 0;
  for (let i = 0; i < 4; i++) window.toMain([host.page, 'drawn']);
  await until(() => host.drawn === 4);
  host.tick(0);
  assert.equal(host.mode, 'texture', 'no limit');
  host.options.slotTimeoutMs = 10;
  host.tick(0);
  assert.deepEqual([host.mode, host.fallbackReason], ['cpu', 'slots-starved']);
  assert.deepEqual(host.sent(RELEASE), [slotOf(1, 0)]);
});

test('of the answers to requests for a mode only the last one counts', async (t) => {
  const { host } = await open(t);
  host.fallback('any');
  host.retryTexture();
  assert.deepEqual(host.sent(SET_MODE), [ROWS, TEXTURES]);
  tell(host, mode, { mode: 'cpu' });
  tell(host, mode, { mode: 'texture' });
  await until(() => host.run.modeRequests === 0);
  assert.equal(host.mode, 'texture');
  tell(host, mode, { mode: 'cpu' });
  await until(() => host.mode === 'cpu');
  assert.equal(host.fallbackReason, 'no-textures', 'the producer cannot share any more');
});

test('the producer gets the graphics card of Electron, and one with another card sends CPU frames', async (t) => {
  t.after(() => { electron.app.cards = []; });
  electron.app.cards = [{ vendorId: 0x1414, deviceId: 140 }, { vendorId: 1, deviceId: 3 }, { vendorId: 1, deviceId: 2, active: true }];
  const { host } = await open(t);
  assert.match(host.run.child.spawnargs.join(' '), /--hvp-vendor 1 --hvp-device 2/);
  await sleep(20);
  assert.equal(host.mode, 'texture');
  electron.app.cards = [{ vendorId: 1, deviceId: 3 }];
  const other = await open(t);
  await until(() => other.host.mode === 'cpu');
  assert.equal(other.host.fallbackReason, 'adapter-mismatch');
});

test('pictures are shared with the card that draws the page, also when that is another one later', { skip: process.platform !== 'linux' }, async (t) => {
  t.after(() => { electron.driver = ''; });
  electron.driver = 'one';
  const opened = [];
  const { host, element } = await open(t, { openChannel: async (_log, ...args) => { opened.push(args); return null; } });
  element.canvas.restoreContext();
  await sleep(50);
  assert.deepEqual([host.mode, opened], ['texture', [['one', 2]]]);
  electron.driver = 'two';
  element.canvas.restoreContext();
  await until(() => host.mode === 'cpu');
  assert.equal(host.fallbackReason, 'adapter-mismatch: the page is drawn by "two" now');
  host.retryTexture();
  await until(() => opened.length === 2 && host.run?.hello);
  assert.deepEqual([host.mode, opened[1]], ['texture', ['two', 2]]);
});

test('at most two CPU frames are on their way to the page, and only the newest one waits', async (t) => {
  const { window, host, element } = await open(t, { shared: false });
  const answers = [];
  window.toMain = (args) => answers.push(args);
  for (let seq = 1; seq <= 5; seq++) sendRows(host, seq, '00000000');
  await until(() => host.nextCpuFrame?.[0].seq === 5 && answers.length);
  assert.deepEqual([host.cpuFrames, answers], [2, [[host.page, 'cpu-frame-taken']]]);
  delete window.toMain;
  window.toMain(answers[0]);
  await until(() => host.cpuFrames === 1);
  window.refresh();
  assert.deepEqual(element.frames, [{ frame: 5, width: 1, height: 1, metadata: undefined, mode: 'cpu' }]);
});

test('without WebGL the rows are converted here', async (t) => {
  const { window, host, element } = await open(t, { shared: false }, { hasWebGL: false });
  const draw = async (fmt, cs, bottomUp, rows) => {
    tell(host, cpuFrame, { seq: 0, w: 1, h: 2, fmt, cs, bottomUp }, rows);
    await window.drawNext(element);
    const { colorSpace, data } = element.canvas.drawn.at(-1);
    return [colorSpace, ...data];
  };
  const rows = '0a141e80' + '28323c80';
  assert.deepEqual(await draw('bgra8', 'srgb', false, rows), ['srgb', 30, 20, 10, 255, 60, 50, 40, 255]);
  assert.deepEqual(await draw('rgba8', 'p3', true, rows), ['display-p3', 40, 50, 60, 255, 10, 20, 30, 255]);
  element.setAlpha(true);  // the curve is for the colour without its alpha: red is 0.5, not 0.25
  assert.deepEqual(await draw('rgba8', 'linear', false, '40008080' + '00000000'), ['srgb', 188, 0, 255, 128, 0, 0, 0, 0]);
});

test('the colours of a frame reach the shader as they are', async (t) => {
  const { window, host, element } = await open(t);
  tell(host, pool, { gen: 0, ...SIZE, format: 'bgra', colorSpace: 'srgb', handles: ['11'] });
  sendFrame(host, 0, 0);
  await window.drawNext(element);
  assert.equal(element.canvas.premultiplied, true, 'or Chromium divides those of a video frame by their alpha');
  const { window: other, host: rows, element: flat } = await open(t, { shared: false });
  tell(rows, cpuFrame, { seq: 0, w: 1, h: 1, fmt: 'rgba8', cs: 'srgb', bottomUp: false }, 'ff800080');
  await other.drawNext(flat);
  assert.equal(flat.canvas.premultiplied, false);
});

test('colours that are not multiplied with their alpha are, for the canvas', async (t) => {
  const { window, host, element } = await open(t);
  for (const [gen, alpha] of [undefined, 'premultiplied', 'straight'].entries()) {
    tell(host, pool, { gen, ...SIZE, format: 'bgra', colorSpace: 'srgb', alpha, handles: ['11'] });
    sendFrame(host, gen, 0);
    await window.drawNext(element);
    assert.equal(element.canvas.uniforms.straight, alpha === 'straight');
  }
  const { window: other, host: rows, element: flat } = await open(t, { shared: false }, { hasWebGL: false });
  const draw = async (alpha) => {
    tell(rows, cpuFrame, { seq: 0, w: 1, h: 2, fmt: 'rgba8', cs: 'srgb', alpha, bottomUp: false }, 'ff800080' + 'ff800000');
    await other.drawNext(flat);
    return [...flat.canvas.drawn.at(-1).data];
  };
  assert.deepEqual(await draw('straight'), [128, 64, 0, 255, 0, 0, 0, 255], 'over black');
  flat.setAlpha(true);
  assert.deepEqual((await draw('straight')).slice(0, 4), [255, 128, 0, 128]);
});

test('messages and input go through as they are', async (t) => {
  const { host, element } = await open(t, { shared: false });
  element.sendApp(Buffer.from(JSON.stringify({ type: wire.FROM_PRODUCER.app, json: 'any' })));
  await until(() => element.messages.length);
  assert.equal(element.messages[0].toString('utf8', 4), '"any"');
  const event = { kind: 1, button: 0, mods: 0, buttons: 1, x: 1, y: 2, dx: 0, dy: 0 };
  element.input(event);
  element.setView({ width: 10, height: 20, dpr: 2 });
  await until(() => host.sent(RESIZE).length);
  assert.deepEqual(host.sent(INPUT), [wire.input(event).toString('hex', 8)]);
  assert.deepEqual(host.sent(RESIZE), ['0a000000' + '14000000' + '00000040']);
});

test('a page cannot do harm with its messages', async (t) => {
  const { window, host } = await open(t);
  const { page } = host;
  window.toMain([page, 'view', { width: 1e9, height: -5, dpr: 'x' }]);
  window.toMain([page, 'view', null]);
  await until(() => host.sent(RESIZE).length === 2);
  assert.deepEqual(host.sent(RESIZE), ['00400000' + '01000000' + '0000803f', '00050000' + 'd0020000' + '0000803f']);
  const view = { width: 1, height: 1, dpr: 1 };
  const ignored = [[], [page], [{}, 'attach', 'main', view, true], ['another', 'detach'], [page, 'constructor'], [page, '__proto__'],
    [page, 'input', null], [page, 'app', 'text'], [page, 'app', { length: 3 }], [page, 'slot-free', {}, {}], [page, 'pool-free', -1]];
  for (const args of ignored) window.toMain(args);
  window.toMain([page, 'view', view], { parent: {} });  // of a frame in the page
  window.toMain([page, 'view', view], null);
  new Window().toMain([page, 'view', view]);
  window.toMain([page, 'visible', false]);
  await until(() => host.sent(VISIBILITY).length);
  await sleep(20);
  assert.deepEqual([host.sent(INPUT), host.sent(APP), host.sent(RELEASE), host.sent(RESIZE).length], [[], [], [], 2]);
  assert.equal(host.page, page);
});
