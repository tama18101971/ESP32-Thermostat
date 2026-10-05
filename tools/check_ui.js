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
// CSS без комментариев. Тот же приём, что для исходников прошивки, и по той
// же причине: проверка «в файле нет зашитого цвета» иначе находит его в
// ПОЯСНЕНИИ, что именно этот цвет и был неправ — то есть ругается на
// комментарий, который объясняет ошибку. Объяснение в коде обязано быть
// возможным, поэтому проверяется код, а не текст.
const cssCode = css.replace(/\/\*[\s\S]*?\*\//g, '');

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
// ВНИМАНИЕ: текст сообщения не содержит имени режима ('Оба датчика
// потеряны…'), а условие — содержит. Проверяем по условию ветки.
check('SAFE MODE raises error',
      /s\.mode === 'SAFE MODE'\) \{[\s\S]{0,400}?'error'/.test(js));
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

// --- 6. [AUD-02] Защёлка без источника данных ------------------------------
// Признак обязан доезжать до интерфейса из полного снимка, а в живом
// WS-кадре его нет сознательно: буфер кадра 384 байта, и лишний код означал
// бы риск молча пропустить кадр целиком. Поэтому проверяем обе половины:
// поле есть в /api/status и интерфейс умеет восстановить его из fo + mode.
const web = read('src/web/web.cpp');
check('status exposes relayLatchedNoData', /relayLatchedNoData/.test(web));
check('status fills latchNoData from snapshot', web.includes('s.latchNoData'));
check('app.js uses relayLatchedNoData', js.includes('relayLatchedNoData'));
check('app.js recovers latch from fo + mode in live frame',
      /relayForcedOff[\s\S]{0,160}SENSOR BACKUP/.test(js));

// --- 7. [AUD-03] Потоковая отдача с бюджетом на проход петли ---------------
// Отдача внутри обработчика держала петлю занятую дольше порога watchdog'а,
// и медленный клиент из сети гасил отопление. Проверяем, что бюджет есть и
// что поток реально продолжается между проходами loop().
const cfg = read('include/config.h');
const portHttp = read('src/port/http.cpp');

// [04.10.2026, стенд] Content-Type статики на ESP8266 терялся по дороге:
// движок потока пишет заголовки ответа сам, мимо ядра сервера, а тип в него
// не передавали — стояло `(void)contentType` в порту и «text/html» в
// web.cpp. Итог был обманчивым: браузер ОТВЕРГАЕТ таблицу стилей с чужим
// типом (страница приходит текстом без оформления), но classic-скрипт с тем
// же типом выполняется — то есть «живые данные обновляются» и «стилей нет»
// наблюдаются одновременно, и оба симптома выглядят не связанными.
// Проверяем обе стороны: тип обязан доходить до ответа, и он обязан быть
// разным у css и js.
const staticTypes = web.match(/serveFile\([^)]*\)/g) || [];
check('static routes declare distinct content types',
      /serveFile\("\/style\.css",\s*"text\/css/.test(web) &&
      /serveFile\("\/app\.js",\s*"application\/javascript/.test(web));
// Проверка scoped к ТЕЛУ sendStaticFile(): (void)contentType в
// beginChunkedStream() — законное и другое (там тип ставит сетевой сток).
const sendStaticBodies =
  portHttp.match(/bool sendStaticFile\([\s\S]*?^\}/gm) || [];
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
// [04.10.2026, стенд] Бюджет прохода обнуляет streamService(), а на платформе,
// где потоком управляет сетевой сток, она выходит ДО обнуления. Значит
// счётчики там вечно нулевые, и budget-охрана закрывает шаги намертво:
// /api/graph и /api/graph/history отдавали начало документа без точки и без
// "]}" — невалидный JSON, который роняет график в браузере. /api/export при
// этом оставался целым (его шаг бюджет не спрашивает), и поэтому дефект не
// видели проверки. Проверка ловит именно эту связь: раз стек ведёт поток сам,
// охрана не должна его ограничивать.
const budgetFn = (web.match(/static bool streamBudgetLeft\(\)[\s\S]*?\n\}/) || [''])[0];
check('stream budget does not gate the stack-driven provider',
      /chunkedStreamAvailable\(\)\)\s*return true;/.test(budgetFn));
check('web.cpp limits stream by budget', web.includes('streamBudgetLeft'));
check('web::loop continues stream',
      /if \(g_stream\.kind != STREAM_NONE\) \{\s*streamService\(\);/m.test(web));
check('old blocking ChunkedJson removed', !web.includes('ChunkedJson'));
// Отдельного буфера чтения для serveFile больше нет: файл идёт через общий
// накопитель потока. Проверяем отсутствие объявления, а не упоминания в
// комментариях — история буфера в коде остаётся намеренно.
check('old serveFile read buffer removed', !/static\s+uint8_t\s+g_serveBuf/.test(web));

// --- 8. [AUD-03] Поток не переживает границу обработчика --------------------
// Найдено на стенде: ESP8266WebServer::_finalizeResponse() завершает
// chunked-поток сразу после возврата из обработчика, поэтому ответ,
// тело которого пишется между проходами loop(), уходил с ПУСТЫМ телом.
// Режим ядра (setContentLength(CONTENT_LENGTH_UNKNOWN) + send()) в
// потоковом пути использовать нельзя. Проверяем, что старый помощник
// исчез, а заголовки пишутся вручную.
check('streamStartHeaders (core chunked mode) removed', !web.includes('streamStartHeaders'));
check('streamRespondHead exists', web.includes('streamRespondHead'));
check('stream writes its own chunk terminator', /writeChunked\("", 0\)/.test(web));
// Ровно одно место в коде может переключать ядро в chunked-режим: страница
// результата прошивки, которая целиком пишется внутри обработчика.
// Комментарии не считаются: разбор вверху файла упоминает оба вызова.
const code = web.split('\n')
  .filter((line) => !/^\s*\/\//.test(line))
  .join('\n');
const history = read('src/history/history.h');
const chunkedSites = (code.match(/setContentLength\(CONTENT_LENGTH_UNKNOWN\)/g) || []).length;
check('core chunked mode used at most once (OTA result page)', chunkedSites <= 1);
check('stream response declares Connection: close', /Connection: close/.test(code));

// --- 9. Пути данных в снимке: подстановка нуля вместо «нет данных» --------
// Найдено на стенде 30.09.2026: строка диагностики датчиков читала
// `s.diagnostics`, которого в /api/status нет вообще (поля лежат в
// `s.system.diagnostics`). Пустой объект + `?? 0` давали «всё хорошо» всегда:
// строка показывала нули даже при неисправности. Тот же класс дефекта, что и
// надпись «нет адреса» у датчиков.
const diagIdx = js.indexOf("s.system?.diagnostics");
check('sensor diagnostics read from system.diagnostics', diagIdx >= 0);
check('missing diagnostics are shown, not defaulted to 0',
      /нет данных/.test(js));
check('sensor diag highlights faults', /diag-bad/.test(js) && /diag-bad/.test(css));
check('sensor diag says counters are since reboot', /с перезагрузки/.test(js));
// Ни один блок не должен молча подставлять 0 вместо отсутствующего снимка.
// Запасной вариант чтения допустим, но настоящий источник должен быть первым:
// иначе строка снова станет вечной нулевой.
check('primary diagnostics source is system.diagnostics',
      /s\.system\?\.diagnostics\s*\|\|\s*s\.diagnostics/.test(js));

// --- 9b. [C-02] Причина работы реле без измерений видна в интерфейсе ------
//
// Аудит 01.10.2026, блок 3: реле в резервном режиме работает по таймеру, и
// без этой строки «реле выключено» неотличимо от штатного состояния. Хуже:
// подпись «ведётся по статистике завершённых циклов» была ложной на
// холодном старте, где история НЕ читается, и интерфейс утверждал то, чего
// устройство не делает.
check('backup card has a reason line', html.includes('id="backupReason"'));
check('reason line names the missing feedback', /Обратной связи нет/.test(js));
check('cold start is told apart from history', /b\.coldStart/.test(js));
check('cold start text does not claim history use',
      /История циклов не использовалась/.test(js));
// Порядок обязателен: сначала признак наличия измерения, потом возраст.
// Иначе «0 минут» читается как «только что», а означает «не было ни разу».
const reasonIdx = js.indexOf('Обратной связи нет');
const coldIdx   = js.indexOf('if (b.coldStart)');
const validIdx  = js.indexOf('b.lastTempValid');
check('cold start branch comes first', coldIdx > 0 && coldIdx < validIdx);
check('age is only shown after the validity check', reasonIdx > validIdx);
// Возраст в кадре приходит в минутах, в снимке — в секундах. Смешивать их
// в одно поле нельзя: «0 минут» вместо «31 секунда» без признака источника.
check('live age is minutes, snapshot age is seconds',
      /lastTempAgeMinutes:\s*d\.bl/.test(js) &&
      /fmtDur\(b\.lastTempAgeSeconds\)/.test(js));
// Оценки остались справочными: автомат берёт последний успешный цикл, и
// подпись «Оценка нагрева» вводила бы в заблуждение.
check('backup estimates are labelled as reference only',
      /Справочно: взвешенная оценка нагрева/.test(js) &&
      !/Оценка нагрева:/.test(js));


// --- 10. [AUD-03] На сокете не блокируемся ----------------------------------

// 6d94f6c починил обрыв медленного клиента, и это работало. План AUDIT.md
// предложил «сократить таймаут записи до 500 мс» — и на телефоне по 2.4 ГГц
// симптом вернулся: у телефона в power-save окно приёмника мало, буфер
// отправки ESP заполняется, write() честно блокируется дольше 500 мс, и
// ЖИВОЙ клиент объявлялся мёртвым. Браузер получал обрезанный app.js.
//
// Правильный способ тот же, что у 6d94f6c по сути: решение об обрыве
// принимать по end-to-end прогрессу, а не по неудачной записи. Поэтому
// пишем только то, что сокет готов принять СЕЙЧАС (availableForWrite), и
// никогда не блокируемся.
check('stream writes only what the socket accepts', web.includes('availableForWrite'));
check('stream has a room helper', web.includes('streamChunkRoom'));
// Медленный клиент не должен порождать обрыв, поэтому в журнале не должно
// быть формулировки «клиент перестал читать»: у неблокирующей записи такой
// причины для обрыва не существует. Проверяется осмысленность сообщения, а не
// сам факт обрыва по реально упавшей записи.
check('no "client stopped reading" abort path', !code.includes('client stopped reading'));check('stall backstop is time based, not write based', web.includes('TH_HTTP_STREAM_STALL_MS'));
// Синтаксис менялся вместе со слоем порта (17b8ad0): сокет берётся через
// port::httpRawClient(g_server), а не g_server.client(). Проверка искала
// прежнюю форму и падала на коде, который обрыв обрабатывает правильно,
// то есть молчала о реальном дефекте, выдавая себя за зелёную.
check('disconnected client aborts at once',
      /!\s*(?:g_server\.client\(\)|cl)\.connected\(\)/.test(code));
const writeMs = /#define\s+TH_HTTP_STREAM_WRITE_MS\s+(\d+)UL/.exec(cfg);
check('write timeout is a backstop, not 500 ms',
      writeMs && parseInt(writeMs[1], 10) >= 1000);


// --- 11. [v3] Время, расписание и календарные даты ----------------------
//
// Проверяются не «наличие строк», а ПРАВИЛА, которые в этом проекте уже
// однажды нарушались молча:
//
//  * ручная и действующая уставки не смешаны в одно поле — иначе двигаешь
//    ползунок и не видишь эффекта, и это выглядит как поломка;
//  * действующая уставка приходит ЖИВЫМ кадром, а не 30-секундным снимком:
//    расписание меняет уставку по часам, и из снимка карточка отставала бы
//    полминуты;
//  * отсутствие времени отображается как отсутствие, а не как нулевая дата:
//    правдоподобное и неверное значение одновременно — худший вид подмены.
const api = read('src/thermostat/api.h');
check('time card present', html.includes('id="clockNow"'));
check('schedule card present', html.includes('id="schedCard"'));
check('schedule points editor present', html.includes('id="schedPoints"'));
// Удаление точки обязано спрашивать. Проверяется именно ПОРЯДОК: splice после
// await askConfirm, а не до него — иначе отмена диалога ничего не вернёт, а
// проверка на наличие askConfirm() рядом продолжала бы зелёнить.
const delHandler = /addEventListener\('click', async \(ev\) => \{[\s\S]*?data-del[\s\S]*?\}\)[\s\S]{0,900}?\n  \}\);/;
const delBlock = delHandler.test(js) ? js.match(delHandler)[0] : '';
check('deleting a schedule point asks for confirmation',
      /askConfirm\(\{/.test(delBlock) &&
      delBlock.indexOf('await askConfirm') < delBlock.indexOf('splice'));
check('confirmation names the point being deleted',
      /minStr\(p\.minute\)/.test(delBlock) && /p\.setpoint \/ 100/.test(delBlock));
check('confirmation dialog is styled, not a native confirm()',
      /function askConfirm/.test(js) && /modal-back/.test(js) &&
      /cancel\.focus\(\)/.test(js));
check('schedule card warns about the manual vs active setpoint',
      html.includes('id="schedManual"') && html.includes('id="schedActive"') &&
      /manualSetpoint/.test(web) && /activeSetpoint/.test(web));
check('live frame carries active setpoint', /j\.add\(",\\"as\\":"\)/.test(web));
check('live frame carries schedule state', /j\.add\(",\\"sc\\":%u"/.test(web));
check('live frame carries next change', /j\.add\(",\\"nc\\":%lu"/.test(web));
check('app.js merges live active setpoint', /activeSetpoint:\s*d\.as/.test(js));
check('app.js merges live schedule state',
      /state: d\.sc === 0 \? 'off'/.test(js) && /'unverified-time'/.test(js) &&
      /d\.sc === 3 \? 'unverified-time'/.test(js));
check('no-time schedule state is told apart from off',
      /'no-time'/.test(js) && /'active'/.test(js) && /Расписание включено, но ВРЕМЕНИ НЕТ/.test(js));
// [D-02] Неподтверждённое время — третье утверждение, а не синоним «времени
// нет»: лечатся случаи противоположно (NTP против батарейки в RTC). Если это
// состояние опять сольётся с no-time, интерфейс снова будет слать владельца
// менять сервер времени вместо батарейки.
check('unverified time is told apart from no-time',
      /Время НЕ ПОДТВЕРЖДЕНО/.test(js) &&
      /SCHED_UNVERIFIED = 3/.test(read('src/schedule/schedule.h')) &&
      /timeTrusted\(\)/.test(read('src/schedule/schedule.cpp')));
// [D-07] Начало цикла хранится, а не вычисляется: правка часов посреди цикла
// иначе сдвинула бы дату начала на величину этой правки.
check('cycle start is stored, not derived from duration',
      /uint32_t heatingStart\[CYCLE_HISTORY_SIZE\]/.test(read('src/storage/storage.h')) &&
      /static_assert\(sizeof\(CycleHistoryPayload\) == 128/.test(read('src/storage/storage.h')) &&
      /cycleStartEpoch_/.test(read('src/thermostat/thermostat.cpp')));
check('absent time is rendered as absent, not as 1970',
      /if \(!epoch\) return '—'/.test(js) && /время неизвестно/.test(js));
check('cycle table with calendar dates present',
      html.includes('id="cycTableBody"') && /startEpoch/.test(web) && /endEpoch/.test(web));
check('cycle timestamps are added BESIDE durations, not instead of them',
      /uint32_t heating\[CYCLE_HISTORY_SIZE\]/.test(read('src/storage/storage.h')) &&
      /uint32_t heatingEnd\[CYCLE_HISTORY_SIZE\]/.test(read('src/storage/storage.h')) &&
      /static_assert\(sizeof\(CycleHistoryPayload\) == 128/.test(read('src/storage/storage.h')));
// SENSOR_BACKUP кормится ДЛИТЕЛЬНОСТЯМИ. Время — дополнение, и проверяется
// здесь именно это: оценка фазы по-прежнему считается по массиву секунд.
check('SENSOR_BACKUP still estimates from durations only',
      /return cyc::cycleEstimate\(arr, count\);/.test(read('src/history/history.cpp')) &&
      /uint32_t estimatedHeating\(\) const;/.test(history));
check('thermostat core still reads one setpoint value',
      /regulator_\.setpoint   = schedule\(\)\.activeSetpoint\(s\.setpoint\);/.test(read('src/thermostat/thermostat.cpp')));
check('schedule never touches the relay pin',
      !/digitalWrite|setRelay/.test(read('src/schedule/schedule.cpp')));
// Расписание обязано переживать перезагрузку: flush() перед ребутом — тот же
// приём, что у настроек, иначе правка, ожидающая debounce, пропадала бы.
check('schedule is flushed before reboot', /schedule\(\)\.flush\(\);/.test(read('src/thermostat/api.cpp')));

// --- 12. [v3] Темы и отсутствие мигания [BUG, найден на стенде] ---------
//
// Четыре дефекта, каждый найден на живом устройстве, и каждый из них молчал:
//
//  * строка про действующую уставку мигала раз в 30 с и прыгала вёрстка —
//    величина читалась из поля, которое есть только в живом кадре
//    WebSocket, а снимок /api/status кладёт её в schedule.activeSetpoint;
//  * поля расписания были зашитым тёмным цветом и в светлой теме показывали
//    тёмный текст на тёмном фоне — цифр не видно вообще;
//  * нативные виджеты (поле времени) рисовались в теме ОС, а не страницы;
//  * кегль даты был 46 px — размером с героическую температуру, хотя дата
//    information второго ранга.
check('active setpoint is read through one helper',
      /function activeSetpointOf\(s\)/.test(js) &&
      js.indexOf('s.activeSetpoint') >= 0 &&
      /s\.schedule;/.test(js));
check('schedule inputs use theme variables, not hardcoded colours',
      /\.sched-pt input\[type=time\]/.test(cssCode) &&
      /\.sched-pt input\[type=time\][^{]*\{[^}]*var\(--bg-inner\)/.test(cssCode) &&
      !/\.sched-pt input[^{]*\{[^}]*#12161c/.test(cssCode));
// Кнопка удаления точки [найдено владельцем]: зашитый #1b2028 в тёмной теме
// случайно совпадал с --bg-inner и был незаметен, а в светлой давал тёмную
// кнопку на белой карточке с тёмной подписью ×. Проверяется и наличие
// переменной, и отсутствие любого зашитого цвета в этом правиле.
check('schedule delete button follows the theme',
      /\.sched-x \{[^}]*var\(--bg-inner\)/.test(cssCode) &&
      !/\.sched-x \{[^}]*#[0-9a-fA-F]{3,8}/.test(cssCode));

check('native widgets follow the page theme',
      /color-scheme: dark;/.test(cssCode) && /color-scheme: light;/.test(cssCode));
check('date is not sized like the hero temperature',
      /#clockNow \{ font-size: 21px/.test(cssCode));
check('time card has no duplicate source line',
      !html.includes('id="clockSource"') && !js.includes('clockSource'));

// --- 13. [телефон] Интерфейс на узком экране [найдено владельцем] ------
//
// Три правки, каждая из которых выглядит «мелочью», пока не посмотришь на
// телефон:
//
//  * текст кнопки «Сохранить расписание» не влезал и переносился;
//  * строка датчиков из четырёх счётчиков занимала половину экрана и
//    владелец не мог её пересказать — нужно «Исправно N»;
//  * колонки истории циклов складывались в одну до 520 px, хотя содержимое
//    («08 min (480 s)») в две колонки помещается с запасом на 360 px.
check('schedule save button text fits a phone',
      /id="btnSchedSave"[^>]*>Сохранить<\/button>/.test(html) &&
      !/>Сохранить расписание</.test(html));
check('sensor line is reduced to a plain verdict',
      /Исправно \$\{healthy\}/.test(js) &&
      // счётчики НЕ удалены, а спрятаны за ненулевым: иначе владелец
      // теряет единственный способ узнать о «дёрганьях» шины
      /faults > 0/.test(js) && /crcErrors/.test(js));
check('healthy verdict agrees with the per-sensor OK pill',
      /sen\['online' \+ i\] && sen\['valid' \+ i\]/.test(js));
check('cycle history columns stay side by side on a phone',
      /\.cycles \{[^}]*grid-template-columns: 1fr 1fr/.test(cssCode) &&
      !/max-width: 5\d\dpx[^}]*\.cycles[^}]*1fr;/.test(cssCode) &&
      /max-width: 360px[^}]*\.cycles[^}]*grid-template-columns: 1fr;/.test(cssCode));

// --- 14. Контракт PUT /api/schedule: ГРАДУСЫ, а не сотые -------------------
//
// Найдено владельцем как «кнопка сохранения в карточке РАСПИСАНИЕ не
// работает»: устройство хранит уставку в сотых, но PUT принимает ГРАДУСЫ —
// api.cpp умножает присланные на 100, и 2100 * 100 = 210000 переполняет
// int16_t. normalize() отбрасывал ВСЕ точки, handlePutSchedule() отвечал
// 400 «no valid points», а интерфейс показывал голый «HTTP 400».
// Проверяются ОБЕ стороны контракта: прошивка умножает, интерфейс делит.
// Ни одна сторона в отдельности не защищает от повторения — ломает именно
// рассогласование.
const apiCpp = read('src/thermostat/api.cpp');
check('firmware converts schedule setpoints from degrees to centi',
      apiCpp.includes('(int16_t)(setpoints[i] * 100.0f)'));
check('app.js sends schedule setpoints in degrees, not centi',
      /setpoints\.push\(p\.setpoint \/ 100\)/.test(js) &&
      !/setpoints\.push\(p\.setpoint\)/.test(js));
// Ошибка обязана называть причину: без неё отказ 400 неотличим от
// «кнопка не нажимается», и следующий раз искать придётся заново.
check('http errors carry the device reason, not just the status',
      (js.match(/errorDetail\(r\)/g) || []).length >= 4);
// Чекбокс «Расписание включено» при локальных правках не сбрасывается
// 30-секундным опросом — иначе выключенное расписание сохраняется вместо
// включённого, и кнопка выглядит «не работающей».
check('schedule toggle survives the poll while there are local edits',
      /if \(en && !state\.sched\.dirty && document\.activeElement !== en\)/.test(js));

// --- 15. Пустое расписание — очистка, а не 400 ------------------------------
// Диалог удаления последней точки обещает: «расписание станет пустым». Если
// обработчик отвечает 400 «no valid points», обещание невыполнимо в принципе:
// setEntries(0) пустое расписание ПРИНИМАЕТ, а отказ рождается раньше, при
// нормализации. Вторая половина проверки — частичный PUT («только включение»)
// не должен читаться как «очистить»: обе ошибки выглядят одинаково (count == 0).
const putSched = (web.match(/static void handlePutSchedule\(\)[\s\S]{0,6000}?\n\}/) || [''])[0];
check('empty schedule is a legal clear, not a 400',
      /p\.hasPoints && p\.count > 0/.test(putSched) &&
      /no valid points/.test(putSched));
check('apply does not touch points when the request had none',
      /ps\.hasPoints\s*=\s*p\.schedule\.hasPoints/.test(web) &&
      /bool\s+hasPoints/.test(read('src/web/command_queue.h')));
check('mock mirrors the empty-schedule rule',
      /hasPoints && minutes\.length > 0 && !uniq\.length/.test(read('tools/mock_server.js')) &&
      /if \(hasPoints\) SCHED\.points = uniq/.test(read('tools/mock_server.js')));

console.log(failed ? `\n${failed} check(s) FAILED` : '\nAll UI checks passed');
process.exit(failed ? 1 : 0);
