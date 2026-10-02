// Разовый инструмент: ВЕРХНЯЯ ОЦЕНКА размера JSON-кадров.
//
// Не входит в прошивку и не запускается из PlatformIO.
//
// ЧТО ЭТО НЕ ЕСТЬ: не измерение. Каждый %u считается за 10 символов и каждый
// %s — за 20, тогда как в живом кадре большинство чисел однозначные, и оценка
// завышена примерно в 1,5 раза (для старого кадра: 358 байт на стенде против
// ~550 по этому счёту). Пользоваться ею можно только так: «меньше размера
// буфера» — повод разобраться, «больше» — не повод паниковать.
//
// Зачем при живых проверках на переполнение: переполнение буфера на этом
// проекте обнаруживается ТОЛЬКО на стенде (кадр молча уходит в лог, а
// интерфейс замирает), и оценка заранее показывает, докуда можно добавлять
// поля.
const fs = require('fs');
const src = fs.readFileSync('src/web/web.cpp', 'utf8');

function fnStart(name) {
  const i = src.indexOf(name);
  if (i < 0) { console.log('NOT FOUND', name); return null; }
  const j = src.indexOf('\nstatic ', i + 10);
  return src.slice(i, j < 0 ? src.length : j);
}

function estimate(body, label) {
  let total = 0;
  const re = /j\.(add|kvU|kv|kvB|kvS|kvN|kvF|addF|ch)\(([^;]*)\);/g;
  let m;
  while ((m = re.exec(body))) {
    const kind = m[1];
    const args = m[2];
    if (kind === 'ch') { total += 1; continue; }
    if (kind === 'addF') { total += 8; continue; }
    if (kind === 'kvB') { total += 8; continue; }
    if (kind === 'raw') { total += 8; continue; }
    const lit = /"((?:[^"\\]|\\.)*)"/.exec(args);
    // Вызовы без литерала (addF(boolStr(..)), raw(true/false), str(...))
// считаем по 8 байт: true/false — 5, вещественное с двумя знаками — 8.
// Раньше здесь стояло 24, и оценка была завышена на треть: почти каждый
// булев флаг кадра шёл через отдельный вызов без форматной строки.
    if (!lit) { total += 8; continue; }
    const s = lit[1].replace(/\\"/g, '"').replace(/\\n/g, '');
    const max = s
      .replace(/%-?l?u/g, 'X'.repeat(10))
      .replace(/%-?d/g, 'Y'.repeat(11))
      .replace(/%\.\d+f?/g, 'Z'.repeat(8))
      .replace(/%s/g, 'W'.repeat(20));
    total += max.length;
    if (process.env.LIST) console.log(String(max.length).padStart(4), s);
  }
  console.log(label, 'upper bound ~', total + 1, 'bytes');
  return total + 1;
}

estimate(fnStart('static bool buildWsMessage'), 'WS frame       (buf 512) ');
estimate(fnStart('static bool buildStatusJson'), 'status         (buf 3072)');
estimate(fnStart('static void handleHistory()'), '/api/history   (buf 3072)');
estimate(fnStart('static void handleGetSchedule()'), '/api/schedule  (buf 3072)');