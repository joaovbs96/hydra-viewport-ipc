'use strict';
// Frames that stay on the graphics card on macOS and Linux. A producer's pictures come as Mach ports or descriptors, which Node
// cannot receive, so this needs an add-on. It is in native/build when native/build.sh has built it here, or in native/prebuilt.
// Without one the frames come as rows of pixels.
const fs = require('node:fs');
const { createRequire } = require('node:module');
const os = require('node:os');
const path = require('node:path');
const wire = require('./wire.js');

const ADDONS = ['./native/build/share.node', `./native/prebuilt/${process.platform}-${process.arch}.node`];
const TARGET_MS = 5000;  // for the driver to say what it can read
// DRM's names of the formats that a pool can have.
const fourcc = (text) => Buffer.from(text).readUInt32LE();
const FOURCC = { bgra: fourcc('AR24'), rgba: fourcc('AB24'), rgbaf16: fourcc('AB4H') };
const LINEAR = 0n;
const MAX_SIDE = 16384, MAX_OFFSET = 2 ** 32 - 1;  // of a picture, as in the producer

let addon;  // null when there is none that works

function load(log) {
  if (addon !== undefined) return addon;
  addon = null;
  // Not a plain require: a bundler would look for the files, which most apps do not have.
  const requireHere = createRequire(__filename);
  for (const file of ADDONS) {
    try {
      addon = requireHere(file);
      break;
    } catch (e) {
      if (e.code !== 'MODULE_NOT_FOUND') log('the add-on for shared pictures does not load:', String(e));
    }
  }
  return addon;
}

// Whether there is an add-on that works.
const isAvailable = (log) => load(log) !== null;

// A folder that only this user can open, for a socket. The path of a socket has at most 103 bytes on macOS.
function makeFolder() {
  const temporary = Buffer.byteLength(os.tmpdir()) < 80 ? os.tmpdir() : '/tmp';
  return fs.mkdtempSync(path.join(temporary, 'hvp-'));
}

// A way for the pictures of one producer, for one start of it. Null without the add-on. Throws when the pictures cannot be shared.
// driver: what draws the page, in the words of preload.js. gpuProcess: the id of Electron's GPU process.
async function open(log, driver, gpuProcess, native = load(log)) {
  if (!native) return null;
  if (process.platform === 'darwin') return new SurfaceChannel(native);
  return new DmabufChannel(native, await importTarget(native, renderNode(driver, openNodes(gpuProcess))));
}

// ------------------------------------------------------------------ macOS
class SurfaceChannel {
  cap = wire.CAP_IOSURFACE;
  target = null;
  #native;
  #channel;

  constructor(native) {
    this.#native = native;
    this.#channel = native.open();
  }

  // Calls start(), which starts the producer with node:child_process, and returns what it returns.
  spawn(start) { return this.#native.withChild(this.#channel, start); }

  // The pictures of a pool that process `pid` has announced: { handle, release() } for each slot, with the handle for
  // Electron's importSharedTexture. Those of earlier pools are left out. Throws when the pictures are missing or are others
  // than announced.
  take(pid, { gen, w, h, format, buffers }) {
    const pictures = this.#native.take(this.#channel, pid, gen, buffers.length);
    const other = pictures.find((p) => p.width !== w || p.height !== h || p.format !== format);
    if (other) {
      for (const { held } of pictures) this.#native.free(held);
      throw new Error(`a picture of ${other.width}x${other.height} ${other.format || 'unknown'}, not ${w}x${h} ${format}`);
    }
    // More than one release() does no harm.
    return pictures.map(({ ioSurface, held }) => ({ handle: { ioSurface }, release: () => this.#native.free(held) }));
  }

  // The pictures that were taken stay.
  close() { this.#native.free(this.#channel); }
}

// ------------------------------------------------------------------ Linux
// By ANGLE's name of the maker.
const PCI_VENDORS = { 'NVIDIA Corporation': 0x10de, NVIDIA: 0x10de, Intel: 0x8086, AMD: 0x1002 };

// The render node of the graphics card that the page is drawn on. app.getGPUInfo() does not tell: with two cards it can call the
// one active that Electron does not use, and pictures of that one stay empty. Of two cards of one maker it is the one that the
// GPU process has open. Throws when that is not exactly one.
function renderNode(driver, open, folder = '/sys/class/drm') {
  const [, maker] = /^ANGLE \(([^,]+),/.exec(driver) || [];
  if (!Object.hasOwn(PCI_VENDORS, maker || '')) throw new Error(`Electron's graphics card is not known: "${driver}"`);
  const nodes = fs.readdirSync(folder).filter((name) => {
    if (!/^renderD\d+$/.test(name)) return false;
    try { return Number(fs.readFileSync(path.join(folder, name, 'device/vendor'), 'utf8')) === PCI_VENDORS[maker]; } catch { return false; }
  }).map((name) => `/dev/dri/${name}`);
  const found = nodes.length > 1 ? nodes.filter((node) => open.includes(node)) : nodes;
  if (found.length !== 1) throw new Error(`${found.length} graphics cards could be Electron's: "${driver}"`);
  return found[0];
}

// The render nodes that a process has open. None when that cannot be read.
function openNodes(pid, folder = '/proc') {
  const files = path.join(folder, String(pid), 'fd');
  let names = [];
  try { names = fs.readdirSync(files); } catch { /* it has ended, or is another user's */ }
  const targets = names.map((name) => { try { return fs.readlinkSync(path.join(files, name)); } catch { return ''; } });
  return [...new Set(targets)].filter((target) => /^\/dev\/dri\/renderD\d+$/.test(target));
}

// What Electron can import, by render node. The driver is asked once, and again only after an error.
const targets = new Map();
function importTarget(native, node) {
  if (!targets.has(node)) {
    const target = new Promise((resolve, reject) => {
      native.formats(node, (error, formats) => { if (error) reject(new Error(error)); else resolve({ node, formats }); });
    });
    targets.set(node, target);
    target.catch(() => targets.delete(node));
  }
  // A late answer is for the next producer. Asking again would only make another thread wait for the driver.
  let timer;
  const limit = new Promise((_resolve, reject) => {
    timer = setTimeout(() => reject(new Error(`the driver of ${node} does not answer`)), TARGET_MS);
  });
  return Promise.race([targets.get(node), limit]).finally(() => clearTimeout(timer));
}

class DmabufChannel {
  cap = wire.CAP_DMABUF;
  target;  // for the welcome
  #native;
  #channel;
  #folder = makeFolder();

  constructor(native, target) {
    this.#native = native;
    this.target = { ...target, path: path.join(this.#folder, 'p') };
    try { this.#channel = native.open(this.target.path); } catch (e) { this.#removeFolder(); throw e; }
  }

  // The producer finds the socket by its path.
  spawn(start) { return start(); }

  // As above. Electron takes what it gets, so whatever does not fit is refused here.
  take(pid, { gen, w, h, format, fourcc: code, modifier, buffers }) {
    const pictures = this.#native.take(this.#channel, pid, gen, buffers.length);
    this.#removeFolder();  // it is connected
    try {
      if (code !== FOURCC[format]) throw new Error(`the DRM format ${code} for ${format}`);
      const drmModifier = BigInt(`0x${modifier}`);
      if (!this.target.formats.some((f) => f.fourcc === code && f.modifier === drmModifier)) throw new Error(`the layout ${modifier}, which nobody offered`);
      const check = (name, value, low, high) => {
        if (!Number.isInteger(value) || value < low || value > high) throw new Error(`a picture with the ${name} ${value}`);
      };
      check('width', w, 1, MAX_SIDE);
      check('height', h, 1, MAX_SIDE);
      const bytes = w * (format === 'rgbaf16' ? 8 : 4);
      return pictures.map(({ fd, size, held }, i) => {
        const { stride, offset } = buffers[i];
        check('stride', stride, 1, MAX_OFFSET);
        check('offset', offset, 0, size ? size - 1 : MAX_OFFSET);
        const end = offset + stride * h;
        if (drmModifier === LINEAR && (stride < bytes || (size && end > size))) throw new Error(`a picture of ${size} bytes, not ${end}`);
        const plane = { fd, stride, offset, size: (size || end) - offset };
        // Electron reads the modifier as a decimal number, and makes a descriptor of its own.
        const nativePixmap = { planes: [plane], modifier: String(drmModifier), supportsZeroCopyWebGpuImport: false };
        return { handle: { nativePixmap }, release: () => this.#native.free(held) };
      });
    } catch (e) {
      for (const { held } of pictures) this.#native.free(held);
      throw e;
    }
  }

  // The fence of a frame that process `pid` has announced. wait(ms) gives a promise for why that failed, or ''. One of the two
  // has to be called.
  takeFence(pid, { gen, seq }) {
    const fence = this.#native.takeFence(this.#channel, pid, gen, seq);
    return {
      wait: (ms) => new Promise((resolve) => {
        try { this.#native.wait(fence, ms, resolve); } catch (e) { resolve(String(e)); }
      }),
      release: () => this.#native.free(fence),
    };
  }

  close() {
    this.#native.free(this.#channel);
    this.#removeFolder();
  }

  #removeFolder() { fs.rmSync(this.#folder, { recursive: true, force: true }); }
}

module.exports = { DmabufChannel, SurfaceChannel, importTarget, isAvailable, makeFolder, open, openNodes, renderNode };
