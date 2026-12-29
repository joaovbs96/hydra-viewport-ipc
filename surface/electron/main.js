'use strict';
// The Electron adapter's part for the main process. A SurfaceHost runs the producer of one <hydra-viewport> element. It passes
// the frames to the page, as shared textures or as rows of pixels, and the page's input to the producer.
const { app, ipcMain, sharedTexture } = require('electron');
const { EventEmitter } = require('node:events');
const cp = require('node:child_process');
const crypto = require('node:crypto');
const fs = require('node:fs');
const net = require('node:net');
const path = require('node:path');
const readline = require('node:readline');
const share = require('./share.js');
const wire = require('./wire.js');

const WINDOWS = process.platform === 'win32';
const LINUX = process.platform === 'linux';
const CHANNEL = 'hydra-viewport';  // of all messages to and from preload.js
const TICK_MS = 500;
const GPU_RESTART_MS = 1000;  // for Electron's GPU process to come back
const MAX_SIDE = 16384;  // of a frame, as in the producer
const FENCE_MS = 1000;  // for the graphics card to finish a picture that the producer has sent
const MAX_LATE_FRAMES = 5;  // in a row, then CPU frames: a renderer can keep the card busy for longer than one limit
const MAX_CPU_FRAMES = 2;  // on their way to the page at a time

// The limits are in milliseconds, 0 for none.
const DEFAULTS = {
  id: 'main',               // the element's viewport-id
  producerArgs: [],
  env: undefined,           // the producer's environment, by default the app's
  poolSize: 6,              // frames that can be on their way, 2 to 16
  format: 'bgra8',          // or rgba8, rgba16f
  colorSpace: 'srgb',       // or linear, p3
  forceCpu: false,          // no shared textures
  helloTimeoutMs: 60000,    // for the producer to start and connect
  firstFrameTimeoutMs: 0,   // then for its first frame, while the window shows: it may be opening a large scene
  slotTimeoutMs: 1500,      // for the page to give a texture back while it goes on drawing
  maxRestarts: 2,           // in a row, then the host gives up
  restartDelaysMs: [250, 1000, 4000, 16000, 30000],  // the last one repeats
  healthyMs: 60000,         // with frames, after which failures are counted from zero again
  shutdownLimitsMs: {},     // answer, renderer, step, exit: in place of the producer's own, SHUTDOWN_LIMITS_MS
  forceAfterMs: 5000,       // past the sum of those a producer is killed; never when one of the five is 0
  log: (...text) => console.log('[viewport]', ...text),
};

// The limits of the producer library, and how many steps have the limit `step` at most.
const SHUTDOWN_LIMITS_MS = { answer: 180000, renderer: 180000, step: 20000, exit: WINDOWS ? 20000 : 60000 };
const SHUTDOWN_STEPS = 6;
const MAX_LIMIT_MS = 2 ** 32 - 1;  // the producer reads 32 bits

const COLOR_SPACES = {
  srgb: { primaries: 'bt709', transfer: 'srgb', matrix: 'rgb', range: 'full' },
  linear: { primaries: 'bt709', transfer: 'linear', matrix: 'rgb', range: 'full' },
  p3: { primaries: 'p3', transfer: 'srgb', matrix: 'rgb', range: 'full' },
};

const hosts = new Set();

// Listens for one producer under a name that no other start uses. On Linux and macOS the socket is in a folder that only this
// user can open; it is gone after the first connection.
function listen(onConnection) {
  let folder = '';
  let name = `\\\\.\\pipe\\hvp-${process.pid}-${crypto.randomBytes(6).toString('hex')}`;
  if (!WINDOWS) {
    folder = share.makeFolder();
    name = path.join(folder, 's');
  }
  return new Promise((resolve, reject) => {
    const server = net.createServer((socket) => { close(); onConnection(socket); });
    const close = () => {
      server.close();
      if (folder) fs.rmSync(folder, { recursive: true, force: true });
    };
    server.on('error', (e) => { close(); reject(e); });
    server.listen(name, () => resolve({ name, close }));
  });
}

// The graphics card that Electron draws with. Null when it has none, or none that it may use.
async function electronCard() {
  try {
    const { gpuDevice = [] } = await app.getGPUInfo('basic');
    const cards = gpuDevice.filter((card) => card.vendorId !== 0x1414);  // Microsoft's software renderer
    return cards.find((card) => card.active) || cards[0] || null;
  } catch {
    return null;
  }
}

// The process that draws for all windows. 0 when there is none now.
function gpuProcess() {
  const process = app.getAppMetrics().find(({ type }) => type === 'GPU');
  return process ? process.pid : 0;
}

// Throws for a number that the producer would refuse at each of its starts, and for one that it would change.
function checkNumbers({ poolSize, shutdownLimitsMs }) {
  const check = (name, value, low, high) => {
    if (Number.isInteger(value) && value >= low && value <= high) return;
    throw new RangeError(`${name} must be a whole number from ${low} to ${high}, not ${String(value)}`);
  };
  check('poolSize', poolSize, 2, 16);
  if (typeof shutdownLimitsMs !== 'object' || !shutdownLimitsMs) {
    throw new TypeError(`shutdownLimitsMs must be an object, not ${String(shutdownLimitsMs)}`);
  }
  for (const [name, ms] of Object.entries(shutdownLimitsMs)) {
    if (!Object.hasOwn(SHUTDOWN_LIMITS_MS, name)) {
      throw new RangeError(`shutdownLimitsMs has no "${name}", only ${Object.keys(SHUTDOWN_LIMITS_MS).join(', ')}`);
    }
    check(`shutdownLimitsMs.${name}`, ms, 0, MAX_LIMIT_MS);
  }
}

function releaseTextures(textures) {
  for (const texture of textures.splice(0)) { try { texture.release(); } catch { /* the GPU process is gone */ } }
}

// The pictures that a channel gave stay until their imports are gone.
function releasePool(pool) {
  releaseTextures(pool.textures);
  if (pool.pictures) for (const picture of pool.pictures.splice(0)) picture.release();
}

function ntHandle(handle) {
  const bytes = Buffer.alloc(8);
  bytes.writeBigUInt64LE(BigInt(handle));
  return { ntHandle: bytes };
}

// Events: 'state' with its name, 'failed' with the reason (see onEnd) when the host gives up, and 'fallback' with the reason
// for CPU frames.
class SurfaceHost extends EventEmitter {
  // options: webContents, producerPath and what differs from DEFAULTS.
  constructor(options) {
    super();
    this.options = { ...DEFAULTS, ...options };
    checkNumbers(this.options);
    this.id = this.options.id;
    this.log = this.options.log;
    this.webContents = this.options.webContents;
    if (findHost(this.webContents, (host) => host.id === this.id)) {
      throw new Error(`the page has a host for the viewport "${this.id}" already`);
    }
    this.state = 'idle';       // idle, starting, running, restarting, failed or stopped
    this.stopped = false;
    this.canShare = !this.options.forceCpu && (WINDOWS || share.isAvailable(this.log));
    this.mode = this.canShare ? 'texture' : 'cpu';
    this.fallbackReason = '';
    this.view = { width: 1280, height: 720, dpr: 1, visible: false };
    this.page = null;          // the number of the element that shows this host, see preload.js
    this.driver = '';          // that draws the page, see preload.js
    this.pageVisible = false;
    this.windowVisible = true;
    this.run = null;           // the producer that runs, see start()
    this.failures = 0;         // producers in a row that failed
    this.failure = null;       // the last one, when the host has given up
    this.retryTimer = null;
    // The producer's message of its textures, with their imports (textures), its number for the page, and the pictures of the
    // channel.
    this.pool = null;
    this.pools = 0;            // that the page got so far
    this.retired = new Map();  // earlier pools that the page may still use, by number
    this.gpuTimer = null;      // while Electron's GPU process restarts
    this.slots = new Map();    // the textures at the page, by pool and slot: { gen, slot, sentAt, drawn }
    this.drawn = 0;            // frames that the page has drawn
    this.cpuFrames = 0;        // on their way to the page
    this.nextCpuFrame = null;  // the newest one that waits for them
    this.pageEvents = { destroyed: () => this.stop(), 'render-process-gone': () => this.detach() };
    for (const [name, handler] of Object.entries(this.pageEvents)) this.webContents.on(name, handler);
    hosts.add(this);
    installIpc();
    this.webContents.send(CHANNEL, null, 'host', this.id);  // for an element that is there already
  }

  // ------------------------------------------------------------------ the producer's life
  async start() {
    const run = {
      server: null, child: null, conn: null, hello: null, framed: false,
      // For the pictures of its textures where they do not come as handles, see share.js. Also while the frames come as rows:
      // retryTexture() can change that.
      channel: null,
      driver: this.driver,  // that the channel is for
      channelError: '',  // why there is none, although there could be
      waiting: 0,       // frames whose picture is not finished
      shown: Promise.resolve(),  // when the last one of these is
      lateFrames: 0,    // in a row, whose picture was not finished in time
      endReason: '',    // set once it was asked to end
      waitMs: 0,        // awake time since the start, the hello, the first frame or that request
      modeRequests: 0,  // without an answer
      ended: Promise.withResolvers(),
    };
    this.run = run;
    this.setState('starting');
    let last = performance.now();
    run.timer = setInterval(() => {
      const now = performance.now();
      // The computer may have slept, or this process was busy: that does not count against the producer.
      this.tick(Math.min(now - last, 2 * TICK_MS));
      last = now;
    }, TICK_MS);
    try {
      run.server = await listen((socket) => this.onConnection(run, socket));
      if (this.canShare && !WINDOWS) {
        let channel = null;
        try { channel = await share.open(this.log, this.driver, gpuProcess()); } catch (e) { run.channelError = String(e); }
        if (this.run === run) run.channel = channel; else if (channel) channel.close();
      }
      const card = this.mode === 'texture' && !run.channel ? await electronCard() : null;
      if (this.run === run) this.spawn(run, card); else run.server.close();
    } catch (e) {
      this.onEnd(run, { reason: run.server ? 'spawn-error' : 'pipe-error', detail: String(e), final: true });
    }
  }

  spawn(run, card) {
    const o = this.options;
    const args = [...o.producerArgs, '--hvp-pipe', run.server.name, '--hvp-pool', o.poolSize];
    args.push('--hvp-format', o.format, '--hvp-colorspace', o.colorSpace);
    if (card) args.push('--hvp-vendor', card.vendorId, '--hvp-device', card.deviceId);
    for (const [name, ms] of Object.entries(o.shutdownLimitsMs)) args.push(`--hvp-${name}-limit`, ms);
    // It runs in its own folder: the app's may be anybody's, and Windows and Python load libraries and modules from it.
    // A name alone is looked for on the PATH.
    const isName = path.basename(o.producerPath) === o.producerPath;
    const program = isName ? o.producerPath : path.resolve(o.producerPath);
    // Detached: Windows would end it together with the app, in the middle of its work on the graphics card.
    const start = () => cp.spawn(program, args.map(String), { cwd: isName ? undefined : path.dirname(program), env: o.env,
      stdio: ['ignore', 'pipe', 'pipe'], windowsHide: true, detached: true });
    const child = run.channel ? run.channel.spawn(start) : start();
    run.child = child;
    child.on('error', (e) => {
      this.log('producer:', String(e));
      // Without an id it never ran. A missing program does not come back by itself.
      if (child.pid === undefined) this.onEnd(run, { reason: 'spawn-error', detail: String(e), final: e.code === 'ENOENT' });
    });
    child.on('exit', (exitCode, signal) => {
      this.log(`the producer has ended, exit code ${exitCode}, signal ${signal}`);
      this.onEnd(run, { reason: run.endReason || 'exited', exitCode, signal, final: run.endReason === 'protocol-mismatch' });
    });
    for (const stream of [child.stdout, child.stderr]) {
      if (stream) readline.createInterface({ input: stream }).on('line', (line) => this.log('producer:', line));
    }
  }

  // Asks the producer to end. It finishes its work on the graphics card first.
  endRun(reason) {
    const { run } = this;
    if (!run || run.endReason) return;
    run.endReason = reason;
    run.waitMs = 0;
    if (reason !== 'stop') this.sendStatus({ ending: reason });
    this.sendQuit(run);
  }

  // A producer that has not connected yet is told when it does.
  sendQuit(run) {
    if (!run.conn) return;
    if (run.endReason === 'protocol-mismatch') run.conn.end(wire.quit());  // it may not know the message
    else run.conn.write(wire.quit());
  }

  // ms: awake time since the last call.
  tick(ms) {
    const { run, options: o } = this;
    const waitsHidden = run.hello && !run.framed && !run.endReason && !this.view.visible;  // for a frame that nobody needs
    if (!waitsHidden) run.waitMs += ms;
    const isOver = (limitMs) => limitMs > 0 && run.waitMs >= limitMs;
    if (run.endReason) this.checkEnd(run);
    else if (run.framed) { if (isOver(o.healthyMs)) this.failures = 0; }
    else if (run.hello) { if (isOver(o.firstFrameTimeoutMs)) this.endRun('no-frame'); }
    else if (isOver(o.helloTimeoutMs)) this.endRun('start-timeout');
    this.checkSlots();
  }

  // The producer ends itself past each of its limits, so this one has stopped working altogether. Force is the last resort: it
  // can make the graphics driver fail for the whole system.
  checkEnd(run) {
    const { answer, renderer, step, exit } = { ...SHUTDOWN_LIMITS_MS, ...this.options.shutdownLimitsMs };
    const limits = [answer, renderer, step * SHUTDOWN_STEPS, exit, this.options.forceAfterMs];
    if (!run.child || limits.includes(0) || run.waitMs < limits.reduce((sum, ms) => sum + ms)) return;
    this.log('the producer does not end: killed');
    clearInterval(run.timer);
    run.child.kill('SIGKILL');
  }

  // reason: 'exited', 'start-timeout', 'no-frame', 'spawn-error', 'protocol-mismatch', 'pipe-error', 'restart' or 'stop'.
  // final: another start would end in the same way.
  onEnd(run, { reason, exitCode = null, signal = null, detail = '', final = false }) {
    if (this.run !== run) return;
    this.run = null;
    clearInterval(run.timer);
    if (run.server) run.server.close();
    if (run.conn) run.conn.destroy();
    if (run.channel) run.channel.close();
    this.dropPool();
    run.ended.resolve();
    if (this.stopped) return;
    if (reason === 'restart') { this.start(); return; }
    this.failures++;
    const { maxRestarts, restartDelaysMs } = this.options;
    if (final || this.failures > maxRestarts) {
      this.failure = { reason, exitCode, signal, detail, failures: this.failures };
      this.log('giving up on the producer:', JSON.stringify(this.failure));
      this.setState('failed');
      this.emit('failed', this.failure);
      return;
    }
    const inMs = restartDelaysMs[Math.min(this.failures, restartDelaysMs.length) - 1] || 0;
    this.setState('restarting', { reason, inMs });
    this.retryTimer = setTimeout(() => this.start(), inMs);
  }

  // Starts the producer again, also after the host has given up.
  restart() {
    if (this.stopped || this.state === 'idle') return;
    this.failures = 0;
    this.failure = null;
    clearTimeout(this.retryTimer);
    if (this.run) this.endRun('restart'); else this.start();
  }

  // Ends the producer and waits until it is gone. Happens by itself when the window closes.
  async stop() {
    this.stopped = true;
    hosts.delete(this);
    for (const [name, handler] of Object.entries(this.pageEvents)) this.webContents.removeListener(name, handler);
    if (this.unwatch) this.unwatch();
    clearTimeout(this.retryTimer);
    const { run } = this;
    if (run && run.child) {
      this.endRun('stop');
      await run.ended.promise;
    } else if (run) {
      this.onEnd(run, { reason: 'stop' });
    }
    if (this.state !== 'stopped') this.setState('stopped');
  }

  // The app exits without waiting. The producer ends on its own, also one that has not connected yet: it finds nobody.
  leave() {
    const { run } = this;
    this.stop();
    if (run && run.server) run.server.close();
    if (run && run.channel) run.channel.close();  // its folder would stay
  }

  setState(state, more) {
    this.state = state;
    this.sendStatus(more);
    this.emit('state', state);
  }

  status() {
    const { state, mode, fallbackReason, failure, run } = this;
    return { state, mode, fallbackReason, failure, adapter: run && run.hello ? run.hello.adapter : null };
  }

  sendStatus(more) { this.toPage('status', { ...this.status(), ...more }); }

  // ------------------------------------------------------------------ the producer's messages
  onConnection(run, socket) {
    run.conn = socket;
    const reader = new wire.Reader((type, body) => this.onMessage(run, type, body));
    socket.on('data', (chunk) => {
      try { reader.push(chunk); } catch (e) { this.log('connection closed:', String(e)); socket.destroy(); }
    });
    socket.on('error', () => { /* 'close' follows */ });
    socket.on('close', () => {
      run.conn = null;
      if (this.run === run) this.endRun('exited');  // it ends without its connection, or is killed when it does not
    });
    if (run.endReason) this.sendQuit(run);
  }

  onMessage(run, type, body) {
    if (this.run !== run) return;
    const from = wire.FROM_PRODUCER;
    try {
      if (type === from.app) { this.toPage('app', body); return; }  // the app's own bytes, not read here
      const { json, rows } = wire.parse(body);
      if (!run.framed && (type === from.frame || type === from.cpuFrame)) { run.framed = true; run.waitMs = 0; }
      if (type === from.hello) this.onHello(run, json);
      else if (type === from.pool) this.onPool(run, json);
      else if (type === from.frame) this.onFrame(run, json);
      else if (type === from.cpuFrame) this.onCpuFrame(json, rows);
      else if (type === from.log) this.log('producer:', json.text);
      else if (type === from.mode) this.onMode(run, json);
    } catch (e) {
      this.log(`message ${type} of the producer:`, String(e));
    }
  }

  // The first message is the welcome, which has the current size and visibility. Before it, nothing is sent.
  send(message) {
    if (this.run && this.run.hello && this.run.conn) this.run.conn.write(message);
  }

  onHello(run, hello) {
    if (run.endReason || run.hello) return;
    const { v, vmax = v } = hello;
    if (!(v <= wire.MAX_VERSION && vmax >= wire.MIN_VERSION)) {
      this.log(`the producer has versions ${v} to ${vmax} of the protocol, this adapter ${wire.MIN_VERSION} to ${wire.MAX_VERSION}`);
      this.endRun('protocol-mismatch');
      return;
    }
    this.log(`connected to process ${hello.pid} on ${hello.adapter}`);
    const shared = run.channel ? run.channel.cap : wire.CAP_TEXTURE;
    // Only version 2 can say that this side takes the pictures of a channel.
    const version = run.channel ? Math.min(vmax, wire.MAX_VERSION) : Math.max(v, wire.MIN_VERSION);
    if (run.channelError) this.fallback(`no-textures: ${run.channelError.slice(0, 200)}`);
    else if (!(hello.capsMask & shared) || (run.channel && version < 2)) this.fallback('no-textures');
    run.hello = hello;
    run.waitMs = 0;
    this.send(wire.welcome(this.view, this.mode === 'cpu', version, wire.CAP_CPU | shared, run.channel?.target));
    if (this.mode === 'texture' && !run.channel) this.checkCard(run);
    this.setState('running');
  }

  // The texture of another graphics card would stay black.
  async checkCard(run) {
    const card = await electronCard();
    const { vendor, device } = run.hello;
    if (this.run !== run || !card || (card.vendorId === vendor && card.deviceId === device)) return;
    this.log(`Electron uses graphics card ${card.vendorId}/${card.deviceId}, the producer ${vendor}/${device}`);
    this.fallback('adapter-mismatch');
  }

  // The answer to a request, of which only the last one counts, or a change to CPU frames by the producer itself.
  onMode(run, { mode, why }) {
    if (run.modeRequests > 0) run.modeRequests--;
    if (run.modeRequests === 0 && mode === 'cpu') this.fallback(why ? `no-textures: ${String(why).slice(0, 200)}` : 'no-textures');
  }

  // ------------------------------------------------------------------ frames in shared textures
  onPool(run, message) {
    let pictures = null;
    if (run.channel) {
      // Also those that nobody needs any more: the next ones come after them.
      try {
        pictures = run.channel.take(run.hello.pid, message);
      } catch (e) {
        this.fallback(`import-error: ${String(e).slice(0, 120)}`);
        return;
      }
    }
    if (this.mode !== 'texture') {
      if (pictures) for (const picture of pictures) picture.release();
      return;
    }
    const old = this.pool;
    if (old && this.page && old.textures.length) this.retired.set(old.number, old);  // until the page lets go of it
    else if (old) releasePool(old);
    this.pool = { ...message, textures: [], pictures, number: 0 };
    if (!this.gpuTimer) this.showPool();
  }

  // Imports the producer's textures and gives the page its own references to them.
  showPool() {
    const { pool } = this;
    try {
      if (!pool.textures.length) {
        const handles = pool.pictures ? pool.pictures.map((picture) => picture.handle) : pool.handles.map(ntHandle);
        for (const handle of handles) pool.textures.push(this.importTexture(pool, handle));
      }
      pool.number = ++this.pools;
      this.toPage('pool', pool.number, pool.textures.map((texture) => texture.startTransferSharedTexture()));
    } catch (e) {
      this.fallback(`import-error: ${String(e).slice(0, 120)}`);
    }
  }

  importTexture(pool, handle) {
    const size = { width: pool.w, height: pool.h };
    return sharedTexture.subtle.importSharedTexture({ pixelFormat: pool.format, codedSize: size, visibleRect: { x: 0, y: 0, ...size },
      colorSpace: COLOR_SPACES[pool.colorSpace], timestamp: 0, handle });
  }

  // Every fence is taken, also that of a frame that nobody sees: the next one comes after it.
  onFrame(run, frame) {
    let fence = null;
    if (frame.fence) {
      try {
        fence = run.channel.takeFence(run.hello.pid, frame);
      } catch (e) {
        this.send(wire.release(frame.gen, frame.slot));
        this.fallback(`import-error: ${String(e).slice(0, 120)}`);
        return;
      }
    }
    if (!fence && !run.waiting) { this.showFrame(frame); return; }
    run.waiting++;
    run.shown = run.shown.then(() => this.finishFrame(run, frame, fence));  // one after the other: only one thread waits
  }

  // Waits for the picture, then shows it. Never throws: the frames that follow would wait for ever.
  async finishFrame(run, frame, fence) {
    let error = '';
    try {
      if (fence && this.run === run && this.mode === 'texture') error = await fence.wait(FENCE_MS); else if (fence) fence.release();
    } catch (e) {
      error = String(e);
    }
    run.waiting--;
    if (this.run !== run) return;
    try {
      if (!error) { run.lateFrames = 0; this.showFrame(frame); return; }
      if (++run.lateFrames >= MAX_LATE_FRAMES) this.fallback(`import-error: ${error}`);
      else this.refresh();  // the picture before it stays, and this one may have been the last
    } catch (e) {
      this.log(`frame ${frame.seq}:`, String(e));
    }
    this.send(wire.release(frame.gen, frame.slot));
  }

  showFrame(frame) {
    const { pool } = this;
    if (pool && pool.gen === frame.gen && pool.textures.length && this.toPage('frame', { ...frame, alpha: pool.alpha }, pool.number)) {
      this.slots.set(`${pool.number}:${frame.slot}`, { gen: frame.gen, slot: frame.slot, sentAt: Date.now(), drawn: this.drawn });
    } else {
      this.send(wire.release(frame.gen, frame.slot));
    }
  }

  onSlotFree(number, slot) {
    const key = `${number}:${slot}`;
    const frame = this.slots.get(key);
    if (!frame) return;  // taken back before
    this.slots.delete(key);
    this.send(wire.release(frame.gen, frame.slot));
  }

  onPoolFree(number) {
    const pool = this.retired.get(number);
    if (!pool) return;
    this.retired.delete(number);
    releasePool(pool);
  }

  // A page that draws other frames but keeps a texture would leave the producer without any.
  checkSlots() {
    const { slotTimeoutMs } = this.options;
    const isKept = (frame) => Date.now() - frame.sentAt > slotTimeoutMs && this.drawn > frame.drawn + 3;
    if (slotTimeoutMs > 0 && [...this.slots.values()].some(isKept)) this.fallback('slots-starved');
  }

  // What the page has is void: it is gone, or its textures are.
  takeBackFrames() {
    for (const frame of this.slots.values()) this.send(wire.release(frame.gen, frame.slot));
    this.slots.clear();
    for (const pool of this.retired.values()) releasePool(pool);
    this.retired.clear();
    this.cpuFrames = 0;
    this.nextCpuFrame = null;
  }

  dropPool() {
    const { pool } = this;
    this.dropImports();
    this.pool = null;
    if (pool) releasePool(pool);
  }

  // The page and this process let go of the textures. The producer's pictures stay, for another import.
  dropImports() {
    this.takeBackFrames();
    clearTimeout(this.gpuTimer);
    this.gpuTimer = null;
    if (!this.pool) return;
    releaseTextures(this.pool.textures);
    this.toPage('pool', 0, []);
  }

  // The imports are gone together with Electron's GPU process, but not the producer's textures.
  onGpuGone() {
    const { pool } = this;
    if (!pool) return;
    this.log('the GPU process is gone: the textures are imported again');
    this.dropImports();
    this.gpuTimer = setTimeout(() => {
      this.gpuTimer = null;
      this.showPool();
      this.refresh();
    }, GPU_RESTART_MS);
  }

  // CPU frames from now on.
  fallback(reason) {
    if (this.mode === 'cpu') return;
    this.log('CPU frames instead of textures:', reason);
    this.mode = 'cpu';
    this.fallbackReason = reason;
    this.dropPool();
    this.requestMode(reason);
    this.sendStatus();
    this.emit('fallback', reason);
  }

  // Electron can draw on another graphics card after its GPU process has ended. The pictures would stay empty there.
  setDriver(driver) {
    this.driver = driver;
    if (this.changedCard()) this.fallback(`adapter-mismatch: the page is drawn by "${driver}" now`);
  }

  changedCard() { return LINUX && this.run !== null && this.run.driver !== this.driver; }

  // Shared textures again after a fallback, where the system has them.
  retryTexture() {
    if (this.mode === 'texture' || !this.canShare) return;
    this.mode = 'texture';
    this.fallbackReason = '';
    if (this.changedCard()) { this.restart(); return; }
    this.requestMode();
    this.sendStatus();
  }

  requestMode(reason = '') {
    if (!this.run || !this.run.hello) return;
    this.run.modeRequests++;
    this.send(wire.setMode(this.mode === 'cpu', this.run.channel ? reason : ''));
  }

  // ------------------------------------------------------------------ frames as rows of pixels
  onCpuFrame(frame, rows) {
    if (this.cpuFrames >= MAX_CPU_FRAMES) this.nextCpuFrame = [frame, rows];
    else if (this.toPage('cpu-frame', frame, rows)) this.cpuFrames++;
  }

  onCpuFrameTaken() {
    const next = this.nextCpuFrame;
    this.nextCpuFrame = null;
    this.cpuFrames = Math.max(0, this.cpuFrames - 1);
    if (next) this.onCpuFrame(...next);
  }

  // ------------------------------------------------------------------ the page
  toPage(name, ...args) {
    if (!this.page || this.webContents.isDestroyed()) return false;
    this.webContents.send(CHANNEL, this.page, name, ...args);
    return true;
  }

  // An element shows this host from now on. It has nothing of what an earlier one got, also after a reload.
  attach(page, view, visible, driver = '') {
    this.page = page;
    this.setDriver(driver);
    this.takeBackFrames();
    this.setView(view);
    const wasVisible = this.view.visible;
    this.setPageVisible(visible);
    if (wasVisible) this.refresh();
    if (this.state === 'idle') { this.start(); return; }
    this.sendStatus();
    if (this.pool && this.pool.textures.length) this.showPool();
  }

  // Without an element nothing is drawn, but the producer goes on running.
  detach() {
    this.page = null;
    this.takeBackFrames();
    this.setPageVisible(false);
  }

  setView({ width, height, dpr }) {
    const { view } = this;
    if (width === view.width && height === view.height && dpr === view.dpr) return;
    Object.assign(view, { width, height, dpr });
    this.send(wire.resize(view));
  }

  setPageVisible(visible) {
    this.pageVisible = visible;
    this.updateVisible();
  }

  updateVisible() {
    const visible = this.pageVisible && this.windowVisible;
    if (visible === this.view.visible) return;
    this.view.visible = visible;
    this.send(wire.visibility(visible));
  }

  // A producer that hears again that it is visible sends its picture again.
  refresh() {
    if (this.view.visible) this.send(wire.visibility(true));
  }

  // For a window with `backgroundThrottling: false`: its page does not hear when it is hidden or minimised.
  watchWindow(window) {
    const update = () => {
      this.windowVisible = window.isVisible() && !window.isMinimized();
      this.updateVisible();
    };
    const names = ['show', 'hide', 'minimize', 'restore'];
    for (const name of names) window.on(name, update);
    this.unwatch = () => { for (const name of names) window.removeListener(name, update); };
    update();
  }
}

// ------------------------------------------------------------------ the pages' messages
// Any values, brought into the range that the producer takes.
function checkedView(view) {
  const { width, height, dpr } = view || {};
  const inRange = (value, low, high, otherwise) => (Number.isFinite(value) ? Math.min(high, Math.max(low, value)) : otherwise);
  return {
    width: Math.round(inRange(width, 1, MAX_SIDE, 1280)),
    height: Math.round(inRange(height, 1, MAX_SIDE, 720)),
    dpr: inRange(dpr, 0.1, 100, 1),
  };
}

const checkedDriver = (driver) => (typeof driver === 'string' ? driver.slice(0, 200) : '');

const FROM_PAGE = {
  detach: (host) => host.detach(),
  view: (host, view) => host.setView(checkedView(view)),
  visible: (host, visible) => host.setPageVisible(visible === true),
  input: (host, event) => host.send(wire.input(event)),
  app: (host, bytes) => { if (bytes instanceof Uint8Array && bytes.length <= wire.MAX_MESSAGE) host.send(wire.app(bytes)); },
  drawn: (host) => { host.drawn++; host.send(wire.ready()); },
  driver: (host, driver) => host.setDriver(checkedDriver(driver)),
  refresh: (host) => host.refresh(),
  'slot-free': (host, number, slot) => host.onSlotFree(number, slot),
  'pool-free': (host, number) => host.onPoolFree(number),
  'cpu-frame-taken': (host) => host.onCpuFrameTaken(),
  fallback: (host, reason) => host.fallback(String(reason).slice(0, 120)),
};

function findHost(webContents, matches) {
  for (const host of hosts) if (host.webContents === webContents && matches(host)) return host;
  return null;
}

// page: the number of the element that sends. Late messages of an element that is gone find no host.
function onPageMessage(event, page, name, ...args) {
  // Only the window's own document may use a viewport, not a frame inside it. A null sender is gone.
  if (typeof page !== 'string' || !event.senderFrame || event.senderFrame.parent) return;
  if (name === 'attach') {
    const [id, view, visible, driver] = args;
    const host = findHost(event.sender, (h) => h.id === id);
    if (!host) event.sender.send(CHANNEL, page, 'status', { state: 'no-host' });
    else if (host.page !== page) host.attach(page, checkedView(view), visible === true, checkedDriver(driver));
    return;
  }
  const host = findHost(event.sender, (h) => h.page === page);
  if (!host || !Object.hasOwn(FROM_PAGE, name)) return;
  try { FROM_PAGE[name](host, ...args); } catch (e) { host.log(`message ${name} of the page:`, String(e)); }
}

let ipcInstalled = false;
function installIpc() {
  if (ipcInstalled) return;
  ipcInstalled = true;
  ipcMain.on(CHANNEL, onPageMessage);
  app.on('child-process-gone', (_event, { type }) => { if (type === 'GPU') for (const host of hosts) host.onGpuGone(); });
  // Not before-quit: a window can still refuse to close then, and keeps its viewport.
  app.on('will-quit', () => { for (const host of hosts) host.leave(); });
  process.on('exit', () => { for (const host of hosts) host.leave(); });
}

module.exports = { SurfaceHost };
