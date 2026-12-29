'use strict';
// The messages on the connection to the producer, versions 1 and 2 of the protocol. ../producer/src/protocol.h describes them.

const MIN_VERSION = 1, MAX_VERSION = 2;
// The ways of a frame, in the hello's capsMask and at the end of a welcome of version 2: Direct3D 11 textures, rows, IOSurfaces,
// dma-bufs.
const CAP_TEXTURE = 1, CAP_CPU = 2, CAP_IOSURFACE = 4, CAP_DMABUF = 8;
const MAX_PATH = 107, MAX_NODE = 255, MAX_FORMATS = 1024;  // of the end of a welcome with CAP_DMABUF
const MAX_REASON = 200;  // bytes
const MAX_MESSAGE = 256 * 1024 * 1024;  // bytes: a longer one means that the stream is out of step

// The types that a producer sends.
const FROM_PRODUCER = { hello: 1, pool: 2, frame: 3, cpuFrame: 4, app: 5, log: 7, mode: 8 };

function message(type, payload = Buffer.alloc(0)) {
  const header = Buffer.alloc(8);
  header.writeUInt32LE(payload.length, 0);
  header.writeUInt16LE(type, 4);
  return Buffer.concat([header, payload]);
}

// caps: the ways that this side takes, which version 1 cannot say. target: with CAP_DMABUF what it can import, { path, node,
// formats: [{ fourcc, modifier }] }.
function welcome(view, cpu, version = 1, caps = 0, target = null) {
  const b = Buffer.alloc(version > 1 ? 26 : 22);
  b.writeUInt32LE(version, 0);
  b.writeUInt32LE(process.pid, 4);
  b.writeUInt32LE(view.width, 8);
  b.writeUInt32LE(view.height, 12);
  b.writeFloatLE(view.dpr, 16);
  b.writeUInt8(cpu ? 1 : 0, 20);
  b.writeUInt8(view.visible ? 1 : 0, 21);
  if (version > 1) b.writeUInt32LE(caps, 22);
  return message(101, version > 1 && caps & CAP_DMABUF ? Buffer.concat([b, importTarget(target)]) : b);
}

function importTarget({ path, node, formats }) {
  const text = (value, most) => {
    const bytes = Buffer.from(value);
    const length = Buffer.alloc(2);
    if (bytes.length > most) return length;  // one that is too long is as good as none
    length.writeUInt16LE(bytes.length);
    return Buffer.concat([length, bytes]);
  };
  const list = formats.slice(0, MAX_FORMATS);
  const b = Buffer.alloc(2 + 12 * list.length);
  b.writeUInt16LE(list.length, 0);
  list.forEach(({ fourcc, modifier }, i) => {
    b.writeUInt32LE(fourcc, 2 + 12 * i);
    b.writeBigUInt64LE(modifier, 6 + 12 * i);
  });
  return Buffer.concat([text(path, MAX_PATH), text(node, MAX_NODE), b]);
}

function release(gen, slot) {
  const b = Buffer.alloc(8);
  b.writeUInt32LE(gen, 0);
  b.writeUInt32LE(slot, 4);
  return message(102, b);
}

// The values come from the page: numbers are cut to their fields, anything else becomes 0.
function input({ kind, button, mods, buttons, x, y, dx, dy, key = '' }) {
  const b = Buffer.alloc(48);
  b.writeUInt8(kind & 0xff, 0);
  b.writeUInt8(button & 0xff, 1);
  b.writeUInt16LE(mods & 0xffff, 2);
  b.writeUInt32LE(buttons >>> 0, 4);
  [x, y, dx, dy].forEach((value, i) => b.writeFloatLE(+value || 0, 8 + 4 * i));
  b.write(String(key), 24, 23);  // the last byte stays 0
  return message(103, b);
}

function resize(view) {
  const b = Buffer.alloc(12);
  b.writeUInt32LE(view.width, 0);
  b.writeUInt32LE(view.height, 4);
  b.writeFloatLE(view.dpr, 8);
  return message(104, b);
}

const visibility = (visible) => message(105, Buffer.from([visible ? 1 : 0]));
const ready = () => message(106);
const app = (bytes) => message(107, bytes);
// reason: a text for the producer's log.
function setMode(cpu, reason = '') {
  const b = Buffer.alloc(1 + MAX_REASON);
  b.writeUInt8(cpu ? 1 : 0, 0);
  return message(108, b.subarray(0, 1 + b.write(reason, 1)));  // cut between two characters
}
const quit = () => message(109);

// A message of the producer: its JSON and the bytes after it, the rows of a CPU frame.
function parse(body) {
  const end = 4 + body.readUInt32LE(0);
  return { json: JSON.parse(body.toString('utf8', 4, end)), rows: body.subarray(end) };
}

// Splits the producer's stream into messages.
class Reader {
  constructor(onMessage) {
    this.onMessage = onMessage;
    this.header = Buffer.alloc(8);
    this.part = this.header;  // what is being read: the header or a body
    this.filled = 0;
  }

  // Throws for a message that is too long.
  push(chunk) {
    for (let at = 0; at < chunk.length;) {
      const count = chunk.copy(this.part, this.filled, at);
      at += count;
      this.filled += count;
      if (this.filled < this.part.length) return;
      this.filled = 0;
      let body = this.part;
      if (body === this.header) {
        const length = this.header.readUInt32LE(0);
        if (length > MAX_MESSAGE) throw new Error(`a message of ${length} bytes`);
        body = Buffer.allocUnsafeSlow(length);  // with memory of its own: a frame goes to the page without a copy of others
        if (length) { this.part = body; continue; }
      }
      this.part = this.header;
      this.onMessage(this.header.readUInt16LE(4), body);
    }
  }
}

module.exports = {
  MIN_VERSION, MAX_VERSION, CAP_TEXTURE, CAP_CPU, CAP_IOSURFACE, CAP_DMABUF, MAX_MESSAGE, FROM_PRODUCER,
  welcome, release, input, resize, visibility, ready, app, setMode, quit,
  parse, Reader,
};
