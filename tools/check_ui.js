// Проверка целостности Web UI без браузера.
// Сохраняет ПРОШИВОЧНЫЕ инварианты (потоковая отдача, контракт API, темы) и
// адаптирует UI-проверки под новую структуру: shell + hash-роутер + ленивые
// страницы-модули (climate/graph/history/schedule/sensors/system).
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
const climate = read('data/climate.js');
const graph = read('data/graph.js');
const history = read('data/history.js');
const schedule = read('data/schedule.js');
const sensors = read('data/sensors.js');
const system = read('data/system.js');
const uiJs = [js, climate, graph, history, schedule, sensors, system].join('\n');
// CSS без комментариев: проверка «нет зашитого цвета» не должна срабатывать на
// пояснении, почему этот цвет и был неправ.
const cssCode = css.replace(/\/\*[\s\S]*?\*\//g, '');

// --- 1. Кодировка: символы, которые терялись при перекодировке -------------
check('arrow in apInfo (escaped)', uiJs.includes('\\u2192'));
check('lock emoji (escaped)', uiJs.includes('\\u{1F512}'));
check('signal bars (escaped)', uiJs.includes('\\u2582'));
check('no bare ">" used as arrow', !/\$\{wf\.apSsid\} > /.test(uiJs));
const mojibake = /[\u00D0\u00C3][\u0080-\u00BF]|\u00E2\u20AC/;
check('no mojibake in UI', !mojibake.test(js) && !mojibake.test(html) && !mojibake.test(css)
  && !mojibake.test(climate) && !mojibake.test(graph) && !mojibake.test(history)
  && !mojibake.test(schedule) && !mojibake.test(sensors) && !mojibake.test(system));

// --- 2. Уведомления --------------------------------------------------------
check('toast has level param', /function toast\(msg, level = 'info'\)/.test(js));
check('toast error does not auto-hide', /if \(kind !== 'error'\)/.test(js));
check('toast has close button', /toast-x/.test(js) && /node\.appendChild\(close\)/.test(js));
// [BUG-062] SAFE MODE обязан ВЗВОДИТЬ error-тост (показ отложен на
  // MODE_ERR_DELAY_MS, чтобы флажок SAFE→NORMAL не пугал владельца), а не
  // молчать: настоящий SAFE держится дольше задержки и тост покажется.
  check('SAFE MODE raises error',
        /s\.mode === 'SAFE MODE'\) \{[\s\S]{0,900}?toast\(msg, 'error'\)/.test(js));
check('SENSOR BACKUP raises warn',
      /s\.mode === 'SENSOR BACKUP'\) \{\s*toast\([^)]*'warn'\)/.test(js));
check('mode transition guarded', /prevMode !== undefined && prevMode !== s\.mode/.test(js));
check('websocket updates sensor0/1', /merged\.sensor0 = !!d\.s0/.test(js));
// [BUG-063] Молчание живого кадра (питание снято, FIN нет) обязано рвать
// сокет: индикатор не имеет права врать «live» вечно.
check('ws silence watchdog drops dead link',
  /WS_SILENCE_LIMIT_MS/.test(js) && /state\.wsLastMsg/.test(js));
check('stale #toast removed from html', !html.includes('id="toast"'));

// --- 3. Стили тостов -------------------------------------------------------
check('.toasts container styled', /\.toasts \{/.test(css));
check('.toast-error styled', /\.toast-error\s*\{/.test(css));
check('.toast-x styled', /\.toast-x \{/.test(css));

// --- 4. Темы: system / light / dark, без мигания ---------------------------
check('dark is the base theme', /:root \{\s*\n\s*color-scheme: dark;/.test(cssCode));
check('light theme defined twice (media + explicit)',
      (cssCode.match(/color-scheme: light;/g) || []).length >= 2);
check('explicit data-theme overrides', /:root\[data-theme="light"\]/.test(cssCode));
check('theme bootstrap runs before the stylesheet',
      html.indexOf("localStorage.getItem('th.theme')") > 0 &&
      html.indexOf("localStorage.getItem('th.theme')") < html.indexOf('style.css'));
check('theme is persisted', js.includes("'th.theme'"));
check('theme cycles without reload', /function cycleTheme\(\)/.test(js) && /function applyTheme\(\)/.test(js));
check('system theme follows the OS', /prefers-color-scheme: dark/.test(js) &&
      /prefers-color-scheme: (dark|light)/.test(cssCode));
check('native colour-scheme follows the page', /color-scheme: dark;/.test(cssCode) &&
      /color-scheme: light;/.test(cssCode));

// --- 5. Архитектура: shell + роутер + ленивые модули -----------------------
check('shell has a single app.js script', (html.match(/<script src=/g) || []).length === 1 &&
      html.includes('/app.js?v='));
check('modules are NOT referenced by the shell',
      !html.includes('climate.js') && !html.includes('graph.js') && !html.includes('system.js'));
check('router exists', /function navigate\(route/.test(js) && /hashchange/.test(js));
check('lazy loader uses versioned url', /\.js\?v=\$\{UI_VERSION\}/.test(js));
check('all sections routed', ['home', 'climate', 'graph', 'history', 'schedule', 'sensors', 'system']
      .every((r) => new RegExp(r + ':\\s*\\{').test(js)));
check('each module registers itself',
      /T\.register\('climate'/.test(climate) && /T\.register\('graph'/.test(graph) &&
      /T\.register\('history'/.test(history) && /T\.register\('schedule'/.test(schedule) &&
      /T\.register\('sensors'/.test(sensors) && /T\.register\('system'/.test(system));
check('dashboard is in the core (no extra request)',
      /register\('home', dashboard\)/.test(js));

// --- 6. Dashboard компактен, страницы грузят СВОИ данные -------------------
check('dashboard does not touch graph/history/schedule api',
      !js.includes('/api/graph') && !js.includes('/api/history') && !js.includes('/api/schedule'));
check('graph page loads /api/graph', graph.includes('/api/graph'));
check('history page loads /api/history', history.includes('/api/history'));
check('schedule page loads /api/schedule', schedule.includes('/api/schedule'));
check('no chart on the dashboard shell', !html.includes('<canvas'));
check('graph lives only on the graph page', graph.includes('<canvas'));
check('range switch present on graph page',
      graph.includes('id="range24"') && graph.includes('id="range6d"'));
check('graph history loader', /loadGraphHistory/.test(graph) && /setRange\('6d'\)/.test(graph));

// --- 7. Навигация: без длинных кнопок --------------------------------------
check('nav icons via inline sprite', html.includes('id="ic-home"') && /<use href="#ic-/.test(js));
check('mobile bottom nav + more sheet', html.includes('id="navBottom"') && html.includes('id="moreBack"'));
check('desktop nav container', html.includes('id="navTop"'));

// --- 8. [AUD-02] Защёлка без источника данных ------------------------------
const web = read('src/web/web.cpp');
check('status exposes relayLatchedNoData', /relayLatchedNoData/.test(web));
check('status fills latchNoData from snapshot', web.includes('s.latchNoData'));
check('app.js uses relayLatchedNoData', uiJs.includes('relayLatchedNoData'));
check('app.js recovers latch from fo + mode in live frame',
      /relayForcedOff[\s\S]{0,160}SENSOR BACKUP/.test(js));

// --- 9. [AUD-03] Потоковая отдача с бюджетом на проход петли ---------------
const cfg = read('include/config.h');
const portHttp = read('src/port/http.cpp');

const staticTypes = web.match(/serveFile\([^)]*\)/g) || [];
check('static routes declare distinct content types',
      /serveFile\("\/style\.css",\s*"text\/css/.test(web) &&
      /serveFile\("\/app\.js",\s*"application\/javascript/.test(web));
check('page modules declared with js content type',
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
      /if \(g_stream\.kind != STREAM_NONE\) \{\s*streamService\(\);/m.test(web));
check('old blocking ChunkedJson removed', !web.includes('ChunkedJson'));
check('old serveFile read buffer removed', !/static\s+uint8_t\s+g_serveBuf/.test(web));

// --- 10. [AUD-03] Поток не переживает границу обработчика ------------------
check('streamStartHeaders (core chunked mode) removed', !web.includes('streamStartHeaders'));
check('streamRespondHead exists', web.includes('streamRespondHead'));
check('stream writes its own chunk terminator', /writeChunked\("", 0\)/.test(web));
const code = web.split('\n').filter((line) => !/^\s*\/\//.test(line)).join('\n');
const chunkedSites = (code.match(/setContentLength\(CONTENT_LENGTH_UNKNOWN\)/g) || []).length;
check('core chunked mode used at most once (OTA result page)', chunkedSites <= 1);
check('stream response declares Connection: close', /Connection: close/.test(code));

// --- 11. Пути данных в снимке: подстановка нуля вместо «нет данных» --------
check('sensor diagnostics read from system.diagnostics',
      /s\.system && s\.system\.diagnostics\) \|\| s\.diagnostics/.test(system));
check('missing diagnostics are shown, not defaulted to 0', /нет данных/.test(system));
check('sensor diag highlights faults', /diag-bad/.test(system) && /diag-bad/.test(css));
check('sensor diag says counters are since reboot', /с перезагрузки/.test(system));

// --- 12. [C-02] Причина работы реле без измерений видна --------------------

check('backup card has a reason line', sensors.includes('id="backupReason"'));
check('reason line names the missing feedback', /Обратной связи нет/.test(sensors));
check('cold start is told apart from history', /b\.coldStart/.test(sensors));
check('cold start text does not claim history use', /История циклов не использовалась/.test(sensors));
const coldIdx = sensors.indexOf('if (b.coldStart)');
const validIdx = sensors.indexOf('b.lastTempValid');
const reasonIdx = sensors.indexOf('Обратной связи нет');
check('cold start branch comes first', coldIdx > 0 && coldIdx < validIdx);
check('age is only shown after the validity check', reasonIdx > validIdx);
check('live age is minutes, snapshot age is seconds',
      /lastTempAgeMinutes:\s*d\.bl/.test(js) && /fmtDur\(b\.lastTempAgeSeconds\)/.test(sensors));
check('backup estimates are labelled as reference only',
      /Справочно: взвешенная оценка нагрева/.test(sensors) && !/Оценка нагрева:/.test(uiJs));

// --- 13. [AUD-03] На сокете не блокируемся ---------------------------------
check('stream writes only what the socket accepts', web.includes('availableForWrite'));
check('stream has a room helper', web.includes('streamChunkRoom'));
check('no "client stopped reading" abort path', !code.includes('client stopped reading'));
check('stall backstop is time based, not write based', web.includes('TH_HTTP_STREAM_STALL_MS'));
check('disconnected client aborts at once',
      /!\s*(?:g_server\.client\(\)|cl)\.connected\(\)/.test(code));
const writeMs = /#define\s+TH_HTTP_STREAM_WRITE_MS\s+(\d+)UL/.exec(cfg);
check('write timeout is a backstop, not 500 ms', writeMs && parseInt(writeMs[1], 10) >= 1000);

// --- 14. [v3] Время, расписание и календарные даты --------------------------
check('time card present', system.includes('id="clockNow"'));
check('schedule editor present', schedule.includes('id="schedPoints"') &&
      schedule.includes('id="schedEnabled"'));
const delBlock = (schedule.match(/addEventListener\('click', async \(ev\) => \{[\s\S]*?data-del[\s\S]*?\n    \}\);/m) || [''])[0];
check('deleting a schedule point asks for confirmation',
      /askConfirm\(\{/.test(delBlock) &&
      delBlock.indexOf('await T.askConfirm') < delBlock.indexOf('splice'));
check('confirmation names the point being deleted',
      /minStr\(p\.minute\)/.test(delBlock) && /p\.setpoint \/ 100/.test(delBlock));
check('confirmation dialog is styled, not a native confirm()',
      /function askConfirm/.test(js) && /modal-back/.test(js) && /cancel\.focus\(\)/.test(js));
check('climate warns about the manual vs active setpoint',
      /setpointActiveNote/.test(climate) && /manualSetpoint|activeSetpointOf/.test(climate));
check('live frame carries active setpoint', /j\.add\(",\\"as\\":"\)/.test(web));
check('live frame carries schedule state', /j\.add\(",\\"sc\\":%u"/.test(web));
check('live frame carries next change', /j\.add\(",\\"nc\\":%lu"/.test(web));
check('app.js merges live active setpoint', /activeSetpoint:\s*d\.as/.test(js));
check('app.js merges live schedule state',
      /state: d\.sc === 0 \? 'off'/.test(js) && /'unverified-time'/.test(js) &&
      /d\.sc === 3 \? 'unverified-time'/.test(js));
check('no-time schedule state is told apart from off',
      /'no-time'/.test(js) && /SCHED_STATE_TEXT/.test(js) &&
      /Расписание включено, но ВРЕМЕНИ НЕТ/.test(js));
check('unverified time is told apart from no-time',
      /Время НЕ ПОДТВЕРЖДЕНО/.test(js) &&
      /SCHED_UNVERIFIED = 3/.test(read('src/schedule/schedule.h')) &&
      /timeTrusted\(\)/.test(read('src/schedule/schedule.cpp')));
    check('cycle start is stored, not derived from duration',
          /uint32_t heatingStart\[CYCLE_HISTORY_SIZE\]/.test(read('src/storage/storage.h')) &&
          /static_assert\(sizeof\(CycleHistoryPayload\) == 128/.test(read('src/storage/storage.h')) &&
          /cycleStartEpoch_/.test(read('src/thermostat/thermostat.cpp')));
    // [D-07] Метка начала описывает ТЕКУЩУЮ фазу: штамп на обоих переходах
    // реле, без гашения при выключении. Иначе цикл охлаждения пишется с
    // началом, равным концу (он же старт следующего нагрева).
    check('phase start is stamped on both relay transitions',
          !/if \(!on\) cycleStartEpoch_ = 0u;/.test(read('src/thermostat/thermostat.cpp')));
    // Журнал циклов не имеет права подставлять конец вместо начала: именно
    // этой подстановкой «одинаковое время» нагрева и остывания маскировалось.
    // Колонка «Начало» — единственное место, где подмена и visible: timeStr()
    // не получает никакого «||»-фолбэка.
    check('cycle journal prints no end as start',
          !/T\.timeStr\([^)]*\|\|/.test(history));
check('absent time is rendered as absent, not as 1970',
      /if \(!epoch\) return '—'/.test(uiJs) && /время неизвестно/.test(system));
check('cycle table with calendar dates present',
      history.includes('id="cycTableBody"') && /startEpoch/.test(web) && /endEpoch/.test(web));
check('cycle timestamps are added BESIDE durations, not instead of them',
      /uint32_t heating\[CYCLE_HISTORY_SIZE\]/.test(read('src/storage/storage.h')) &&
      /uint32_t heatingEnd\[CYCLE_HISTORY_SIZE\]/.test(read('src/storage/storage.h')) &&
      /static_assert\(sizeof\(CycleHistoryPayload\) == 128/.test(read('src/storage/storage.h')));
check('SENSOR_BACKUP still estimates from durations only',
      /return cyc::cycleEstimate\(arr, count\);/.test(read('src/history/history.cpp')) &&
      /uint32_t estimatedHeating\(\) const;/.test(read('src/history/history.h')));
check('thermostat core still reads one setpoint value',
      /regulator_\.setpoint   = schedule\(\)\.activeSetpoint\(s\.setpoint\);/.test(read('src/thermostat/thermostat.cpp')));
check('schedule never touches the relay pin',
      !/digitalWrite|setRelay/.test(read('src/schedule/schedule.cpp')));
check('schedule is flushed before reboot', /schedule\(\)\.flush\(\);/.test(read('src/thermostat/api.cpp')));

// --- 15. [v3] Активная уставка читается через ОДНУ функцию -----------------
check('active setpoint is read through one helper',
      /function activeSetpointOf\(s\)/.test(js) && /s\.schedule;/.test(js));
check('schedule inputs use theme variables, not hardcoded colours',
      /input\[type=number\], \.netinput, input\[type=time\] \{[^}]*var\(--surface-2\)/.test(cssCode) &&
      /\.sched-x \{[^}]*var\(--surface-2\)/.test(cssCode) &&
      !/\.sched-x \{[^}]*#[0-9a-fA-F]{3,8}/.test(cssCode) &&
      !/\.sched-pt input[^{]*\{[^}]*#[0-9a-fA-F]{3,8}/.test(cssCode.slice(cssCode.indexOf('.sched-pt'))));

// --- 16. [телефон] Интерфейс на узком экране -------------------------------
check('schedule save button text fits a phone',
      /id="btnSchedSave"[^>]*>Сохранить<\/button>/.test(schedule) &&
      !/>Сохранить расписание</.test(uiJs));
check('sensor line is reduced to a plain verdict',
      /Исправно \$\{healthy\}/.test(system) && /faults > 0/.test(system) && /crcErrors/.test(system));
check('healthy verdict agrees with the per-sensor OK pill',
      /sen\['online' \+ i\] && sen\['valid' \+ i\]/.test(system));
check('cycle history columns stay side by side on a phone',
      /\.grid2 \{[^}]*grid-template-columns: 1fr 1fr/.test(cssCode) &&
      !/max-width: 5\d\dpx[^}]*\.grid2[^}]*1fr;/.test(cssCode));
check('sheet icons are sized (no default 300x150 svg)',
      /\.sheet a svg \{[^}]*width: 22px; height: 22px/.test(cssCode));
check('touch targets are large enough',
      /\.nav-bottom a, \.nav-bottom button \{[^}]*min-height: 52px/.test(cssCode) &&
      /\.sched-x \{[^}]*width: 44px; height: 44px/.test(cssCode) &&
      /\.toggle \{[^}]*height: 30px/.test(cssCode));
// Один источник истины для индикатора связи: верхняя панель и точка на
// «Главной» обновляются ОДНОЙ функцией. Иначе при обрыве (данных нет)
// карточка оставалась зелёной, пока панель уже показала offline.
check('link indicator is updated from one place',
      /function setLink\(name\)[\s\S]{0,600}?data-role="hdot"/.test(js) &&
      !/const hdot = q\('hdot'\)/.test(js));
check('polling failure marks the link offline',
      /\.catch\(\(\) => \{ state\.httpAlive = false; applyLink\(\); \}\)/.test(js));
// Узкий экран: таблицы и строки расписания не должны расширять страницу.
check('grid columns can shrink (min-width: 0)',
      /\.grid2 > \* \{ min-width: 0; \}/.test(cssCode) &&
      /\.card \{[\s\S]{0,200}?min-width: 0/.test(cssCode) &&
      /\.tbl-wrap \{[^}]*min-width: 0/.test(cssCode));
check('schedule rows shrink instead of overflowing',
      /\.sched-pt input\[type=time\] \{ flex: 1 1 6.5em/.test(cssCode) &&
      !/\.sched-pt input\[type=time\] \{ flex: 0 0 auto/.test(cssCode));

// --- 16b. Сеть: карта настройки только через точку доступа, mDNS — по сборке ---
// В исходном UI форма Wi-Fi показывалась лишь при открытии страницы через AP,
// а поле mDNS — только при включённом mDNS (пустой mdnsUrl). Оба гейта обязаны
// сохраниться: иначе настройки сети/имени правятся из обычной сети, чего не было.
check('wifi settings card is AP-only',
      /wc\.hidden = !\(wg\.apActive && location\.hostname === wg\.apIp\)/.test(system));
check('AP flag comes from /api/wifi, not the stale snapshot',
      /wifiInfo \|\| wf/.test(system) && /wifiInfo = w;/.test(system));
check('mDNS field hidden unless mDNS is enabled',
      /q\('wifiHostRow'\)\.hidden = !w\.mdnsUrl/.test(system));
check('no stale wifiState/apHelp ids (moved to network status)',
      !/id="wifiState"/.test(system) && !/id="apHelp"/.test(system) && !system.includes("q('wifiState')"));

// --- 17. Контракт PUT /api/schedule: ГРАДУСЫ, а не сотые --------------------
const apiCpp = read('src/thermostat/api.cpp');
check('firmware converts schedule setpoints from degrees to centi',
      apiCpp.includes('(int16_t)(setpoints[i] * 100.0f)'));
check('schedule page sends setpoints in degrees, not centi',
      /setpoints\.push\(p\.setpoint \/ 100\)/.test(schedule) &&
      !/setpoints\.push\(p\.setpoint\)/.test(schedule));
check('http errors carry the device reason, not just the status',
      (uiJs.match(/errorDetail\(r\)/g) || []).length >= 1 && /errorDetail/.test(js));
check('schedule toggle survives the poll while there are local edits',
      /if \(en && document\.activeElement !== en\)/.test(schedule));

// --- 18. Пустое расписание — очистка, а не 400 ------------------------------
const putSched = (web.match(/static void handlePutSchedule\(\)[\s\S]{0,6000}?\n\}/) || [''])[0];
check('empty schedule is a legal clear, not a 400',
      /p\.hasPoints && p\.count > 0/.test(putSched) && /no valid points/.test(putSched));
check('apply does not touch points when the request had none',
      /ps\.hasPoints\s*=\s*p\.schedule\.hasPoints/.test(web) &&
      /bool\s+hasPoints/.test(read('src/web/command_queue.h')));
check('mock mirrors the empty-schedule rule',
      /hasPoints && minutes\.length > 0 && !uniq\.length/.test(read('tools/mock_server.js')) &&
      /if \(hasPoints\) SCHED\.points = uniq/.test(read('tools/mock_server.js')));

// --- 19. Ленивая загрузка экономит первый запрос ----------------------------
check('dashboard payload = shell + css + core only',
      !/\/api\/(graph|history|schedule|wifi)/.test(js));

console.log(failed ? `\n${failed} check(s) FAILED` : '\nAll UI checks passed');
process.exit(failed ? 1 : 0);
