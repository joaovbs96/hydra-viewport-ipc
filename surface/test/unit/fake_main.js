'use strict';
// A main process for lifetime.test.js: starts a producer, then exits when it is told to.
const path = require('node:path');
const { Window, electron, until } = require('./stand_ins.js');
const { SurfaceHost } = require('../../electron/main.js');

const producerArgs = [path.join(__dirname, 'fake_producer.js'), 'slow-end'];
const host = new SurfaceHost({ webContents: new Window(), producerPath: process.execPath, producerArgs, log: () => {} });
host.attach('page', { width: 8, height: 8, dpr: 1 }, true);
until(() => host.run && host.run.framed).then(() => process.send('ready'));
process.on('message', () => { electron.app.emit('will-quit'); process.exit(0); });
