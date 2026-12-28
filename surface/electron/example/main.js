'use strict';
// A window with one viewport. `npm start` shows the test producer, `npm start -- <hydra_viewport_host> <scene> [<renderer>]`
// a USD scene.
const { app, BrowserWindow, dialog } = require('electron');
const path = require('node:path');
const { SurfaceHost } = require('../main.js');  // in an app: require('hydra-viewport-ipc-electron')

const TEST_PRODUCER = path.join(__dirname, '../../build', process.platform === 'win32' ? 'test_producer.exe' : 'test_producer');
const [program = TEST_PRODUCER, scene, renderer = 'HdStormRendererPlugin'] = process.argv.slice(2);

app.whenReady().then(() => {
  const window = new BrowserWindow({ width: 1280, height: 760, webPreferences: { preload: require.resolve('../preload.js') } });
  const host = new SurfaceHost({
    webContents: window.webContents,
    producerPath: path.resolve(program),
    producerArgs: scene ? ['--renderer', renderer, '--scene', path.resolve(scene)] : [],
  });
  host.on('failed', ({ reason, detail }) => dialog.showErrorBox('The viewport does not work', `${reason} ${detail}`));
  // Another page in this window could use the viewport too, and with it the producer.
  window.webContents.on('will-navigate', (event) => event.preventDefault());
  window.loadFile('index.html');
});
app.on('window-all-closed', () => app.quit());
