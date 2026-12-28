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
  app: Object.assign(new EventEmitter(), { cards: [], getGPUInfo: async () => ({ gpuDevice: electron.app.cards }) }),
  ipcMain: new EventEmitter(),
  sharedTexture: {
    subtle: {
      importSharedTexture: ({ handle }) => texture(Number(handle.ntHandle.readBigUInt64LE())),
      finishTransferSharedTexture: ({ id }) => texture(id),
    },
  },
};
const load = Module._load;
Module._load = (id, ...rest) => (id === 'electron' ? electron : load(id, ...rest));

// A canvas that keeps what was drawn: with WebGL a texture's id or the bytes of the rows, without it the picture.
class Canvas extends EventTarget {
  drawn = [];
  constructor(hasWebGL = true) { super(); this.hasWebGL = hasWebGL; }
  getContext(type) {
    if (type === '2d') return { putImageData: (image) => this.drawn.push(image) };
    if (!this.hasWebGL) return null;
    let source;
    const known = { isContextLost: () => false, getProgramParameter: () => true,
      texImage2D: (...args) => { source = args.at(-1).id; }, texSubImage2D: (...args) => { source = args.at(-1); },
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

module.exports = { CHANNEL, Window, electron, sleep, sockets, textures, until };
