'use strict';
// The package as an app gets it: package.json at the root of the repository, and only the files that it lists.
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const { createRequire } = require('node:module');
const os = require('node:os');
const path = require('node:path');

const ROOT = path.join(__dirname, '../../..');

test('an app finds the parts of the installed package', (t) => {
  const app = fs.realpathSync(fs.mkdtempSync(path.join(os.tmpdir(), 'hvp-app-')));
  t.after(() => fs.rmSync(app, { recursive: true, force: true }));
  const { name, files } = JSON.parse(fs.readFileSync(path.join(ROOT, 'package.json'), 'utf8'));
  const installed = path.join(app, 'node_modules', name), electron = path.join(app, 'node_modules/electron');
  for (const file of ['package.json', ...files.filter((name) => !name.includes('*'))]) fs.cpSync(path.join(ROOT, file), path.join(installed, file));
  fs.mkdirSync(electron);
  fs.writeFileSync(path.join(electron, 'index.js'), '');  // a stand-in

  const inApp = createRequire(path.join(app, 'main.js'));
  assert.equal(typeof inApp(name).SurfaceHost, 'function');
  for (const file of ['preload.js', 'hydra-viewport.js']) {
    assert.equal(inApp.resolve(`${name}/${file}`), path.join(installed, 'surface/electron', file));
  }
});
