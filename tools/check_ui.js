// Проверка собранного Aura Orbit UI для ESP8266 и контрактов прошивки.
const fs = require('fs');
const path = require('path');
const vm = require('vm');
const { gunzipSync } = require('zlib');

const root = path.join(__dirname, '..');
const readBytes = name => fs.readFileSync(path.join(root, name));
const read = name => readBytes(name).toString('utf8');
const normalize = text => text.replace(/\r\n/g, '\n');
let failed = 0;
const check = (name, condition) => {
  console.log((condition ? 'OK   ' : 'FAIL ') + name);
  if (!condition) failed++;
};

const modules = Object.fromEntries(['climate', 'graph', 'history', 'schedule', 'sensors', 'system']
  .map(name => [name, normalize(read('data32/' + name + '.js')).trimEnd()]));
const html = read('data/index.html');
const js = read('data/app.js');
const pages = read('data/pages.js');
const version = /const UI_VERSION\s*=\s*'([0-9A-Za-z.-]+)'/.exec(js)?.[1];
check('ESP8266 shell declares its platform', html.includes('data-platform="esp8266"'));
check('HTML uses versioned shared assets and one page bundle',
  version && ['style.css', 'pages.js', 'app.js'].every(name => html.includes('/' + name + '?v=' + version)) &&
  Object.keys(modules).every(name => !html.includes('/' + name + '.js')) &&
  html.indexOf('/pages.js?') < html.indexOf('/app.js?'));
const shared = text => normalize(text).replace(/^[ \t]*\/\* ESP32 only \*\/[^]*?\/\* end ESP32 only \*\/\n/gm, '');
check('app and CSS match shared Aura Orbit sources',
  ['app.js', 'style.css'].every(name => normalize(read('data/' + name)) === shared(read('data32/' + name))));
check('ESP8266 receives no winter markup, styles or scripts',
  !/winter|garland|snowcap|ESP32 only/i.test([html, js, pages, read('data/style.css')].join('\n')));
check('page bundle matches shared Aura Orbit modules in load order',
  normalize(pages).endsWith(Object.entries(modules).map(([name, content]) => '\n// ---- ' + name + '.js ----\n' + content + '\n').join('')));
const assets = ['index.html', 'style.css', 'app.js', 'pages.js'];
const hasGzip = name => fs.existsSync(path.join(root, 'data', name + '.gz'));
if (assets.some(hasGzip)) {
  for (const name of assets) {
    check(name + '.gz matches its source', hasGzip(name) &&
      gunzipSync(readBytes('data/' + name + '.gz')).equals(readBytes('data/' + name)));
  }
}
check('no individual page modules in the ESP8266 image',
  Object.keys(modules).every(name => !fs.existsSync(path.join(root, 'data', name + '.js'))));
check('no network dependencies outside the device', !/(?:src|href)\s*=\s*["']https?:\/\//i.test(html));

const unsupportedRequests = [];
const scope = vm.createContext({
  document: { documentElement: { dataset: { platform: 'esp8266' } } },
  required(route) {
    if (route === '/api/sensors') return { sensors: [], count: 0, onlineCount: 0 };
    if (route === '/api/ble' || route === '/api/mqtt') unsupportedRequests.push(route);
  },
  liveStatus: () => ({ clock: {}, system: {} }),
});
const sharedHelpers = js.slice(0, js.indexOf('const phaseTime'));
const views = vm.runInContext(pages + '\n' + sharedHelpers + `
  const detailsKeys = { sensors: /.*/ };
  const loadMessage = route => route;
  [sensorsView().html, systemView().html];
`, scope);
check('ESP8266 renders wired sensors and system without BLE or MQTT',
  unsupportedRequests.length === 0 && views[0].includes('DS18B20') && !/BLE|Bluetooth/.test(views[0]) &&
  views[1].includes('Wi-Fi') && !/MQTT/.test(views[1]));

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
  /setpoints: .*\.map\(/.test(modules.schedule));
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
  ['heating', 'cooling'].every(name => read('src/history/history.cpp').includes(
    'return cyc::cycleEstimate(' + name + '_, ' + name + 'Count_, TH_BACKUP_MAX_' +
    (name === 'heating' ? 'HEAT' : 'COOL') + '_SECONDS, elapsed);')));
// Решение владельца 16.10.2026: автомат резерва снова берёт ВЗВЕШЕННУЮ ОЦЕНКУ,
// а не «ровно последний цикл» (как было с 01.10.2026). Проверяется точка
// вызова: именно она, а не чистая backupSchedule(), решает, какие числа
// попадут в расписание фаз.
check('SENSOR_BACKUP schedule uses the weighted estimate, not the last cycle',
  /effHeat = enteringBackup \? estimatedHeating\(\) : 0;[\s\S]*effCool = enteringBackup \? estimatedCooling\(\) : 0;[\s\S]*seconds_\s*= 0;[\s\S]*mrl::backupSchedule\(\s*lastTempValid_,\s*effHeat, effCool,/
    .test(read('src/thermostat/thermostat.cpp')));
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
  /ds\.lossEvents/.test(modules.sensors) && !/busErrors/.test(modules.sensors)
  && /lossEvents\(\)/.test(read('src/temperature/temperature.h'))
  && /readGlitches\(\)/.test(read('src/temperature/temperature.h')));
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
  modules.system.includes("input('mqttPass', 'Новый пароль', '', 'password',") &&
  !/mqttPass"[\s\S]{0,60}?value=/.test(modules.system));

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
const optionalFiles = dir => fs.existsSync(path.join(root, dir))
  ? fs.readdirSync(path.join(root, dir)).map(f => dir + '/' + f) : [];
const SECRET_FILES = [
  'README.md', 'OPEN_ISSUES.md', 'USER_GUIDE_RU.md', 'TROUBLESHOOTING_RU.md', 'QUICK_START_RU.md',
  '.kilo/skills/ha-cleanup/SKILL.md', '.kilo/skills/ota-deploy/SKILL.md',
  '.kilo/skills/ui-release/SKILL.md',
  '.agents/skills/ha-cleanup/SKILL.md', '.agents/skills/ota-deploy/SKILL.md',
  '.agents/skills/ui-release/SKILL.md', 'docs/OTA_RECOVERY_RU.md', 'docs/OTA_RELIABILITY_PLAN_RU.md',
].concat(
  optionalFiles('.serena/memories'), optionalFiles('.kilo/plans'),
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
