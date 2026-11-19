// Проверка целостности Web UI 4.x (data32/, ESP32/ESP32-C3) без браузера.
// Зеркало tools/check_ui.js для эталонного UI 2.x (data/, ESP8266):
// тот охраняет старый интерфейс, этот — новый. Оба запускаются вручную.
//
// Что охраняется:
//   1) контракт с прошивкой (WS-порт и поля кадра, X-Auth-Token, градусы в
//      PUT /api/schedule, sc 0..3, двойное место activeSetpoint);
//   2) автономность: ни одной внешней ссылки (CDN запрещены лимитом LittleFS
//      и офлайн-требованием);
//   3) темы: color-scheme в обеих темах, тема применяется до стилей;
//   4) механика версий: ?v= в index.html обязан равняться UI_VERSION
//      (gzip_data.py синхронизирует, но проверка ловит ручную правку);
//   5) ленивость: «Главная» не тянет graph/history/schedule — их данные
//      грузят только свои страницы.
//
// Запуск:  node tools/check_ui32.js
const fs = require('fs');
const path = require('path');

const root = path.join(__dirname, '..');
const read = (p) => fs.readFileSync(path.join(root, p), 'utf8');

let failed = 0;
const check = (name, cond) => {
  console.log((cond ? 'OK   ' : 'FAIL ') + name);
  if (!cond) failed++;
};

const FILES = ['index.html', 'style.css', 'app.js', 'climate.js', 'graph.js',
               'history.js', 'schedule.js', 'sensors.js', 'system.js'];

// --- 0. Все файлы на месте (белый список маршрутов web.cpp их ждёт) --------
for (const f of FILES) {
  check('exists data32/' + f, fs.existsSync(path.join(root, 'data32', f)));
}

const html = read('data32/index.html');
const css = read('data32/style.css');
const js = read('data32/app.js');
const climate = read('data32/climate.js');
const graph = read('data32/graph.js');
const history = read('data32/history.js');
const schedule = read('data32/schedule.js');
const sensors = read('data32/sensors.js');
const system = read('data32/system.js');
const all = [html, css, js, climate, graph, history, schedule, sensors, system];

// --- 1. Кодировка: типовые побитые последовательности -----------------------
const mojibake = /[ÃÐ][-¿]|â/;
check('no mojibake in UI32', all.every((t) => !mojibake.test(t)));

// --- 2. Офлайн: ни одной внешней ссылки на ресурс ---------------------------
// Разрешены только относительные пути и data:-URI. http(s):// может встретиться
// в ТЕКСТАХ подсказок (http://<mdns>.local строится строкой) — поэтому смотрим
// именно загрузку ресурсов: src=, href=, @import, url(, fetch/XHR на внешний.
const external = /(?:src|href)\s*=\s*["']https?:\/\//i;
const cssExternal = /@import|url\(\s*["']?https?:/i;
check('no external src/href', !external.test(html) && !external.test(css));
check('no external css import/url', all.every((t) => !cssExternal.test(t)));
check('no CDN fetch in JS', ![js, climate, graph, history, schedule, sensors, system]
  .some((t) => /fetch\(\s*["'`]https?:/.test(t)));

// --- 3. Контракт WebSocket и API --------------------------------------------
check('ws url is ws://<host>:81/', /new WebSocket\(`ws:\/\/\$\{location\.hostname\}:81\/`\)/.test(js));
check('auth header is X-Auth-Token', js.includes("h['X-Auth-Token'] = t"));
check('live merge: d.s0 -> sensor0', /merged\.sensor0 = !!d\.s0/.test(js));
check('live merge: d.sp -> setpoint', /setpoint: d\.sp/.test(js));
check('live merge: d.as -> activeSetpoint', /merged\.activeSetpoint = d\.as/.test(js));
check('sc mapping 0/2/3 + active', /d\.sc === 0 \? 'off' : \(d\.sc === 2 \? 'no-time' : \(d\.sc === 3 \? 'unverified-time' : 'active'\)\)/.test(js));
check('SCHED_STATE_TEXT covers 4 states',
  ['off', 'active', 'no-time', 'unverified-time'].every((k) =>
    new RegExp(`SCHED_STATE_TEXT[\\s\\S]*'${k}'|'${k}':`).test(js)));
check('activeSetpointOf reads both places',
  /typeof s\.activeSetpoint === 'number'/.test(js) && /sc\.activeSetpoint/.test(js));
check('relayLatchedNoData derived from fo+mode',
  /relayForcedOff && \(s\.mode === 'SENSOR BACKUP' \|\| s\.mode === 'SAFE MODE'\)/.test(js));
check('snap hint handled', /d\.snap/.test(js) && /refetch|refreshStatus/.test(js));
  check('reconnect backoff to 10 s', /state\.wsRetry \* 2, 10000/.test(js));
  // [BUG-063] Молчание живого кадра (питание снято, FIN нет) обязано рвать
  // сокет: индикатор не имеет права врать «live» вечно.
  check('ws silence watchdog drops dead link',
    /WS_SILENCE_LIMIT_MS/.test(js) && /state\.wsLastMsg/.test(js)
    && /setInterval\(\(\) => \{/.test(js));

// --- 4. Контракт записи настроек и расписания --------------------------------
check('climate PUT /api/settings', /putJSON\('\/api\/settings'/.test(climate));
check('schedule PUT /api/schedule', /putJSON\('\/api\/schedule'/.test(schedule));
check('schedule PUT sends DEGREES (/100)', /setpoints\.push\(p\.setpoint \/ 100\)/.test(schedule));
check('schedule GET points are centi (*100 on edit)', /\.setpoint = Math\.round\(parseFloat\(ev\.target\.value\) \* 100\)/.test(schedule));
check('home steppers PUT setpoint', /putJSON\('\/api\/settings', \{ setpoint: val \}\)/.test(js));
check('system wifi gating by AP ip', /location\.hostname === wg\.apIp/.test(system));
check('system OTA confirm on modal close', js.includes("/api/update/confirm"));
// [AUD-014] Счётчик счётчиков переименован: он НЕ считает ошибки CRC шины
// (библиотека отдаёт -127 и при обрыве, и при CRC), а только значения вне
// диапазона. Старая подпись «CRC» вводила в заблуждение — и в карточке
// датчика, и в строке диагностики на «Системе».
// [AUD-018] Прогрев фильтров виден в интерфейсе, а не только в API.
check('sensors page names the out-of-range counter honestly',
  sensors.includes('Значение вне диапазона') && !sensors.includes('>CRC<'));
// [находка владельца 19.10.2026] Карта «Диагностика» на «Системе» дублировала
// карточку датчика и убрана: поканальные счётчики — в «Подробно» карточки,
// системные — строкой на «Датчиках», видимой только при неисправностях.
check('system page has no duplicate diagnostics card',
  !system.includes('<h2>Диагностика</h2>') && !system.includes('sensorDiag'));
check('sensors page carries the system fault counters',
  sensors.includes('sensorDiagLine') && /dg\.lossEvents/.test(sensors)
    && /dg\.stuckTrips/.test(sensors) && /dg\.readGlitches/.test(sensors));
// [находка владельца 19.10.2026] Подпись «filtered» на главной — английское
// слово и ложь при BLE (filteredTemperature = 0). Теперь подпись русская и
// показывает число только при реально работающем фильтре.
check('dashboard meta line is Russian and honest',
  js.includes('сглаженная') && !/`filtered /.test(js)
    && /!bleActiveOf\(s\)/.test(js) && /!s\.skipFilters/.test(js));
// [находка владельца 19.10.2026] Легенда графика обязана объяснять, что цвет
// линии означает ИСТОЧНИК (BLE/DS18B20), а не молча менять плашку.
check('graph legend names the temperature source',
  graph.includes('legFiltText') && graph.includes('источник BLE')
    && graph.includes('источник DS18B20') && graph.includes('средняя за час'));
// [Этап 1 плана 20.10.2026] Снимок /api/status обновляется сразу после
// записи настроек во Flash: счётчик «Записи в Flash» не ждал 30-секундный
// опрос и не требовал F5.
check('snapshot refreshes after save',
  js.includes('refreshStatus, bleActiveOf') && /T\.refreshStatus\(\)/.test(climate)
    && /T\.refreshStatus\(\)/.test(schedule) && /T\.refreshStatus\(\)/.test(system));
check('sensors page shows the filter warm-up', sensors.includes('skipFiltersLine'));

// --- 5. Темы: обе объявлены, без мигания на загрузке -------------------------
const cssCode = css.replace(/\/\*[\s\S]*?\*\//g, '');
check('dark is the base theme', /:root \{\s*\n\s*color-scheme: dark;/.test(cssCode));
check('light via prefers-color-scheme', /@media \(prefers-color-scheme: light\)/.test(cssCode)
  && /color-scheme: light/.test(cssCode));
check('light via data-theme', /\[data-theme="light"\]/.test(cssCode));
check('theme bootstrap before stylesheet',
  html.indexOf("localStorage.getItem('th.theme')") > -1
  && html.indexOf("localStorage.getItem('th.theme')") < html.indexOf('/style.css'));
check('focus-visible styled', /:focus-visible/.test(cssCode));
check('reduced motion respected', /prefers-reduced-motion: reduce/.test(cssCode));

// --- 6. Тосты и доступность ---------------------------------------------------
check('toast error does not auto-hide', /if \(kind !== 'error'\)/.test(js));
check('toast has close button', /toast-x/.test(js) && /node\.appendChild\(close\)/.test(js));
check('.toasts styled', /\.toasts \{/.test(cssCode));
check('.toast-error styled', /\.toast-error\s*\{/.test(cssCode));
check('.toast-x styled', /\.toast-x \{/.test(cssCode));
check('steppers have aria-labels',
  /aria-label="Увеличить уставку/.test(js) && /aria-label="Уменьшить уставку/.test(js));

// --- 7. Версии и маршруты ------------------------------------------------------
const mv = /const UI_VERSION\s*=\s*'([0-9A-Za-z.\-]+)'/.exec(js);
check('UI_VERSION present', !!mv);
if (mv) {
  const v = mv[1];
  check('index.html ?v= matches UI_VERSION',
    html.includes(`/style.css?v=${v}`) && html.includes(`/app.js?v=${v}`));
  check('UI 4.x line', v.startsWith('4.'));
}
check('lazy modules carry ?v=UI_VERSION', js.includes('`/${name}.js?v=${UI_VERSION}`'));
for (const [name, src] of [['climate', climate], ['graph', graph], ['history', history],
                           ['schedule', schedule], ['sensors', sensors], ['system', system]]) {
  check(`${name} registers itself`, src.includes(`T.register('${name}'`));
}

// --- 8. Ленивость: «Главная» не тянет тяжёлые данные ----------------------------
check('core does not fetch /api/graph', !/getJSON\('\/api\/graph/.test(js));
check('core does not fetch /api/history', !/getJSON\('\/api\/history/.test(js));
check('core does not fetch /api/schedule', !/getJSON\('\/api\/schedule/.test(js));
check('graph fetches only on its page', /getJSON\('\/api\/graph'\)/.test(graph));
check('history fetches only on its page', /getJSON\('\/api\/history'\)/.test(history));
// [D-07] Журнал циклов не имеет права подставлять конец вместо начала:
// именно этой подстановкой «одинаковое время» нагрева и остывания
// маскировалось, пока цикл охлаждения писался с началом, равным концу.
// Колонка «Начало» — единственное место, где подмена видна: timeStr()
// не получает никакого «||»-фолбэка.
check('cycle journal prints no end as start', !/T\.timeStr\([^)]*\|\|/.test(history));

// --- 9. Символы по кодам, а не литералы (переживают перекодировку) -------------
check('lock via fromCodePoint', system.includes('String.fromCodePoint(0x1F512)'));
check('signal bars via fromCharCode', system.includes('String.fromCharCode(0x2582'));
check('arrow via fromCharCode', system.includes('String.fromCharCode(0x2192)'));

console.log(failed ? `\nFAILED: ${failed}` : '\nAll checks passed');
process.exit(failed ? 1 : 0);
