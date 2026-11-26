// Проверка активного Web UI ESP32/ESP32-C3 без браузера.
// Поведенческие проверки транспорта и графиков находятся в aura-orbit-check
// и тестах aura-orbit-*.test.mjs.
// Запуск: node tools/check_ui32.js
'use strict';

const fs = require('fs');
const path = require('path');
const zlib = require('zlib');

const root = path.join(__dirname, '..');
const read = file => fs.readFileSync(path.join(root, file), 'utf8');
const readBytes = file => fs.readFileSync(path.join(root, file));
let failed = 0;
const check = (name, passed) => {
  console.log((passed ? 'OK   ' : 'FAIL ') + name);
  if (!passed) failed++;
};

const assets = ['style.css', 'app.js', 'climate.js', 'graph.js', 'history.js',
  'schedule.js', 'sensors.js', 'system.js'];
const html = read('data32/index.html');
const app = read('data32/app.js');
const css = read('data32/style.css');
const version = /const UI_VERSION\s*=\s*'([0-9A-Za-z.-]+)'/.exec(app)?.[1];

check('all active UI assets exist',
  ['index.html', ...assets, 'favicon.ico', 'favicon.svg'].every(file =>
    fs.existsSync(path.join(root, 'data32', file))));
check('UI_VERSION is declared', Boolean(version));
if (version) {
  check('HTML cache keys match UI_VERSION', assets.every(file =>
    html.includes(`/${file}?v=${version}`)));
}

const references = Array.from(html.matchAll(/(?:src|href)=["']([^"']+)["']/g), match => match[1]);
check('HTML references only local or embedded assets', references.every(reference =>
  reference.startsWith('/') || reference.startsWith('#') || reference.startsWith('data:')));
check('CSS has no remote imports or assets',
  !/@import\s+[^;]*https?:\/\/|url\(\s*["']?https?:\/\//i.test(css));

const web = read('src/web/web.cpp');
const servedFiles = [...assets, 'favicon.ico', 'favicon.svg'];
check('firmware serves every UI file', servedFiles.every(file =>
  web.includes(`g_server.on("/${file}"`) && web.includes(`serveFile("/${file}"`)));
check('transport module is connected to the application',
  read('data32/climate.js').includes('createTransport') && app.includes('createTransport({'));

for (const file of ['index.html', ...assets]) {
  let matches = false;
  try {
    matches = zlib.gunzipSync(readBytes(`data32/${file}.gz`)).equals(readBytes(`data32/${file}`));
  } catch (error) {
    matches = false;
  }
  check(`${file}.gz matches its source`, matches);
}

console.log(failed ? `\nFAILED: ${failed}` : '\nAll UI32 checks passed');
process.exit(failed ? 1 : 0);
