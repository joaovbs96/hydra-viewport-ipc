'use strict';
// The adapter with the real test producer and its CPU frames; Electron and the page are stand-ins. Build the surface first, or
// name a test producer in HVP_TEST_PRODUCER.
const test = require('node:test');
const assert = require('node:assert/strict');
const path = require('node:path');
const { Window, sockets, until } = require('./stand_ins.js');
const { SurfaceHost } = require('../../electron/main.js');

const PROGRAM = process.platform === 'win32' ? 'test_producer.exe' : 'test_producer';
const PRODUCER = process.env.HVP_TEST_PRODUCER || path.join(__dirname, '../../build', PROGRAM);
const RED = [0, 0, 255, 255], GREEN = [0, 255, 0, 255], BLUE = [255, 0, 0, 255], WHITE = [255, 255, 255, 255];  // as bgra8

test('the test producer: pictures, a new size, messages, a crash and the end', async (t) => {
  const window = new Window();
  const host = new SurfaceHost({ webContents: window, producerPath: PRODUCER, producerArgs: ['--no-gpu'], forceCpu: true,
    restartDelaysMs: [10], log: () => {} });
  t.after(() => host.stop());
  const element = window.element({ width: 320, height: 200 });

  // The pattern has a square of 60 pixels in each corner, the left ones after 24 columns.
  async function assertPicture(width, height) {
    await until(() => host.state === 'running' || host.state === 'failed');
    assert.equal(host.failure, null);
    do await window.drawNext(element); while (element.frames.at(-1).width !== width);
    const { frame, metadata, ...rest } = element.frames.at(-1);
    assert.deepEqual(rest, { width, height, mode: 'cpu' });
    assert.ok(JSON.parse(metadata).t0 > 0);
    const rows = element.canvas.drawn.at(-1);
    assert.equal(rows.length, 4 * width * height);
    const pixel = (x, y) => [...rows.subarray(4 * (y * width + x), 4 * (y * width + x) + 4)];
    const corners = [pixel(30, 5), pixel(width - 5, 5), pixel(30, height - 5), pixel(width - 5, height - 5)];
    assert.deepEqual(corners, [RED, GREEN, BLUE, WHITE]);
    return frame;
  }

  await assertPicture(320, 200);
  element.setView({ width: 200, height: 160, dpr: 1 });
  const before = await assertPicture(200, 160);

  element.sendApp(Buffer.from('any'));
  element.input({ kind: 1, button: 0, mods: 1, buttons: 1, x: 10, y: 20, dx: 0, dy: 0 });
  await until(() => element.messages.length === 2);
  assert.deepEqual(element.messages.map(String), ['echo:any', 'input:1:10:20::1']);

  const first = host.run;
  first.child.kill('SIGKILL');
  await until(() => host.run && host.run !== first);
  assert.ok(await assertPicture(200, 160) < before, 'it counts its frames from zero');

  const { child } = host.run;
  await host.stop();
  assert.deepEqual([child.exitCode, child.signalCode, sockets()], [0, null, []]);
});
