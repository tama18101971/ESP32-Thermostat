// Проверка целостности Web UI ESP8266 (data/) без браузера.
// Запуск:  node tools/check_ui.js
//
// data/ — отдельная линия интерфейса для ESP8266. Её shell использует
// сохранённые модули UI 4.2 из ui-legacy/esp32-4.2/ и адаптацию ESP8266:
//   * _reqChain — один запрос к устройству за раз (шесть параллельных
//     соединений браузера придавливали кучу за пол TH_HTTP_STREAM_HEAP_FLOOR
//     и потоки рвались на середине с HTTP 200);
//   * /pages.js — все шесть страниц-модулей ОДНИМ файлом (одно соединение
//     вместо шести; SYN-бэклог lwIP — 5). Модули существуют в единственном
//     экземпляре — ui-legacy/esp32-4.2/ (их охраняет этот тест), а бандл
//     собирается scripts/gzip_data.py при каждой сборке FS;
//   * автоповтор OTA при обрыве/503 и otaBusy-сессия (BUG-064) — общие
//     с data32, охраняются здесь тоже.
//
// Здесь проверяются: shell data/, платформенные адаптации, свежесть бандла
// и ПРОШИВОЧНЫЕ инварианты (потоковая отдача, контракт API). Проверки
// разметки страниц-модулей — в check_ui32.js (он проверяет активный Aura UI).
const fs = require('fs');
const path = require('path');

const root = path.join(__dirname, '..');
const read = (p) => fs.readFileSync(path.join(root, p), 'utf8');

let failed = 0;
const check = (name, cond) => {
  console.log((cond ? 'OK   ' : 'FAIL ') + name);
  if (!cond) failed++;
};

const MODULES = ['climate', 'graph', 'history', 'schedule', 'sensors', 'system'];
const LEGACY_UI = 'ui-legacy/esp32-4.2';

// Правила сборки ESP8266-бандла (scripts/ui8266_strip.json) — тот же файл
// читает scripts/gzip_data.py: правила живут в одном месте, чтобы генератор
// и проверка не разъезжались. Вырезаются фичи без аппаратной поддержки
// (BLE: на ESP8266 нет BLE-стека, TH_BLE_USE=0) и решённые не реализовывать
// для ESP8266 (MQTT: только ESP32/C3, TH_MQTT_USE=0).
const stripRules = JSON.parse(read('scripts/ui8266_strip.json'));
const applyStripRules = (text) => {
  let t = text;
  for (const r of (stripRules.ranges || [])) {
    const start = t.indexOf(r.from);
    if (start < 0) continue;            // якорь живёт в другом модуле
    let end = t.indexOf(r.to, start + r.from.length);
    if (end < 0) continue;
    if (r.toInclusive) {
      const nl = t.indexOf('\n', end);
      end = nl >= 0 ? nl + 1 : t.length;
    }
    t = t.slice(0, start) + t.slice(end);
  }
  for (const r of (stripRules.replaces || [])) {
    t = t.split(r.from).join(r.to);
  }
  return t;
};

// --- 0. Состав data/: shell + бандл, БЕЗ отдельных модулей ------------------
// Отдельные копии модулей в data/ запрещены: они не загружаются рантаймом
// (только бандл) и неизбежно становятся третьим местом правки (BUG-065
// правился в data32/graph.js, data/graph.js и data/pages.js одновременно).
for (const f of ['index.html', 'style.css', 'app.js', 'pages.js']) {
  check('exists data/' + f, fs.existsSync(path.join(root, 'data', f)));
}
for (const m of MODULES) {
  check('no stale module copy data/' + m + '.js',
    !fs.existsSync(path.join(root, 'data', m + '.js')));
}

const html = read('data/index.html');
const css = read('data/style.css');
const js = read('data/app.js');
const pages = read('data/pages.js').replace(/\r\n/g, '\n');
const legacyApp = read(`${LEGACY_UI}/app.js`);
const legacyCss = read(`${LEGACY_UI}/style.css`);
const legacyModules = {};
for (const m of MODULES) legacyModules[m] = read(`${LEGACY_UI}/${m}.js`);
const cssCode = css.replace(/\/\*[\s\S]*?\*\//g, '');

// --- 1. Кодировка ------------------------------------------------------------
const mojibake = /[ÃÐ][-¿]|â/;
check('no mojibake in data/', [html, css, js, pages].every((t) => !mojibake.test(t)));

// --- 2. [L-04] Очередь запросов: один запрос к устройству за раз -------------
check('reqChain exists', /let _reqChain = Promise\.resolve\(\);/.test(js)
  && /function enqueueReq\(fn\)/.test(js));
check('getJSON/putJSON/post go through reqChain',
  (js.match(/return enqueueReq\(async \(\) =>/g) || []).length === 3);
check('reqChain survives a failing request',
  /_reqChain = run\.then\(\(\) => \{ \}, \(\) => \{ \}\);/.test(js));
// OTA-загрузка (2 МБ тела) в очередь НЕ ставится: она заняла бы её на весь
// приём. Вместо этого сессия state.otaBusy глушит опросы, и очередь пуста.
// [AUD-014] Загрузка идёт через fetchAuth (он сам разбирается с 401), но по-прежнему
// напрямую, мимо очереди.
check('OTA upload stays out of reqChain',
  /fetchAuth\(target, \{ method: 'POST', headers: authHeaders\(\), body: (fd|uploadBody) \}\)/.test(js)
  && !/enqueueReq\([^)]*body: (fd|uploadBody)/.test(js));
check('otaBusy silences polls and reconnects', /if \(state\.otaBusy\) return;/.test(js));

// --- 3. [L-03] Страницы грузятся ОДНИМ бандлом /pages.js ---------------------
check('loader fetches the bundle, not per-page files',
  js.includes('`/pages.js?v=${UI_VERSION}`')
  && !js.includes('`/${name}.js?v=${UI_VERSION}`'));
check('bundle load retries with growing pause (BUG-064)',
  /setTimeout\(attempt, 1500 \* tries\)/.test(js) && /tries >= 3/.test(js));
check('bundle resolved only after pages.js registers',
  /modulesLoaded\.pages = true; finish\(\)/.test(js));

// Бандл обязан быть СВЕЖИМ слепком сохранённых модулей UI 4.2 ПОСЛЕ правил
// ui8266_strip: его пересобирает gzip_data.py при сборке FS, а эта проверка
// ловит «поправил data32, забыл пересобрать». Сравнение по содержимому
// каждого модуля с применением тех же правил вырезания, заголовок
// проверяется маркером. Исходники data32 лежат в CRLF, а бандл собирается
// Python'ом в LF — сравнение нормализует окончания строк.
check('pages.js carries the generated header', pages.includes('СОБИРАЕТСЯ АВТОМАТИЧЕСКИ'));
for (const m of MODULES) {
  const src = legacyModules[m].replace(/\r\n/g, '\n').trim();
  check(`pages.js embeds ${LEGACY_UI}/${m}.js (после ui8266_strip)`,
    pages.includes(applyStripRules(src)) && pages.includes(`// ---- ${m}.js ----`));
}
// В ESP8266-бандле и стилях запрещены фичи без аппаратной поддержки (BLE)
// и решённые не реализовывать для ESP8266 (MQTT): правила вырезания — в
// scripts/ui8266_strip.json, применяет их build_pages_bundle (gzip_data.py).
check('pages.js free of unsupported BLE/MQTT UI',
  (stripRules.forbidden || []).every((bad) => !pages.includes(bad)));
// [AUD-015] Стили ESP8266 shell и сохранённых UI 4.2 модулей должны совпадать:
// и на ESP8266 (там окно «Ключ доступа» — единственный способ ввести новый
// токен). Разъединение линий однажды оставило .109 без этих правил: окно
// уезжало в конец длинной страницы, и кнопка «Изменить сеть» выглядела
// нерабочей. Модули app.js у линий РАЗНЫЕ намеренно (очередь запросов ради
// кучи ESP8266), а стили — общие: правила BLE/MQTT на ESP8266 просто не
// используются, но держать два набора стилей — значит снова получить расхождение.
for (const selector of ['.chart-wrap', '.chart-tip', '.sched-ribbon', '.sched-now', '.mini-tile']) {
  check('shared module styled on both platforms: ' + selector,
    css.includes(selector + ' {') && legacyCss.includes(selector + ' {'));
}
check('gzip_data.py builds the bundle for data/',
  /def build_pages_bundle\(/.test(read('scripts/gzip_data.py'))
  && /basename\(os\.path\.normpath\(src_dir\)\) == "data"/.test(read('scripts/gzip_data.py')));
check('gzip targets include pages.js',
  /GZIP_TARGETS = \([^)]*"pages\.js"/s.test(read('scripts/gzip_data.py')));

// --- 4. Контракт WebSocket и API для ESP8266 -----------------------------------
check('ws url is ws://<host>:81/', /new WebSocket\(`ws:\/\/\$\{location\.hostname\}:81\/`\)/.test(js));
check('auth header is X-Auth-Token', js.includes("h['X-Auth-Token'] = t"));
check('live merge: d.s0 -> sensor0', /merged\.sensor0 = !!d\.s0/.test(js));
check('live merge: d.sp -> setpoint', /setpoint: d\.sp/.test(js));
check('live merge: d.as -> activeSetpoint', /merged\.activeSetpoint = d\.as/.test(js));
check('sc mapping 0/2/3 + active',
  /d\.sc === 0 \? 'off' : \(d\.sc === 2 \? 'no-time' : \(d\.sc === 3 \? 'unverified-time' : 'active'\)\)/.test(js));
check('activeSetpointOf reads both places',
  /typeof s\.activeSetpoint === 'number'/.test(js) && /sc\.activeSetpoint/.test(js));
check('relayLatchedNoData derived from fo+mode',
  /relayForcedOff && \(s\.mode === 'SENSOR BACKUP' \|\| s\.mode === 'SAFE MODE'\)/.test(js));
check('snap hint handled', /d\.snap/.test(js) && /refetch|refreshStatus/.test(js));
check('reconnect backoff to 10 s', /state\.wsRetry \* 2, 10000/.test(js));
// [BUG-063] Молчание живого кадра (питание снято, FIN нет) обязано рвать
// сокет: индикатор не имеет права врать «live» вечно. На ESP8266 сторожу
// помогает мини-кадр {"ka":1} при низкой куче (L-02, TH_WS_KEEPALIVE_MS).
check('ws silence watchdog drops dead link',
  /WS_SILENCE_LIMIT_MS/.test(js) && /state\.wsLastMsg/.test(js));
check('http errors carry the device reason, not just the status',
  (js.match(/errorDetail\(r\)/g) || []).length >= 1);

// --- 5. [BUG-064] OTA: повторы обрыва/503, сессия, страница успеха по тексту --
check('OTA retries 503 with pauses', /r\.status === 503 && tries < 3/.test(js)
  && /setTimeout\(res, 2500 \* tries\)/.test(js));
check('OTA retries a broken connection too',
  /Обрыв связи \(устройство восстановится само\), повтор /.test(js));
check('OTA success is judged by page text, not HTTP code',
  js.includes('Файловая система обновлена') && js.includes('Прошивка установлена'));
check('OTA confirm on modal close', js.includes("/api/update/confirm"));
check('OTA session ends on success only', /if \(okMsg\) endOtaSession\(\);/.test(js));

// --- 6. Темы и оболочка -------------------------------------------------------
check('dark is the base theme', /:root \{\s*\n\s*color-scheme: dark;/.test(cssCode));
check('light via prefers-color-scheme', /@media \(prefers-color-scheme: light\)/.test(cssCode)
  && /color-scheme: light/.test(cssCode));
check('light via data-theme', /\[data-theme="light"\]/.test(cssCode));
check('theme bootstrap before stylesheet',
  html.indexOf("localStorage.getItem('th.theme')") > -1
  && html.indexOf("localStorage.getItem('th.theme')") < html.indexOf('/style.css'));
check('focus-visible styled', /:focus-visible/.test(cssCode));
check('reduced motion respected', /prefers-reduced-motion: reduce/.test(cssCode));
check('shell has a single app.js script', (html.match(/<script src=/g) || []).length === 1
  && html.includes('/app.js?v='));
check('modules are NOT referenced by the shell',
  !html.includes('pages.js') && !html.includes('climate.js') && !html.includes('graph.js'));
check('nav icons via inline sprite', html.includes('id="ic-home"') && /<use href="#ic-/.test(js));
check('mobile bottom nav + more sheet', html.includes('id="navBottom"') && html.includes('id="moreBack"'));

// --- 7. Офлайн: ни одной внешней ссылки на ресурс ------------------------------
const external = /(?:src|href)\s*=\s*["']https?:\/\//i;
const cssExternal = /@import|url\(\s*["']?https?:/i;
check('no external src/href', !external.test(html) && !external.test(css));
check('no external css import/url', [html, css, js, pages].every((t) => !cssExternal.test(t)));
check('no CDN fetch in JS', ![js, pages].some((t) => /fetch\(\s*["'`]https?:/.test(t)));

// --- 8. Тосты и доступность -----------------------------------------------------
check('toast error does not auto-hide', /if \(kind !== 'error'\)/.test(js));
check('toast has close button', /toast-x/.test(js) && /node\.appendChild\(close\)/.test(js));
check('.toasts styled', /\.toasts \{/.test(cssCode));
check('.toast-error styled', /\.toast-error\s*\{/.test(cssCode));
check('.toast-x styled', /\.toast-x \{/.test(cssCode));

// --- 9. Версии и ленивость -------------------------------------------------------
const mv = /const UI_VERSION\s*=\s*'([0-9A-Za-z.\-]+)'/.exec(js);
check('UI_VERSION present', !!mv);
if (mv) {
  const v = mv[1];
  check('index.html ?v= matches UI_VERSION',
    html.includes(`/style.css?v=${v}`) && html.includes(`/app.js?v=${v}`));
  // Общие модули получают тот же ключ кэша на обеих платформах.
  check('ESP8266 UI line is 4.x', v.startsWith('4.'));
  const legacyVersion = /const UI_VERSION\s*=\s*'([0-9A-Za-z.\-]+)'/.exec(legacyApp);
  check('preserved page-module source is UI 4.2', !!legacyVersion && legacyVersion[1].startsWith('4.2.'));
}
check('dashboard is in the core (no extra request)', /register\('home', dashboard\)/.test(js));
check('core does not fetch graph/history/schedule api',
  !/getJSON\('\/api\/graph/.test(js) && !/getJSON\('\/api\/history/.test(js)
  && !/getJSON\('\/api\/schedule/.test(js));
check('dashboard payload = shell + css + core only',
  !/\/api\/(graph|history|schedule|wifi)/.test(js));

// --- 10. [AUD-02] Защёлка без источника данных -----------------------------------
const web = read('src/web/web.cpp');
check('status exposes relayLatchedNoData', /relayLatchedNoData/.test(web));
check('status fills latchNoData from snapshot', web.includes('s.latchNoData'));

// --- 11. [AUD-03] Потоковая отдача с бюджетом на проход петли --------------------
const cfg = read('include/config.h');
const portHttp = read('src/port/http.cpp');

const staticTypes = web.match(/serveFile\([^)]*\)/g) || [];
check('static routes declare distinct content types',
  /serveFile\("\/style\.css",\s*"text\/css/.test(web) &&
  /serveFile\("\/app\.js",\s*"application\/javascript/.test(web));
check('bundle route declared with js content type',
  /serveFile\("\/pages\.js",\s*"application\/javascript/.test(web));
check('page module routes kept for data32 (ESP32)',
  /serveFile\("\/climate\.js",\s*"application\/javascript/.test(web) &&
  /serveFile\("\/system\.js",\s*"application\/javascript/.test(web));
const sendStaticBodies = portHttp.match(/bool sendStaticFile\([\s\S]*?^\}/gm) || [];
check('port passes contentType to the stream callback',
  sendStaticBodies.length > 0 &&
  sendStaticBodies.every((p) => !/\(void\)contentType/.test(p)) &&
  portHttp.includes('beginStream(path, (size_t)f.size(), contentType)'));
check('file stream writes the caller content type, not a hardcoded one',
  /beginFileStream\(const char\* realPath, size_t size,\s*const char\* contentType\)/.test(web) &&
  /streamRespondHead\(STREAM_FILE,\s*\n?\s*contentType \? contentType/.test(web));
check('file stream has no hardcoded text/html',
  !/beginFileStream[\s\S]{0,600}streamRespondHead\(STREAM_FILE,\s*"text\/html/.test(web));
check('callback signature carries content type',
  /bool \(\*beginStream\)\(const char\* path, size_t size,\s*const char\* contentType\)/.test(
    read('src/port/http.h')));
check('static types declared', staticTypes.length > 0);

check('config has stream budget (ms)', cfg.includes('TH_HTTP_STREAM_BUDGET_MS'));
check('config has stream budget (bytes)', cfg.includes('TH_HTTP_STREAM_BUDGET_BYTES'));
const budgetFn = (web.match(/static bool streamBudgetLeft\(\)[\s\S]*?\n\}/) || [''])[0];
check('stream budget does not gate the stack-driven provider',
  /chunkedStreamAvailable\(\)\)\s*return true;/.test(budgetFn));
check('web.cpp limits stream by budget', web.includes('streamBudgetLeft'));
check('web::loop continues stream',
  /if \(g_stream\.kind != STREAM_NONE\)[\s\S]*?streamService\(\);/.test(web));
check('old blocking ChunkedJson removed', !web.includes('ChunkedJson'));
check('old serveFile read buffer removed', !/static\s+uint8_t\s+g_serveBuf/.test(web));

// --- 12. [AUD-03] Поток не переживает границу обработчика -------------------------
check('streamStartHeaders (core chunked mode) removed', !web.includes('streamStartHeaders'));
check('streamRespondHead exists', web.includes('streamRespondHead'));
check('stream writes its own chunk terminator', /writeChunked\("", 0\)/.test(web));
const code = web.split('\n').filter((line) => !/^\s*\/\//.test(line)).join('\n');
const chunkedSites = (code.match(/setContentLength\(CONTENT_LENGTH_UNKNOWN\)/g) || []).length;
check('core chunked mode used at most once (OTA result page)', chunkedSites <= 1);
check('stream response declares Connection: close', /Connection: close/.test(code));

// --- 13. [AUD-03] На сокете не блокируемся -----------------------------------------
check('stream writes only what the socket accepts', web.includes('availableForWrite'));
check('stream has a room helper', web.includes('streamChunkRoom'));
check('no "client stopped reading" abort path', !code.includes('client stopped reading'));
check('stall backstop is time based, not write based', web.includes('TH_HTTP_STREAM_STALL_MS'));
check('disconnected client aborts at once',
  /!\s*(?:g_server\.client\(\)|cl)\.connected\(\)/.test(code));
const writeMs = /#define\s+TH_HTTP_STREAM_WRITE_MS\s+(\d+)UL/.exec(cfg);
check('write timeout is a backstop, not 500 ms', writeMs && parseInt(writeMs[1], 10) >= 1000);

// --- 14. [L-01/L-04] Серверные предохранители ESP8266 -------------------------------
// Без них адаптация клиента бессмысленна: уступка слота ожидающему и честный
// 503 при критической куче живут в прошивке.
check('server yields the slot to a pending client',
  web.includes('TH_HTTP_STREAM_YIELD_MS') && /pendingClient\(\)/.test(read('src/port/http.h') + portHttp));
check('doomed stream is not started at critical heap (503)',
  /heapCritical\(\)/.test(web) && /503/.test(web));
check('ws keepalive frame at low heap (L-02)',
  cfg.includes('TH_WS_KEEPALIVE_MS') && /\{"ka":1\}|"ka":1|\\"ka\\":1|ka.:1/.test(read('src/port/ws.cpp')));
check('upload buffer is shrunk for ESP8266 (BUG-064)',
  /HTTP_UPLOAD_BUFLEN=512/.test(read('platformio.ini')));
check('OTA reject tears the connection down (BUG-064)', /rejectUpload/.test(web));

// --- 15. Контракт расписания и хранилища (прошивка) ---------------------------------
const apiCpp = read('src/thermostat/api.cpp');
check('firmware converts schedule setpoints from degrees to centi',
  apiCpp.includes('(int16_t)(setpoints[i] * 100.0f)'));
check('saved schedule module sends setpoints in degrees',
  /setpoints\.push\(p\.setpoint \/ 100\)/.test(legacyModules.schedule));
check('unverified time is told apart from no-time',
  /SCHED_UNVERIFIED = 3/.test(read('src/schedule/schedule.h')) &&
  /timeTrusted\(\)/.test(read('src/schedule/schedule.cpp')));
check('cycle start is stored, not derived from duration',
  /uint32_t heatingStart\[CYCLE_HISTORY_SIZE\]/.test(read('src/storage/storage.h')) &&
  /static_assert\(sizeof\(CycleHistoryPayload\) == 128/.test(read('src/storage/storage.h')) &&
  /cycleStartEpoch_/.test(read('src/thermostat/thermostat.cpp')));
check('phase start is stamped on both relay transitions',
  !/if \(!on\) cycleStartEpoch_ = 0u;/.test(read('src/thermostat/thermostat.cpp')));
check('cycle timestamps are added BESIDE durations, not instead of them',
  /uint32_t heating\[CYCLE_HISTORY_SIZE\]/.test(read('src/storage/storage.h')) &&
  /uint32_t heatingEnd\[CYCLE_HISTORY_SIZE\]/.test(read('src/storage/storage.h')));
check('SENSOR_BACKUP still estimates from durations only',
  /return cyc::cycleEstimate\(arr, count\);/.test(read('src/history/history.cpp')) &&
  /uint32_t estimatedHeating\(\) const;/.test(read('src/history/history.h')));
// Решение владельца 16.10.2026: автомат резерва снова берёт ВЗВЕШЕННУЮ ОЦЕНКУ,
// а не «ровно последний цикл» (как было с 01.10.2026). Проверяется точка
// вызова: именно она, а не чистая backupSchedule(), решает, какие числа
// попадут в расписание фаз.
check('SENSOR_BACKUP schedule uses the weighted estimate, not the last cycle',
  /mrl::backupSchedule\(\s*lastTempValid_,\s*estimatedHeating\(\), estimatedCooling\(\)/
    .test(read('src/thermostat/thermostat.cpp')));
// Карточка резерва не имеет права называть управляющую оценку «справочной»:
// с этой версии она и есть расписание фаз.
check('SENSOR_BACKUP card shows the estimate as the schedule',
  !/Справочно: взвешенная оценка/.test(pages) && /Расписание фаз: нагрев/.test(pages));
// «Расписание фаз» обязано показывать длительности С ПОТОЛКОМ [BUG-008]
// (scheduleHeatingSeconds/scheduleCoolingSeconds с устройства), а не сырую
// оценку: при срабатывании потолка сырая оценка противоречила бы полю «из …».
check('SENSOR_BACKUP card shows the capped schedule, not the raw estimate',
  /b\.scheduleHeatingSeconds/.test(pages) && /b\.scheduleCoolingSeconds/.test(pages));
// Поток графика обязан применять базу слотов: без неё после переполнения
// uint16-слота (~227 суток) отданное время «переезжает» на 227 суток назад,
// хотя uptimeSec()/slotBase_ для этого и заведены.
check('graph stream applies the slot base (uptimeSec)',
  /graphHistory\(\)\.uptimeSec\(p\)/.test(read('src/web/web.cpp'))
  && !/\(uint32_t\)p\.ts \* TH_GRAPH_SLOT_SEC/.test(read('src/web/web.cpp')));
// «Обрыв» в диагностике — СОБЫТИЯ потери канала (lossEvents), а не каждое
// неудачное чтение: дебаунс потери превращал один обрыв шины в «обрыв: 3» на
// канал. Глитчи без потери идут отдельным счётчиком readGlitches. Счётчики
// переехали со «Системы» (карта-дубликат убрана) на страницу «Датчики».
check('sensor diagnostics count loss events, not read attempts',
  /dg\.lossEvents/.test(legacyModules.sensors) && !/busErrors/.test(legacyModules.sensors)
  && /lossEvents\(\)/.test(read('src/temperature/temperature.h'))
  && /readGlitches\(\)/.test(read('src/temperature/temperature.h')));
check('system diagnostics card removed, counters live on sensors page',
  !/sensorDiag/.test(legacyModules.system) && !/sensorDiagLine/.test(legacyModules.system)
  && /sensorDiagLine/.test(legacyModules.sensors));
check('thermostat core still reads one setpoint value',
  /regulator_\.setpoint   = schedule\(\)\.activeSetpoint\(s\.setpoint\);/.test(read('src/thermostat/thermostat.cpp')));
check('schedule never touches the relay pin',
  !/digitalWrite|setRelay/.test(read('src/schedule/schedule.cpp')));
check('schedule is flushed before reboot', /schedule\(\)\.flush\(\);/.test(apiCpp));

// --- 16. Пустое расписание — очистка, а не 400 ---------------------------------------
const putSched = (web.match(/static void handlePutSchedule\(\)[\s\S]{0,6000}?\n\}/) || [''])[0];
check('empty schedule is a legal clear, not a 400',
  /p\.hasPoints && p\.count > 0/.test(putSched) && /no valid points/.test(putSched));
check('apply does not touch points when the request had none',
  /ps\.hasPoints\s*=\s*p\.schedule\.hasPoints/.test(web) &&
  /bool\s+hasPoints/.test(read('src/web/command_ring.h')));
check('mock mirrors the empty-schedule rule',
  /hasPoints && minutes\.length > 0 && !uniq\.length/.test(read('tools/mock_server.js')) &&
  /if \(hasPoints\) SCHED\.points = uniq/.test(read('tools/mock_server.js')));

// --- 17. MQTT / Home Assistant -------------------------------------------------------
// GET /api/mqtt открыт, но пароль брокера НИКОГДА не отдаётся: только
// hasPassword. Это инвариант интерфейса и устройства (mem:conventions).
const getMqtt = (web.match(/static void handleGetMqtt\(\)[\s\S]{0,2500}?\n\}/) || [''])[0];
check('MQTT GET exists and never returns the password',
  getMqtt.length > 0 &&
  /kvB\("hasPassword"/.test(getMqtt) &&
  !/"password"/.test(getMqtt));
check('MQTT PUT is behind auth and goes through the command queue',
  /static void handlePutMqtt\(\)[\s\S]{0,400}?requireAuth\(\)/.test(web) &&
  /kApplyMqtt/.test(web));
check('MQTT card hides the password (placeholder, no value)',
  /id="mqttPass"[\s\S]{0,200}?placeholder/.test(legacyModules.system) &&
  !/mqttPass"[\s\S]{0,60}?value=/.test(legacyModules.system));

// --- 18. Секреты не хранятся в репозитории ------------------------------------
// [AUD-008, ревью] Проход по секретам 20.10.2026 убрал пароль брокера MQTT и
// токены устройств из отслеживаемых файлов, но часть осталась: пароль точки
// доступа в плане и токен в примере документа. Проверка ниже не даёт этому
// вернуться.
//
// Шаблоны узкие и РЕГИСТРОЗАВИСИМЫЕ: `TH_MQTT_USE` — это имя МАКРОСА, а не
// пароль, и отличить их можно только по регистру.
const SECRET_PATTERNS = [
  { re: /th_mqtt_[A-Za-z0-9]{6,}/, what: 'пароль брокера MQTT' },
  { re: /`[0-9a-f]{8}-[0-9a-f]{8}`/, what: 'токен устройства' },
  { re: /`th[0-9a-f]{6}`/, what: 'пароль точки доступа' },
];
const SECRET_FILES = [
  'README.md', 'OPEN_ISSUES.md', 'USER_GUIDE_RU.md', 'TROUBLESHOOTING_RU.md', 'QUICK_START_RU.md',
  '.kilo/skills/ha-cleanup/SKILL.md', '.kilo/skills/ota-deploy/SKILL.md',
  '.kilo/skills/ui-release/SKILL.md',
].concat(
  fs.readdirSync(path.join(root, '.serena/memories')).map((f) => '.serena/memories/' + f),
  fs.readdirSync(path.join(root, '.kilo/plans')).map((f) => '.kilo/plans/' + f),
);
let secretHits = 0;
for (const f of SECRET_FILES) {
  let text;
  try { text = read(f); } catch (e) { continue; }
  for (const p of SECRET_PATTERNS) {
    if (p.re.test(text)) {
      console.log('FAIL ' + f + ': похоже на ' + p.what);
      secretHits++;
    }
  }
}
check('no device secrets in tracked docs, memories, skills and plans', secretHits === 0);

console.log(failed ? `\n${failed} check(s) FAILED` : '\nAll UI checks passed');
process.exit(failed ? 1 : 0);
