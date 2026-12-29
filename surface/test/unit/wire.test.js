'use strict';
// The Electron adapter's messages against fixed bytes, the ones that library_test.cpp checks for the C++ side.
const test = require('node:test');
const assert = require('node:assert/strict');
const wire = require('../../electron/wire.js');

const u32 = (...values) => Buffer.from(new Uint32Array(values).buffer);
const hex = (text) => Buffer.from(text.replaceAll(' ', ''), 'hex');
const withHeader = (type, body) => Buffer.concat([u32(body.length, type), body]);

test('the messages to the producer', () => {
  const view = { width: 1280, height: 720, dpr: 1.25, visible: true };
  const pid = u32(process.pid).toString('hex');
  assert.deepEqual(wire.welcome(view, true), withHeader(101, hex(`01000000 ${pid} 00050000 d0020000 0000a03f 01 01`)));
  assert.deepEqual(wire.welcome({ ...view, visible: false }, false).subarray(-2), hex('00 00'));
  const caps = wire.CAP_CPU | wire.CAP_IOSURFACE;
  assert.deepEqual(wire.welcome(view, false, 2, caps), withHeader(101, hex(`02000000 ${pid} 00050000 d0020000 0000a03f 00 01 06000000`)));
  const target = { path: '/s', node: 'card', formats: [{ fourcc: 0x34325241, modifier: 0n }, { fourcc: 0x34325241, modifier: 0x0100000000000001n }] };
  const tail = '0200 2f73 0400 63617264 0200 41523234 0000000000000000 41523234 0100000000000001';
  assert.deepEqual(wire.welcome(view, false, 2, wire.CAP_CPU | wire.CAP_DMABUF, target).subarray(8 + 22), hex(`0a000000 ${tail}`));
  const long = { path: 'p'.repeat(108), node: 'n'.repeat(256), formats: Array(2000).fill(target.formats[0]) };
  assert.equal(wire.welcome(view, false, 2, wire.CAP_DMABUF, long).length, 8 + 26 + 2 + 2 + 2 + 12 * 1024);
  assert.deepEqual(wire.release(7, 3), withHeader(102, hex('07000000 03000000')));
  const event = { kind: 1, button: 2, mods: 5, buttons: 4, x: 10.5, y: 20.25, dx: -1, dy: 0.5, key: 'Shift' };
  const key = `5368696674 ${'00'.repeat(19)}`;
  assert.deepEqual(wire.input(event), withHeader(103, hex(`01 02 0500 04000000 00002841 0000a241 000080bf 0000003f ${key}`)));
  assert.deepEqual(wire.resize(view), withHeader(104, hex('00050000 d0020000 0000a03f')));
  assert.deepEqual([true, false].map(wire.visibility), [withHeader(105, hex('01')), withHeader(105, hex('00'))]);
  assert.deepEqual(wire.ready(), withHeader(106, hex('')));
  assert.deepEqual(wire.app(Buffer.from('any')), withHeader(107, Buffer.from('any')));
  assert.deepEqual([wire.setMode(true), wire.setMode(false)], [withHeader(108, hex('01')), withHeader(108, hex('00'))]);
  assert.deepEqual(wire.setMode(true, 'any'), withHeader(108, hex('01 616e79')));
  assert.equal(wire.setMode(true, `a${'é'.repeat(200)}`).toString('utf8', 9), `a${'é'.repeat(99)}`);
  assert.deepEqual(wire.quit(), withHeader(109, hex('')));
});

test('an input with any values has the right length and a closed key', () => {
  const wrong = { kind: 300, button: -1, mods: 1e9, buttons: -1, x: NaN, y: 'a', dx: {}, dy: null, key: 'é'.repeat(20) };
  for (const event of [{}, wrong, { key: {} }]) {
    const m = wire.input(event);
    assert.equal(m.length, 8 + 48);
    assert.equal(m.at(-1), 0);
  }
  assert.equal(wire.input({ key: 'é'.repeat(20) }).toString('utf8', 32).replace(/\0+$/, ''), 'é'.repeat(11));
});

test('the stream is split into messages, however its bytes arrive', () => {
  const frame = Buffer.concat([u32(7), Buffer.from('{"a":1}'), hex('01020304')]);
  const stream = Buffer.concat([withHeader(4, frame), withHeader(5, hex('')), withHeader(5, Buffer.from('any'))]);
  for (const size of [1, 7, 8, 9, stream.length]) {
    const got = [];
    const reader = new wire.Reader((type, body) => got.push([type, body]));
    for (let at = 0; at < stream.length; at += size) reader.push(stream.subarray(at, at + size));
    assert.deepEqual(got, [[4, frame], [5, hex('')], [5, Buffer.from('any')]]);
    assert.deepEqual(wire.parse(got[0][1]), { json: { a: 1 }, rows: hex('01020304') });
  }
});

test('a message that is too long is an error', () => {
  const reader = new wire.Reader(() => assert.fail('a message'));
  assert.throws(() => reader.push(u32(256 * 1024 * 1024 + 1, 5)), /a message of 268435457 bytes/);
});
