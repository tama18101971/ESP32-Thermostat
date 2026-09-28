// Проверка целостности Web UI без браузера: ищет следы порчи кодировки
// и проверяет, что ключевые элементы нового UI присутствуют.
// Запуск:  node tools/check_ui.js
const fs = require('fs');
const path = require('path');

const root = path.join(__dirname, '..');
const read = (p) => fs.readFileSync(path.join(root, p), 'utf8');

let failed = 0;
const check = (name, cond) => {
  console.log((cond ? 'OK   ' : 'FAIL ') + name);
  if (!cond) failed++;
};

const js = read('data/app.js');
const html = read('data/index.html');
const css = read('data/style.css');

// --- 1. Символы, которые раньше терялись при перекодировке ----------------
check('arrow in apInfo (escaped)', js.includes('\\u2192'));
check('arrow in backoff comment', js.includes('backoff 1с → 2с'));
check('lock emoji (escaped)', js.includes('\\u{1F512}'));
check('signal bars (escaped)', js.includes('\\u2582'));
check('no bare ">" used as arrow', !/\$\{wf\.apSsid\} > /.test(js));

// --- 2. Уведомления --------------------------------------------------------
check('toast has level param', /function toast\(msg, level = 'info'\)/.test(js));
check('toast error does not auto-hide', /if \(kind !== 'error'\)/.test(js));
check('toast has close button', /toast-x/.test(js) && /node\.appendChild\(close\)/.test(js));
check('SAFE MODE raises error', /'SAFE MODE[^']*'\s*,\s*'error'/.test(js));
// ВНИМАНИЕ: текст сообщения не содержит имени режима ('Оба датчика
// потеряны…'), а условие — содержит. Проверяем по условию ветки.
check('SENSOR BACKUP raises warn',
      /s\.mode === 'SENSOR BACKUP'\) \{\s*toast\([^)]*'warn'\)/.test(js));
check('mode transition guarded', /prevMode !== undefined && prevMode !== s\.mode/.test(js));
check('websocket updates sensor0/1', /merged\.sensor0 = !!d\.s0/.test(js));
check('stale #toast removed from html', !html.includes('id="toast"'));

// --- 3. Стили --------------------------------------------------------------
check('.toasts container styled', /\.toasts \{/.test(css));
check('.toast-error styled', /\.toast-error\s*\{/.test(css));
check('.toast-x styled', /\.toast-x \{/.test(css));

// --- 4. График и остальные функции ----------------------------------------
check('range switch present in html', html.includes('id="range24"') && html.includes('id="range6d"'));
check('export button present', html.includes('id="btnExport"'));
check('OTA link present', html.includes('id="btnUpdate"'));
check('danger zone separated', html.includes('Danger zone'));
check('setRange wired', /setRange\('6d'\)/.test(js));
check('graph history loader', /loadGraphHistory/.test(js));

// --- 5. Отсутствие mojibake ------------------------------------------------
const mojibake = /Ð[-ÿ]|â€|Ã[-ÿ]/;
check('no mojibake in app.js', !mojibake.test(js));
check('no mojibake in index.html', !mojibake.test(html));
check('no mojibake in style.css', !mojibake.test(css));

console.log(failed ? `\n${failed} check(s) FAILED` : '\nAll UI checks passed');
process.exit(failed ? 1 : 0);