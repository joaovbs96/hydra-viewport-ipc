'use strict';
// Checks in Electron, without showing a window, that the host's frames on the graphics card are those that it sends as rows of
// pixels: at some sizes, after many new sizes and after the view has turned. On Linux it also counts the open descriptors.
//
//   npx electron hydra-host/test/electron_test.js [--shared] <hydra_viewport_host> <its arguments>
//
// With `--shared` it fails when the frames do not stay on the graphics card; without it, it prints why they do not. The scene has
// to give the same picture each time. It needs a graphics card, and on Linux and macOS the add-on of surface/electron/native.
const { app, BrowserWindow } = require('electron');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const { SurfaceHost } = require('../../surface/electron/main.js');

const ELECTRON = path.join(__dirname, '../../surface/electron');
const SIZES = [[640, 480], [1283, 721], [1920, 1080], [333, 700]];
const LIMIT_MS = 60000;
const STILL_MS = 1500;  // without another frame, a picture is the last one

const given = process.argv.slice(process.argv.findIndex((arg) => path.resolve(arg) === __filename) + 1);
const mustShare = given[0] === '--shared';
const [producerPath, ...producerArgs] = given.slice(mustShare ? 1 : 0);

app.commandLine.appendSwitch('force-color-profile', 'srgb');  // the host's colours, whatever the profile of the screen
app.on('window-all-closed', () => {});  // another window follows
const sleep = (ms) => new Promise((resolve) => { setTimeout(resolve, ms); });

async function open(forceCpu) {
  const window = new BrowserWindow({ width: 640, height: 480, show: false, useContentSize: true,
    webPreferences: { offscreen: { deviceScaleFactor: 1 }, preload: path.join(ELECTRON, 'preload.js') } });
  const view = { window, image: null, paintedAt: 0 };
  window.webContents.on('paint', (_event, _rect, image) => { view.image = image; view.paintedAt = Date.now(); });
  view.host = new SurfaceHost({ webContents: window.webContents, producerPath, producerArgs, forceCpu });
  await window.loadFile(path.join(ELECTRON, 'example/index.html'));
  view.page = (code) => window.webContents.executeJavaScript(code);
  await view.page(`{
    window.seen = { count: 0, size: [], modes: [] };
    document.querySelector('hydra-viewport').addEventListener('nv-frame', ({ detail: { width, height, mode } }) => {
      seen.count++;
      seen.size = [width, height];
      if (!seen.modes.includes(mode)) seen.modes.push(mode);
    });
  }`);
  return view;
}

async function close({ window, host }) {
  const { child } = host.run;
  await host.stop();
  assert.equal(child.exitCode, 0);
  window.destroy();
}

const isEmpty = (rows) => rows.every((v, i) => v === rows[i % 4]);

// The bytes of the last picture of this size. Without a window Electron sometimes shows an empty canvas after it was drawn, also
// with rows of pixels, until the next frame: an empty picture is asked for once more.
async function lastPicture(view, size) {
  view.window.setContentSize(...size);
  const rows = await stillPicture(view, size);
  if (!isEmpty(rows)) return rows;
  console.log(`${size.join('x')}: empty, once more`);
  view.host.refresh();
  return stillPicture(view, size);
}

async function stillPicture(view, size) {
  let count = -1, since = 0;
  for (const end = Date.now() + LIMIT_MS; Date.now() < end; await sleep(50)) {
    const seen = await view.page('seen');
    const painted = view.image ? Object.values(view.image.getSize()) : [];
    if (String(seen.size) !== String(size) || String(painted) !== String(size) || seen.count !== count) {
      count = seen.count;
      since = Date.now();
    } else if (Date.now() - Math.max(since, view.paintedAt) > STILL_MS) {
      return Buffer.from(view.image.toBitmap());
    }
  }
  throw new Error(`no last picture of ${size.join('x')}`);
}

function assertSame(picture, rows, what) {
  let most = 0, count = 0;
  for (let i = 0; i < rows.length; i++) {
    const difference = Math.abs(picture[i] - rows[i]);
    if (difference) count++;
    if (difference > most) most = difference;
  }
  assert.ok(picture.length === rows.length && !count, `${what}: ${count} bytes differ, by ${most} at most`);
  assert.ok(!isEmpty(rows), `${what}: the picture has one colour`);
}

// The descriptors of shared pictures in all of Electron's processes.
function sharedDescriptors() {
  let count = 0;
  for (const { pid } of app.getAppMetrics()) {
    let names = [];
    try { names = fs.readdirSync(`/proc/${pid}/fd`); } catch { /* it has gone */ }
    for (const name of names) {
      try { if (fs.readlinkSync(`/proc/${pid}/fd/${name}`).includes('dmabuf')) count++; } catch { /* closed */ }
    }
  }
  return count;
}

async function check() {
  assert.ok(producerPath, 'the path of hydra_viewport_host is missing');
  const inRows = await open(true);
  const rows = [];
  for (const size of SIZES) rows.push(await lastPicture(inRows, size));
  assert.deepEqual(await inRows.page('seen.modes'), ['cpu']);
  await close(inRows);

  const view = await open(false);
  for (const [i, size] of SIZES.entries()) assertSame(await lastPicture(view, size), rows[i], size.join('x'));
  await lastPicture(view, SIZES[0]);
  const before = sharedDescriptors();
  for (let i = 0; i < 60; i++) {
    view.window.setContentSize(320 + i * 7 % 900, 240 + i * 13 % 700);
    await sleep(i % 4 * 25);
  }
  assertSame(await lastPicture(view, SIZES[0]), rows[0], 'after many sizes');
  const after = sharedDescriptors();
  assert.ok(after <= before, `${before} descriptors of pictures, ${after} after many sizes`);

  const { count } = await view.page('seen');
  const input = (type, x) => view.window.webContents.sendInputEvent({ type, x, y: 200, button: 'left', clickCount: 1,
    modifiers: type === 'mouseMove' ? ['leftButtonDown'] : [] });
  input('mouseDown', 200);
  for (let i = 0; i < 200; i++) { input('mouseMove', 200 + i % 100); await sleep(8); }
  input('mouseUp', 200);
  assert.ok((await view.page('seen')).count > count + 10, 'the view does not turn');

  const reason = view.host.fallbackReason;
  console.log(reason ? `rows of pixels: ${reason}` : 'shared pictures');
  if (mustShare) assert.equal(reason, '');
  if (!reason) assert.deepEqual(await view.page('seen.modes'), ['texture']);
  await close(view);
}

app.whenReady().then(check).then(() => { console.log('all right'); app.exit(0); }, (e) => { console.error(e); app.exit(1); });
