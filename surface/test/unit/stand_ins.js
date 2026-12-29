'use strict';
// Stand-ins for Electron and for a window with a page, so that the adapter's files run together in plain Node. Messages between
// the two processes are copied and arrive later, in their order, as in Electron.
const assert = require('node:assert/strict');
const { EventEmitter } = require('node:events');
const fs = require('node:fs');
const Module = require('node:module');
const os = require('node:os');
const path = require('node:path');
const { performance } = require('node:perf_hooks');

const CHANNEL = 'hydra-viewport';
const PRELOAD = require.resolve('../../electron/preload.js');

// The adapter's sockets are in a folder of this process: a test can see that none stays.
const temporary = fs.mkdtempSync(path.join(os.tmpdir(), 'hvp-test-'));
process.env.TMPDIR = temporary;
process.on('exit', () => fs.rmSync(temporary, { recursive: true, force: true }));
const sockets = () => fs.readdirSync(temporary);

const textures = new Set();  // imported and not released, in both processes
function texture(id) {
  const t = {
    id,
    release() { assert.ok(textures.delete(t), 'released once'); },
    startTransferSharedTexture: () => ({ id }),
    getVideoFrame() { assert.ok(textures.has(t), 'not released'); return { id, close() { this.closed = true; } }; },
  };
  textures.add(t);
  return t;
}

const electron = {
  pixmaps: new Map(),  // the imported ones, by the descriptor, which is the id of the texture
  driver: '',  // the name that WebGL gives
  app: Object.assign(new EventEmitter(), { cards: [], getAppMetrics: () => [{ type: 'Browser', pid: 1 }, { type: 'GPU', pid: 2 }], getGPUInfo: async () => ({ gpuDevice: electron.app.cards }) }),
  ipcMain: new EventEmitter(),
  sharedTexture: {
    subtle: {
      importSharedTexture: ({ handle: { ntHandle, ioSurface, nativePixmap } }) => {
        if (!nativePixmap) return texture(Number((ntHandle || ioSurface).readBigUInt64LE()));
        const { planes: [plane], modifier } = nativePixmap;
        electron.pixmaps.set(plane.fd, { ...plane, modifier });
        return texture(plane.fd);
      },
      finishTransferSharedTexture: ({ id }) => texture(id),
    },
  },
};
const load = Module._load;
Module._load = (id, ...rest) => (id === 'electron' ? electron : load(id, ...rest));

// A canvas that keeps what was drawn: with WebGL a texture's id or the bytes of the rows, without it the picture.
class Canvas extends EventTarget {
  drawn = [];
  uniforms = {};
  constructor(hasWebGL = true) { super(); this.hasWebGL = hasWebGL; }
  getContext(type) {
    if (type === '2d') return { putImageData: (image) => this.drawn.push(image) };
    if (!this.hasWebGL) return null;
    let source, premultiply = false;  // as a setting of WebGL, for what is uploaded
    const known = { isContextLost: () => false, getProgramParameter: () => true, getParameter: () => electron.driver,
      pixelStorei: (name, value) => { if (name === 'UNPACK_PREMULTIPLY_ALPHA_WEBGL') premultiply = value; },
      texImage2D: (...args) => { source = args.at(-1).id; this.premultiplied = premultiply; },
      texSubImage2D: (...args) => { source = args.at(-1); this.premultiplied = premultiply; },
      getUniformLocation: (_program, name) => name, uniform1i: (name, value) => { this.uniforms[name] = value; },
      drawArrays: () => { this.drawn.push(source); } };
    return new Proxy(known, { get: (target, name) => target[name] || (/^[A-Z]/.test(name) ? name : () => ({})) });
  }
  replaceWith(canvas) { this.replacement = canvas; }
  loseContext() { this.dispatchEvent(new Event('webglcontextlost', { cancelable: true })); }
  restoreContext() { this.dispatchEvent(new Event('webglcontextrestored')); }
}

globalThis.ImageData = class {
  constructor(width, height, { colorSpace }) { Object.assign(this, { colorSpace, data: new Uint8ClampedArray(4 * width * height) }); }
};

// The webContents of a window, and the page in it with preload.js.
let loads = 0;
class Window extends EventEmitter {
  constructor() {
    super();
    this.load();
  }

  isDestroyed() { return this.destroyed === true; }
  destroy() { this.destroyed = true; this.emit('destroyed'); }

  send(channel, ...args) {
    const copy = structuredClone(args), { toPage } = this;
    setImmediate(() => toPage.emit(channel, {}, ...copy));
  }

  // From the page, or with another sender from a frame in it.
  toMain(args, senderFrame = { parent: null }) {
    const copy = structuredClone(args);
    setImmediate(() => electron.ipcMain.emit(CHANNEL, { sender: this, senderFrame }, ...copy));
  }

  // Loads the page. Its elements have to be made again.
  load() {
    if (this.page) this.page.window.dispatchEvent(new Event('pagehide'));
    this.toPage = new EventEmitter();
    const { toPage } = this;
    electron.ipcRenderer = { on: (channel, handler) => toPage.on(channel, handler), send: (_channel, ...args) => this.toMain(args) };
    electron.contextBridge = { exposeInMainWorld: (_name, api) => { this.api = api; } };
    this.page = { window: new EventTarget(), refresh: new Map(), timeOrigin: ++loads };
    this.enter();
    delete require.cache[PRELOAD];
    require(PRELOAD);
  }

  // preload.js finds its page in the globals.
  enter() {
    const { window, refresh, timeOrigin } = this.page;
    globalThis.window = window;
    globalThis.performance = { timeOrigin, now: () => performance.now() };
    globalThis.document = { createElement: () => new Canvas() };
    globalThis.requestAnimationFrame = (callback) => { const id = Math.random(); refresh.set(id, callback); return id; };
    globalThis.cancelAnimationFrame = (id) => refresh.delete(id);
  }

  // The screen shows the page: every callback for the next frame runs.
  refresh() {
    const callbacks = [...this.page.refresh.values()];
    this.page.refresh.clear();
    for (const callback of callbacks) callback();
  }

  // The same again and again, until the element has drawn another frame.
  async drawNext(element) {
    const count = element.frames.length;
    await until(() => { this.refresh(); return element.frames.length > count; });
  }

  // An element of the page.
  element({ id = 'main', width = 64, height = 48, alpha = false, hasWebGL = true } = {}) {
    const canvas = new Canvas(hasWebGL), statuses = [], frames = [], messages = [];
    const handle = this.api.register({
      id, canvas, view: { width, height, dpr: 1 }, visible: true, alpha,
      onStatus: (status) => statuses.push(status),
      onFrame: (frame) => frames.push(frame),
      onApp: (bytes) => messages.push(Buffer.from(bytes)),
    });
    return { ...handle, canvas, statuses, frames, messages };
  }
}

const sleep = (ms) => new Promise((resolve) => { setTimeout(resolve, ms); });
async function until(condition, ms = 20000) {
  for (const end = Date.now() + ms; !condition();) {
    if (Date.now() > end) throw new Error(`timed out: ${condition}`);
    await sleep(5);
  }
}

const RED = [0, 0, 255, 255], GREEN = [0, 255, 0, 255], BLUE = [255, 0, 0, 255], WHITE = [255, 255, 255, 255];  // as bgra8

// Draws shared frames of the test producer until one has this size, and checks its pixels: the squares in the corners and the
// number of the frame. read(id, width, height) gives the rows of a texture.
async function assertPicture({ window, host, element }, width, height, read) {
  do await window.drawNext(element); while (element.frames.at(-1).width !== width);
  const { frame, mode } = element.frames.at(-1);
  assert.deepEqual([mode, host.mode, host.fallbackReason], ['texture', 'texture', '']);
  const rows = read(element.canvas.drawn.at(-1), width, height);  // what the stand-in for the import got
  assert.equal(rows.length, 4 * width * height);
  const pixel = (x, y) => [...rows.subarray(4 * (y * width + x), 4 * (y * width + x) + 4)];
  assert.deepEqual([pixel(30, 5), pixel(width - 5, 5), pixel(30, height - 5), pixel(width - 5, height - 5)], [RED, GREEN, BLUE, WHITE]);
  const digits = [1, 5].flatMap((x) => pixel(x, 0).slice(0, 3).reverse().map((value) => value / 17));  // two cells of the stamp
  assert.equal(digits.reduce((number, digit) => 16 * number + digit), frame, 'the picture is that of the frame');
  return frame;
}

module.exports = { CHANNEL, Window, assertPicture, electron, sleep, sockets, textures, until };
