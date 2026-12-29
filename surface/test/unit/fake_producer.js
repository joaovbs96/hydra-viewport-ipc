'use strict';
// Stand-in for a producer: prints its folder, draws nothing. Its argument: crash (at once), silent (never connects), late (300 ms),
// no-frame, frames, frames-crash, slow-end (works 300 ms, then writes $FAKE_END_FILE), deaf (does not end), cut (loses its
// connection and does not end), old-protocol, or scripted (sends what the app's messages say: JSON with type, json, rows in hex).
// $FAKE_HELLO: JSON with other values for its hello.
const fs = require('node:fs');
const net = require('node:net');
const { Reader } = require('../../electron/wire.js');

const mode = process.argv[2];
const pipe = process.argv[process.argv.indexOf('--hvp-pipe') + 1];
const HELLO = 1, CPU_FRAME = 4, APP = 107, QUIT = 109;

function message(type, json, rows = Buffer.alloc(0)) {
  const text = Buffer.from(JSON.stringify(json));
  const head = Buffer.alloc(12);
  head.writeUInt32LE(4 + text.length + rows.length, 0);
  head.writeUInt16LE(type, 4);
  head.writeUInt32LE(text.length, 8);
  return Buffer.concat([head, text, rows]);
}

function end(code) {
  if (mode === 'deaf' || mode === 'cut' || end.begun) return;
  end.begun = true;
  if (mode !== 'slow-end') process.exit(code);
  setTimeout(() => { if (process.env.FAKE_END_FILE) fs.writeFileSync(process.env.FAKE_END_FILE, 'ended'); process.exit(code); }, 300);
}

function connect() {
  const socket = net.connect(pipe, () => {
    const v = mode === 'old-protocol' ? 0 : 1;
    const more = JSON.parse(process.env.FAKE_HELLO || '{}');
    socket.write(message(HELLO, { v, adapter: 'fake', vendor: 1, device: 2, capsMask: 3, pid: process.pid, ...more }));
    if (/^(frames|slow-end|deaf)/.test(mode)) {
      setTimeout(() => socket.write(message(CPU_FRAME, { seq: 1, w: 1, h: 1, fmt: 'bgra8' }, Buffer.alloc(4))), 20);
    }
    if (mode === 'frames-crash') setTimeout(() => process.exit(9), 100);
    if (mode === 'cut') setTimeout(() => socket.destroy(), 20);
  });
  const reader = new Reader((type, body) => {
    if (type === QUIT) end(0);
    if (type !== APP || mode !== 'scripted') return;
    const { type: answer, json, rows = '' } = JSON.parse(body);
    socket.write(message(answer, json, Buffer.from(rows, 'hex')));
  });
  socket.on('data', (data) => reader.push(data));
  socket.on('error', () => end(1));
  socket.on('close', () => end(0));
}

console.log(process.cwd());
if (mode === 'crash') process.exit(7);
setInterval(() => {}, 1000);
if (mode !== 'silent') setTimeout(connect, mode === 'late' ? 300 : 0);
