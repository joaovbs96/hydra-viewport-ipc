'use strict';
// The adapter in Electron itself, without showing a window: the picture, a new size, a message, the input and the end.
// Needs a build of the surface, or a test producer in HVP_TEST_PRODUCER. The README says how to run it.
const { app, BrowserWindow } = require('electron');
const assert = require('node:assert/strict');
const path = require('node:path');
const { isDeepStrictEqual } = require('node:util');
const { SurfaceHost } = require('../electron/main.js');

const PROGRAM = process.platform === 'win32' ? 'test_producer.exe' : 'test_producer';
const PRODUCER = process.env.HVP_TEST_PRODUCER || path.join(__dirname, '../build', PROGRAM);

app.commandLine.appendSwitch('force-color-profile', 'srgb');  // the producer's colours, whatever the profile of the screen

async function waitFor(expected, read) {
  let value;
  for (const end = Date.now() + 30000; Date.now() < end;) {
    value = await read();
    if (isDeepStrictEqual(value, expected)) return;
    await new Promise((resolve) => { setTimeout(resolve, 20); });
  }
  assert.deepEqual(value, expected);
}

async function check() {
  const window = new BrowserWindow({ width: 640, height: 400, show: false,
    webPreferences: { offscreen: { deviceScaleFactor: 1 }, preload: require.resolve('../electron/preload.js') } });
  const { webContents } = window;
  let image = null;
  webContents.on('paint', (_event, _rect, painted) => { image = painted; });
  const host = new SurfaceHost({ webContents, producerPath: PRODUCER });
  await window.loadFile(path.join(__dirname, '../electron/example/index.html'));
  const page = (code) => webContents.executeJavaScript(code);
  await page(`{
    const viewport = document.querySelector('hydra-viewport');
    window.messages = [];
    viewport.addEventListener('nv-frame', ({ detail }) => { window.frameSize = [detail.width, detail.height]; });
    viewport.addEventListener('nv-app', ({ detail }) => messages.push(new TextDecoder().decode(detail.bytes)));
  }`);

  // The pattern has a square of 60 pixels in each corner, the left ones after 24 columns.
  const corners = () => {
    const { width, height } = image.getSize();
    const rows = image.toBitmap();  // bgra8
    const pixel = (x, y) => [...rows.subarray(4 * (y * width + x), 4 * (y * width + x) + 3)].reverse().join(' ');
    return [pixel(30, 5), pixel(width - 5, 5), pixel(30, height - 5), pixel(width - 5, height - 5)];
  };
  const showsPicture = (...size) => waitFor([size, ['255 0 0', '0 255 0', '0 0 255', '255 255 255']],
    async () => [await page('window.frameSize'), image && corners()]);
  await showsPicture(640, 400);
  window.setContentSize(500, 300);
  await showsPicture(500, 300);

  await page('document.querySelector("hydra-viewport").sendApp("a text")');
  for (const event of [
    { type: 'mouseDown', x: 100, y: 50, button: 'left', clickCount: 1 },
    { type: 'mouseUp', x: 100, y: 50, button: 'left', clickCount: 1 },
    { type: 'mouseWheel', x: 100, y: 50, deltaX: 0, deltaY: -40 },
    { type: 'keyDown', keyCode: 'Up', modifiers: ['shift'] },
    { type: 'keyUp', keyCode: 'Up', modifiers: ['shift'] },
  ]) webContents.sendInputEvent(event);
  await waitFor(['echo:a text', 'input:1:100:50::0', 'input:2:100:50::0', 'input:4:100:50::0', 'input:5:0:0:ArrowUp:1',
    'input:6:0:0:ArrowUp:1'], () => page('messages'));

  assert.equal(host.fallbackReason, '');  // Windows: the frames came as shared textures
  const { child } = host.run;
  await host.stop();
  assert.equal(child.exitCode, 0);
}

app.whenReady().then(check).then(() => { console.log('all right'); app.exit(0); }, (e) => { console.error(e); app.exit(1); });
