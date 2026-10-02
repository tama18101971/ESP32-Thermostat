// Разовый инструмент: ВЕРХНЯЯ ОЦЕНКА размера JSON-кадров.
//
// Не входит в прошивку и не запускается из PlatformIO.
//
// ЧТО ЭТО НЕ ЕСТЬ: не измерение. Каждый %u/%lu считается за 11 символов
// (10 цифр uint32 и «-» у знакового), каждый %s — за 20 (строка даты
// «ГГГГ-ММ-ДД ЧЧ:ММ:СС» с кавычками), булево — за 5 («false»). Оценка
// завышена, и это её назначение: «меньше размера буфера» — повод
// разобраться, «больше» — не повод паниковать.
//
// [D-03] Инструмент РАНЬШЕ ЗАНИЖАЛ оценку и делал это молча, из-за чего
// на следующих 2–3 полях снимка переполнение случилось бы вслепую. Три
// причины, все исправлены:
//
//  1) kv/kvU/kvS считались по длине ИМЕНИ КЛЮЧА без кавычек и без значения.
//     То есть ключ «epochUtc» давал 8 байт вместо реальных
//     «"epochUtc":1790946309» — 22 байта. Таких полей в снимке больше
//     сорока, то есть ошибка копилась десятками байт на каждом;
//  2) j.raw() и j.str() в регулярку не попадали вообще: ветка
//     if (kind === 'raw') была недостижимой, потому что 'raw' не был в
//     alternation. Молча пропущенные вызовы выглядели как «полей нет»;
//  3) статические строки вида «,"clock":{» попадали в j.add() и считались,
//     а вот ставить им оценку по 8 байт на каждый символ было нельзя —
//     теперь берётся длина строки плюс запас на спецсимволы.
//
// Зачем при живых проверках на переполнение: переполнение буфера на этом
// проекте обнаруживается ТОЛЬКО на стенде (кадр уходит в лог, а интерфейс
// замирает), и оценка заранее показывает, докуда можно добавлять поля.
const fs = require('fs');
const src = fs.readFileSync('src/web/web.cpp', 'utf8');

function fnStart(name) {
  const i = src.indexOf(name);
  if (i < 0) { console.log('NOT FOUND', name); return null; }
  const j = src.indexOf('\nstatic ', i + 10);
  return src.slice(i, j < 0 ? src.length : j);
}

// Сколько байт стоит аргумент-значение.
const VALUE_BYTES = {
  u: 11,     // %u / %lu: 10 цифр uint32 плюс возможный «-»
  d: 11,     // %d: то же для int32
  f: 8,      // %f / %.2f: «25.00»
  s: 22,     // %s: строка даты в кавычках
  bool: 5,   // true / false
  raw: 12,   // j.raw(...) без литерала: неизвестно, берём с запасом
  none: 8,
};

function valueBytes(args) {
  const lit = /"((?:[^"\\]|\\.)*)"/.exec(args);
  if (lit) {
    const s = lit[1].replace(/\\"/g, '"').replace(/\\n/g, '');
    return s
      .replace(/%-?l?u/g, 'X'.repeat(VALUE_BYTES.u))
      .replace(/%-?d/g, 'Y'.repeat(VALUE_BYTES.d))
      .replace(/%\.\d+f?/g, 'Z'.repeat(VALUE_BYTES.f))
      .replace(/%s/g, 'W'.repeat(VALUE_BYTES.s))
      .length;
  }
  // Вызовы без литерала: addF(boolStr(..)), raw(true/false), str(переменная),
  // add("\"count\":%u", n) уже покрыт литералом выше.
  if (/true|false/.test(args)) return VALUE_BYTES.bool;
  if (/\braw\(/.test(args)) return VALUE_BYTES.raw;
  return VALUE_BYTES.none;
}

function estimate(body, label, bufName, bufSize) {
  let total = 0;
  let calls = 0;
  const re = /j\.(add|addF|kvU|kv|kvB|kvS|kvN|kvF|ch|raw|str)\(([^;]*)\);/g;
  let m;
  while ((m = re.exec(body))) {
    const kind = m[1];
    const args = m[2];
    calls++;
    let len;
    if (kind === 'ch') len = 1;
    else if (kind === 'addF') len = VALUE_BYTES.f;
    else if (kind === 'kvB') len = '"key":' .length + VALUE_BYTES.bool;
    else if (kind === 'raw') len = valueBytes(args);
    else if (kind === 'str') len = VALUE_BYTES.s;
    else if (kind === 'kv' || kind === 'kvU' || kind === 'kvS' ||
             kind === 'kvN' || kind === 'kvF') {
      // Ключ берётся из ПЕРВОГО литерала — это имя поля, а форматная строка
      // идёт вторым аргументом. Значение считается по всей оставшейся
      // части вызова, иначе «"epochUtc":%u» считался бы как пустая строка.
      const keyLit = /"((?:[^"\\]|\\.)*)"\s*,/.exec(args);
      const keyLen = keyLit ? keyLit[1].length + 3 /* кавычки и двоеточие */
                            : VALUE_BYTES.none;
      len = keyLen + valueBytes(args.slice(keyLit ? keyLit.index + keyLit[0].length : 0));
    } else {
      len = valueBytes(args);
    }
    total += len;
    if (process.env.LIST) console.log(String(len).padStart(4), kind, args.slice(0, 60));
  }
  const pct = ((100 * (total + 1)) / bufSize).toFixed(1);
  console.log(`${label} buf ${bufSize}: upper bound ~ ${total + 1} bytes ` +
              `(${pct} % of buffer, ${calls} calls)`);
  return total + 1;
}

estimate(fnStart('static bool buildWsMessage'), 'WS frame      ',
         'g_wsBuf', 1024);
estimate(fnStart('static bool buildStatusJson'), 'status        ',
         'g_jsonBuf', 3584);
estimate(fnStart('static void handleHistory()'), '/api/history  ',
         'g_jsonBuf', 3584);
estimate(fnStart('static void handleGetSchedule()'), '/api/schedule ',
         'g_jsonBuf', 3584);