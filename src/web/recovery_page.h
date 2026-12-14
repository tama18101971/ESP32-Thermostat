#pragma once

namespace th::web {

// Standalone even with an unmountable filesystem. No imports or stored credentials.
inline constexpr char kRecoveryPage[] = R"RECOVERY(<!doctype html>
<html lang="ru"><head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1, viewport-fit=cover">
<title>Обновление · Aura 6</title>
<link rel="icon" href="data:,">
<style>
*{box-sizing:border-box}
[hidden]{display:none!important}
body{
  color-scheme:dark;--bg:#10151c;--panel:#19232e;--ink:#edf3f7;--dim:#a2b1c1;--line:#9cb4cd30;
  --accent:#89c9f5;--tint:#89c9f511;--ring:#344351;--good:#81dabb;--bad:#ff9e99;--amber:#f6cb70;
  margin:0;color:var(--ink);background:radial-gradient(ellipse at 30% 0%,var(--tint),transparent 65%),var(--bg);
  min-height:100vh;font:15px/1.48 "Segoe UI Variable Text","Segoe UI",system-ui,sans-serif;font-variant-numeric:tabular-nums
}
body.light{color-scheme:light;--bg:#f4f6f7;--panel:#fff;--ink:#182733;--dim:#4e6272;--line:#304a662c;
  --accent:#166ba3;--tint:#166ba30a;--ring:#cad6df;--good:#087855;--bad:#b62442;--amber:#945100}
button,input,select{font:inherit;color:inherit;min-width:0}
button,a,summary{cursor:pointer;touch-action:manipulation}
button{border:0;background:none;min-height:44px;padding:0}
button:disabled{opacity:.48;cursor:default}
a{color:inherit;text-decoration:none}
button:enabled:hover,a:hover,summary:hover{color:var(--accent)}
:focus-visible{outline:3px solid var(--accent);outline-offset:3px}
svg{width:21px;height:21px;fill:none;stroke:currentColor;stroke-width:1.6;stroke-linecap:round;stroke-linejoin:round;flex:none}
header,main{width:min(1080px,90%);margin:auto}
header,.brand,.bar,.pair,.center,nav,.btn{display:flex;align-items:center;gap:12px}
header,.pair,.bar{justify-content:space-between}
header{height:78px;border-bottom:1px solid var(--line)}
.brand{gap:8px;font-size:32px;letter-spacing:-.07em;font-weight:350;line-height:1}
.brand svg{height:36px;width:36px;color:var(--accent);stroke-width:2}
.brand small{align-self:flex-start;margin:5px 0 0 -4px;font-size:11px;letter-spacing:0}
#theme,#eye{display:grid;place-items:center;width:44px}
#link{margin-left:auto}
.light #theme circle,.light #sun,body:not(.light) #moon{display:none}
#theme{border:1px solid var(--line);border-radius:50%}
#home{margin-right:auto;margin-left:20px}
#link{display:flex;gap:8px;align-items:center;font-size:13px}
#link:before{content:"";width:7px;height:7px;border-radius:50%;background:var(--amber)}
#link.online:before{background:var(--good);box-shadow:0 0 0 4px #81dabb15}
main{padding:36px 0 50px}
h1,h2,.dial b{font-family:"Segoe UI Variable Display","Segoe UI",system-ui,sans-serif;font-weight:350;line-height:1.14;letter-spacing:-.045em;margin:0}
h1{font-size:clamp(31px,4vw,46px)}
h2{font-size:25px;font-weight:450;letter-spacing:-.025em}
p{margin:8px 0 0}
p,small,summary,#home,#link,nav button,dt{color:var(--dim)}
small,#home,p{font-size:14px}
.layout{display:grid;grid-template-columns:32% 1fr;gap:7%;margin-top:32px}
aside,article{min-width:0}
aside{padding:10px 0}
.dial{width:min(236px,90%);aspect-ratio:1;margin:auto;position:relative;text-align:center;display:grid;place-content:center;
  border-radius:50%;background:radial-gradient(circle,var(--tint) 48%,transparent 71%)}
.dial svg{position:absolute;inset:0;width:100%;height:100%;stroke-width:4;color:var(--ring)}
.dial b{font-size:46px;color:var(--accent);margin:2px 0 5px}
.dial small{font-size:13px}
#arc{stroke:var(--accent);transition:stroke-dasharray .25s}
#chip{position:absolute;bottom:8%;left:0;right:0;font-size:13px;color:var(--dim)}
dl{margin:6px 0}
.pair{padding:13px 0;border-bottom:1px solid var(--line);font-size:14px}
dd{margin:0;text-align:right;overflow-wrap:anywhere}
summary{padding:14px 0;font-size:14px}
pre{white-space:pre-wrap;overflow-wrap:anywhere;color:var(--dim);font:13px/1.65 Consolas,monospace}
details a{color:var(--accent);font-size:13px}
nav{gap:22px;border-bottom:1px solid var(--line);margin-bottom:26px}
nav button{display:flex;align-items:center;gap:8px;padding:10px 2px 15px;border-bottom:2px solid transparent;margin-bottom:-1px}
nav [aria-pressed=true]{color:var(--accent);border-color:currentColor}
#drop{position:relative;display:grid;justify-items:center;gap:6px;border:1px dashed var(--ring);border-radius:16px;
  margin-top:20px;padding:22px 10px;text-align:center;background:var(--tint);cursor:pointer}
#drop svg{width:32px;height:32px;color:var(--accent)}
#drop strong{font-weight:550;color:var(--accent)}
#drop small{font-size:13px;overflow-wrap:anywhere;max-width:100%}
#drop:hover,#drop:focus-within,#drop.over{border-color:var(--accent);background:var(--panel)}
#files{position:absolute;inset:0;width:100%;height:100%;opacity:0;cursor:pointer}
#chosen{overflow-wrap:anywhere;font-size:14px;color:var(--good)}
#clear{font-size:13px;color:var(--accent)}
#access{margin-top:13px;font-size:14px;container-type:inline-size}
#count{margin-left:auto;color:var(--dim);font-size:13px}
#digits,.group{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:22px}
.group{grid-template-columns:repeat(8,minmax(0,1fr));gap:5px}
.group input{width:100%;padding:0;text-align:center;height:48px;font:19px ui-monospace,Consolas,monospace;
  background:var(--panel);border:1px solid var(--line);border-radius:9px;caret-color:var(--ink)}
.group input:valid{background:var(--tint);border-color:var(--accent)}
.group input:focus{border-color:var(--heat,#ffad72);outline:1px solid var(--heat,#ffad72);outline-offset:0}
.light .group input{--heat:#b04c14}
#keyHint{font-size:12px;color:var(--dim)}
#keyHint.error{color:var(--bad)}
@container (max-width:530px){#digits{grid-template-columns:1fr;gap:10px}.group input{height:44px}}
@media(prefers-reduced-motion:no-preference){
  .group input:valid{animation:pop .18s ease-out}
  @keyframes pop{50%{transform:scale(1.075)}}
}
select{width:100%;height:48px;margin:12px 0;border:1px solid var(--line);background:var(--panel);border-radius:12px;padding:3px 8px 3px 15px}
.btn{justify-content:center;padding:11px 22px;min-height:48px;border-radius:28px;border:1px solid var(--line);font-weight:550;font-size:14px}
.primary,.primary:enabled:hover{background:var(--accent);color:var(--bg);border-color:transparent}
.primary:enabled:hover{filter:brightness(1.09)}
#next{width:100%;margin:20px 0 10px}
#hint{font-size:13px;text-align:center}
.notice{color:var(--amber);align-items:flex-start;font-size:14px}
#result,#status:not(:empty){border-left:2px solid currentColor;padding:6px 14px;margin:16px 0;overflow-wrap:anywhere;color:var(--accent)}
#result:empty{display:none}
#result.error,#status.error{color:var(--bad)}
#result.ok{color:var(--good)}
#restore{border-top:1px solid var(--line);margin-top:22px}
#frame{width:100%;height:330px;border:1px solid var(--line);border-radius:14px;margin:14px 0}
dialog{background:var(--panel);color:var(--ink);border:1px solid var(--line);padding:26px;border-radius:20px;max-width:min(430px,92vw);box-shadow:0 18px 70px #0005}
dialog::backdrop{background:#050a12ab}
dialog .center,#trial .center{margin-top:18px;flex-wrap:wrap}
dialog p{overflow-wrap:anywhere;white-space:pre-line}
progress{width:100%;accent-color:var(--accent);height:10px}
@media(max-width:850px){
  .layout{grid-template-columns:1fr;gap:12px;margin-top:12px}
  aside{display:grid;grid-template-columns:150px 1fr;gap:0 18px;align-items:center;padding:0}
  .dial{width:100%}.dial b{font-size:30px}.dial small,#chip{font-size:11px}
  aside details{grid-column:1/-1}
  .pair{padding:9px 0;font-size:13px}
  main{padding-top:24px}
}
@media(max-width:560px){
  header{height:64px;gap:10px}.brand{font-size:25px;gap:5px}.brand svg{width:28px}
  #home{margin-left:2px;font-size:12px}#link{font-size:0;gap:0}
  aside{grid-template-columns:35% 1fr;gap:0 12px}
  .dial b{font-size:clamp(21px,6.6vw,30px)}.dial small,#chip{font-size:10px}
  .pair{gap:5px;font-size:12px;padding:8px 0}
  nav{justify-content:space-between;gap:2px;margin-bottom:20px}
  nav button{flex-direction:column;gap:5px;font-size:clamp(10px,3.15vw,14px);padding:6px 0 10px}
  h2{font-size:22px}#drop{padding:16px 6px}
  .btn{padding-inline:16px}dialog{padding:20px}
}
@media(prefers-reduced-motion:reduce){*{transition:none!important}}
#summary,#result,#steps{white-space:pre-line;overflow-wrap:anywhere}
#summary,#steps{color:var(--ink);line-height:1.75}
#summary.warn,#clock{color:var(--amber)}
#steps{border-left:2px solid var(--accent);padding-left:14px}
#finish a{margin-top:18px}
#finish p{line-height:1.7}
#help{font-size:12px}
#help summary{padding:6px 0}
#frame{height:clamp(280px,44vh,540px)}
#trial .center{gap:8px;margin-top:10px}
#trial .btn{flex:auto}
#arc{transition:stroke-dasharray .35s,stroke .3s}
.dial[data-tone=ok] #arc{stroke:var(--good)}
.dial[data-tone=error] #arc{stroke:var(--bad)}
.dial[data-tone=error] b{color:var(--bad)}
.dial[data-tone=ok] b{color:var(--good)}
.dial[data-spin=true] #arc{animation:wait 1.6s ease-in-out infinite alternate}
@keyframes wait{from{stroke-dasharray:12 100}to{stroke-dasharray:90 100}}
@media(prefers-reduced-motion:reduce){.dial[data-spin=true] #arc{animation:none}#arc{transition:none}}
.dial[data-pair=true] b{font-size:clamp(14px,2.1vw,28px);letter-spacing:-.03em}
@media(max-width:680px){
  nav{display:grid;grid-template-columns:repeat(4,auto);gap:3px}
  nav button{flex-direction:column;gap:4px;padding:5px 0;font-size:clamp(10px,2.95vw,13px)}
  .layout{margin-top:4px}aside{padding:0}
  header,main{width:93%}main{padding-top:16px}
  #trial .center{padding:8px 0}
  #trial .btn{padding:9px 10px;font-size:13px}
  #trial #result{margin:6px 0}
  #drop{margin-top:12px}
}
</style></head>
<body>
<header>
  <a class="brand" href="/" aria-label="Aura 6"><svg viewBox="0 0 40 40"><path d="M7.9 31.7A17 17 0 1 1 32.1 31.7" opacity=".58"/><path d="M12.1 27.5A11 11 0 1 1 27.9 27.5M16.4 23.3A5 5 0 1 1 23.6 23.3"/><circle cx="20" cy="33" r="1.8" fill="currentColor"/></svg>aura<small>6</small></a>
  <a id="home" href="/">‹ К термостату</a>
  <span id="link" role="status">Подключение…</span>
  <button id="theme" aria-label="Сменить тему"><svg viewBox="0 0 24 24"><path id="sun" d="M12 2v2m0 16v2M2 12h2m16 0h2M5 5l1 1m12 12 1 1M5 19l1-1M18 6l1-1"/><circle cx="12" cy="12" r="5"/><path id="moon" d="M20 14A9 9 0 0 1 10 3a9 9 0 1 0 10 11Z"/></svg></button>
</header>
<main>
<h1>Обновление по Wi-Fi</h1>
<div id="status" role="status"></div>
<div class="layout">
<aside>
  <div class="dial" id="dial">
    <svg viewBox="0 0 200 200" aria-hidden="true">
      <path d="M37 163 A89 89 0 1 1 163 163"/>
      <path id="arc" d="M37 163 A89 89 0 1 1 163 163" pathLength="100" stroke-dasharray="0 100"/>
      <path d="M44 156 A79.2 79.2 0 1 1 156 156" stroke-width="6" stroke-linecap="butt" pathLength="360" stroke-dasharray="1 5"/>
    </svg>
    <small id="meter">Прошивка</small><b id="value">—</b><span id="chip"></span>
  </div>
  <dl>
    <div class="pair"><dt id="verLabel">Интерфейс</dt><dd id="version">—</dd></div>
    <div class="pair"><dt id="diskLabel">Хранилище</dt><dd id="disk">—</dd></div>
    <div class="pair"><dt>Блокировка реле</dt><dd id="relay">—</dd></div>
  </dl>
  <details><summary>Диагностика устройства</summary><pre id="info"></pre><a href="/api/ota/status">Открыть данные JSON ↗</a></details>
</aside>
<article>
  <nav aria-label="Что обновить">
    <button data-mode="all"><svg viewBox="0 0 24 24"><path d="M12 16V3m-5 5 5-5 5 5M4 14v6h16v-6"/></svg>Комплект</button>
    <button data-mode="firmware"><svg viewBox="0 0 24 24"><rect x="5" y="5" width="14" height="14" rx="3"/><path d="M9 2v3m6-3v3M9 19v3m6-3v3M2 9h3m-3 6h3m14-6h3m-3 6h3M9 9h6v6H9z"/></svg>Прошивка</button>
    <button data-mode="ui"><svg viewBox="0 0 24 24"><rect x="2" y="4" width="20" height="16" rx="3"/><path d="M2 9h20M10 9v11"/></svg>Интерфейс</button>
    <button data-mode="filesystem"><svg viewBox="0 0 24 24"><path d="M3 11a9 9 0 1 1 2 7M3 5v6h6M12 7v5l3 2"/></svg>Восстановление</button>
  </nav>
  <h2 id="heading"></h2><p id="description"></p>
  <p id="steps" hidden></p>
  <div id="finish" hidden><p id="report"></p><a class="btn primary" href="/">Открыть термостат</a>
    <button class="btn" id="continueUi">Обновить интерфейс</button></div>
  <div id="upload">
    <label id="drop">
      <svg viewBox="0 0 24 24"><path d="M12 16V3m-5 5 5-5 5 5M3 15v4a2 2 0 0 0 2 2h14a2 2 0 0 0 2-2v-4"/></svg>
      <strong id="pick"></strong><small id="formats"></small>
      <input id="files" type="file">
    </label>
    <div class="bar" id="selection" hidden><span id="chosen"></span><button id="clear">Очистить</button></div>
    <p id="summary"></p>
  </div>
  <div id="trial" hidden>
    <p id="trialText"></p>
    <p id="clock"></p>
    <div id="trialResult"></div>
    <iframe id="frame" title="Проверка интерфейса" sandbox="allow-scripts" hidden></iframe>
    <div class="center"><button id="discard" class="btn">Оставить прежний</button><button id="preview" class="btn" hidden>Повторить проверку</button><button id="commit" class="btn primary" disabled>Применить новый</button></div>
  </div>
  <details id="restore" hidden>
    <summary id="restoreSummary">Вернуться к другой версии интерфейса</summary>
    <select id="releases" aria-label="Сохранённый выпуск"></select>
    <button class="btn" id="select">Переключить интерфейс</button>
  </details>
  <div id="access">
    <div class="bar">
      <label id="keyLabel" for="token">Ключ доступа</label>
      <span id="count">0 / 16</span>
      <button id="eye" aria-label="Показать ключ"><svg viewBox="0 0 24 24"><path d="M2 12Q12 -3 22 12Q12 27 2 12Z"/><circle cx="12" cy="12" r="3"/><path id="slash" d="M3 3l18 18" hidden/></svg></button>
    </div>
    <div id="digits" role="group" aria-labelledby="keyLabel" aria-describedby="keyHint">
      <div class="group"></div><div class="group"></div>
    </div>
    <p id="keyHint" role="status"></p>
    <details id="help"><summary>Где взять ключ и файлы?</summary>Ключ из 16 знаков указан в журнале запуска устройства. Используйте файлы выпуска для своей модели от разработчика. На этой странице ключ хранится только до завершения операции или закрытия вкладки.</details>
  </div>
  <progress id="progress" max="100" hidden aria-label="Передача файла"></progress>
  <div id="normalResult"><div id="result" role="status"></div></div>
  <button class="btn primary" id="next" disabled></button>
  <p id="hint"></p>
</article>
</div></main>
<dialog id="question" aria-labelledby="questionTitle">
  <h2 id="questionTitle"></h2><p id="warning"></p>
  <div class="center"><button class="btn" id="cancel" autofocus>Отмена</button><button class="btn primary" id="accept">Продолжить</button></div>
</dialog>
<script>
'use strict';
const el = id => document.getElementById(id);
const text = (id, value) => { el(id).textContent = value; };
const show = (id, visible) => el(id).toggleAttribute('hidden', !visible);
const modes = {
  all:['update-all','Обновить термостат','Один комплект для прошивки и веб-интерфейса. Уже установленные компоненты будут пропущены.','update.aura','Установить обновление'],
  firmware:['update-firmware','Обновить прошивку','Выберите файл прошивки для вашей платы. Термостат проверит его перед установкой.','firmware.bin','Установить прошивку'],
  ui:['update-interface','Обновить интерфейс','Проверка начнётся автоматически. До вашего подтверждения работает текущая версия.','thermostat-ui.bin','Загрузить для проверки'],
  filesystem:['emergency','Восстановить хранилище','Используйте полный образ для этой платы. Запись удалит обе копии интерфейса.','recovery.aura или littlefs.bin + littlefs.json','Восстановить хранилище']
};
const tabs = Array.from(document.querySelectorAll('nav button'));
const hashMode = () => Object.keys(modes).find(k => '#'+modes[k][0] === location.hash);
let mode = hashMode() || 'all', state, online = false, busy = false, reading = false;
let bin, json, checked = '', checkTimer, waiting, progress, first = true;
let plan, preparing = false, finish = '', trialEnd = 0, previewId = '', timedOut = false;
let selection = 0, step = '', lastTrial = '';
const digits = [];
const key = () => digits.map(field=>field.value).join('');
const separators = /[\s\-\u2010-\u2015\u2212]/g;
function keyHint(error='') {
  text('count',key().length+' / 16');
  text('keyHint',error || 'Введите по одному знаку или вставьте весь ключ в любую ячейку.');
  el('keyHint').classList.toggle('error',!!error);
}
function insertKey(raw,at) {
  const value = raw.replace(separators,'');
  if (!value) return;
  if (value.length===16) at=0;
  else if (value.length===8) at=at<8 ? 0 : 8;
  if (!/^[\da-f]+$/i.test(value) || at+value.length>16) {
    keyHint('Допустимы 16 знаков — цифры и буквы A–F. Проверьте длину и раскладку.');
    return;
  }
  for (const char of value) digits[at++].value=char;
  keyHint();
  const next=digits[Math.min(at,15)];
  next.focus(); next.select();
}
for (const group of document.querySelectorAll('#digits .group')) {
  for (let n=0;n<8;n++) {
    const i=digits.length;
    const field=document.createElement('input');
    if (!i) field.id='token';
    field.type='password';
    field.required=true;
    field.autocomplete='off';
    field.autocapitalize='off';
    field.spellcheck=false;
    field.setAttribute('aria-label','Знак '+(i+1)+' из 16');
    field.onfocus=()=>field.select();
    field.onclick=()=>field.select();
    field.onpaste=e=>{
      e.preventDefault();
      insertKey(e.clipboardData.getData('text/plain'),i);
    };
    field.oninput=e=>{
      const value=field.value;
      field.value='';
      if (value) insertKey(value,i);
      else keyHint();
    };
    field.onkeydown=e=>{
      if (e.ctrlKey || e.metaKey || e.altKey || e.isComposing) return;
      if (e.key==='Backspace' || e.key==='Delete') {
        e.preventDefault();
        const index=e.key==='Backspace' && !field.value && i ? i-1 : i;
        digits[index].value=''; digits[index].focus(); keyHint();
      } else if (e.key==='ArrowLeft' || e.key==='ArrowRight') {
        e.preventDefault();
        digits[i+(e.key==='ArrowLeft'?-1:1)]?.focus();
      } else if (e.key.length===1) {
        e.preventDefault();
        insertKey(/^[а-яё]$/i.test(e.key) && /^Key[A-F]$/.test(e.code) ? e.code[3] : e.key,i);
      }
    };
    group.append(field);
    digits.push(field);
  }
}
keyHint();
const validKey = () => /^[a-f0-9]{16}$/i.test(key());
const kb = n => Math.ceil(n / 1024) + ' КБ';
const version = id => id ? id.replace(/-[0-9a-f]{10}$/i,'') : 'Нет';
const board = p => p === 'esp32dev' ? 'ESP32' : p === 'esp32-c3-devkitm-1' ? 'ESP32-C3' : p;
function tell(message, kind='') {
  text('result', message);
  el('result').className = kind;
  el('dial').dataset.tone=kind;
}
function theme(light) {
  document.body.classList.toggle('light',light);
  el('theme').setAttribute('aria-pressed',String(light));
}
try { theme(localStorage.getItem('aura.theme') === 'light'); } catch {}
el('theme').onclick = () => {
  const light = !document.body.classList.contains('light');
  theme(light);
  try { localStorage.setItem('aura.theme',light ? 'light' : 'dark'); } catch {}
};
function reveal(visible) {
  for (const field of digits) field.type=visible?'text':'password';
  el('eye').setAttribute('aria-label',visible ? 'Скрыть ключ' : 'Показать ключ');
  show('slash',visible);
}
el('eye').onclick=()=>reveal(digits[0].type==='password');
function clearKey() {
  for (const field of digits) field.value='';
  reveal(false); keyHint();
}
function duration(ms) {
  const seconds=Math.max(0,Math.ceil(ms/1000));
  return [Math.floor(seconds/60),seconds%60].map(n=>String(n).padStart(2,'0')).join(':');
}
function meter(percent) {
  const ui=mode==='ui', fs=mode==='filesystem', f=state?.filesystem;
  const all=mode==='all';
  const free=f?.mounted ? f.total-f.used : 0;
  let label=ui?'Web UI':fs?'Свободно':all?'Комплект':'Прошивка';
  let value=ui?version(state?.active.id):fs?(f?.mounted?kb(free):'—'):state?.firmware || '—';
  if(all && state) value=state.firmware+' / '+version(state.active.id);
  let fill=!online?0:fs?(free/f.total*100 || 0):100;
  const trial=state?.candidate.id;
  if(percent!=null) {
    label='Передача'; value=percent+'%'; fill=percent;
  } else if(waiting) {
    label=state.phase==='pending'?'Проверка':'Перезапуск';
    value=duration(Date.now()-waiting.start);
  } else if(trial) {
    label='Осталось'; value=duration(trialEnd-Date.now());
    fill=Math.min(100,Math.max(0,(trialEnd-Date.now())/1200));
    text('clock','До отмены изменений · '+value);
  }
  text('meter',label); text('value',value);
  el('dial').dataset.pair=String(all && label==='Комплект');
  el('dial').dataset.spin=String(!!waiting || preparing);
  el('arc').setAttribute('stroke-dasharray',fill+' 100');
  show('progress',percent!=null);
  if (percent!=null) el('progress').value=percent;
}
function clearFiles() {
  selection++; preparing=false; plan=bin=json=null;
  el('files').value=''; show('selection',false); text('summary','');
}
function choose(next) {
  if(busy || waiting || state?.candidate.id) return;
  if(mode!==next || finish) { clearFiles(); clearKey(); tell(''); finish=step=''; }
  mode=next;
  render();
}
for (const tab of tabs) tab.onclick=()=>{
  choose(tab.dataset.mode);
  history.replaceState(null,'','#'+modes[mode][0]);
};
addEventListener('hashchange',()=>choose(hashMode() || 'all'));
el('continueUi').onclick=()=>tabs.find(t=>t.dataset.mode==='ui').click();
el('clear').onclick=()=>{clearFiles();tell('');render();};
async function addFiles(list) {
  if(busy || !list.length) return;
  const files=Array.from(list);
  const binaries=files.filter(f=>/\.(bin|aura)$/i.test(f.name));
  const metas=files.filter(f=>/\.json$/i.test(f.name));
  const fs=mode==='filesystem';
  if(files.length!==binaries.length+metas.length || binaries.length>1 || metas.length>(fs?1:0) ||
     (metas.length && binaries.some(f=>/\.aura$/i.test(f.name)))) {
    clearFiles(); tell('Нужны файлы '+modes[mode][3]+'.','error'); render(); return;
  }
  const seq=++selection;
  plan=null; preparing=false; tell(''); text('summary','');
  bin=binaries[0] || bin;
  if (/\.aura$/i.test(bin?.name)) json=null; else json=metas[0] || json;
  text('chosen',[bin,json].filter(Boolean).map(f=>f.name+' · '+kb(f.size)).join('  /  '));
  show('selection',true); el('files').value='';
  if (!bin || fs && !json && !/\.aura$/i.test(bin.name)) { render(); return; }
  preparing=true; render(); text('summary','Проверяем файлы…');
  try {
    const next=await prepare(bin,json,mode);
    if(seq!==selection) return;
    plan=next;
    text('summary',next.summary);
    el('summary').className=next.warn?'warn':'';
  } catch(error) {
    if(seq===selection) { text('summary',''); tell(error.message,'error'); }
  } finally { if(seq===selection) { preparing=false; render(); } }
}
el('files').onchange=e=>addFiles(e.target.files);
el('drop').ondragover=e=>{e.preventDefault();el('drop').classList.add('over');};
el('drop').ondragleave=()=>el('drop').classList.remove('over');
el('drop').ondrop=e=>{
  e.preventDefault(); el('drop').classList.remove('over');
  if(!el('files').disabled) addFiles(e.dataTransfer.files);
};
function render() {
  const ui=mode==='ui', fs=mode==='filesystem';
  const trial=state?.candidate.id, active=state?.active.id;
  const blocked=!online || busy || !state?.canUpdate || state?.relayLocked || !!waiting;
  const releases=state?.available ?? [];
  const single=releases.length===1 ? releases[0] : null;
  const restore=releases.length>0;
  const lockedFs=fs && (!!active || restore);
  const unusable=ui && state && !state.filesystem.mounted;
  const uploading=!trial && !lockedFs && !unusable && !waiting && !finish && !step;
  const access=!waiting && !finish && (uploading || trial && !validKey() || fs && restore);
  const cfg=modes[mode];
  for(const tab of tabs) {
    tab.setAttribute('aria-pressed',String(tab.dataset.mode===mode));
    tab.disabled=busy || !!trial || !!waiting;
  }
  text('heading',finish || (waiting?'Установка обновления':trial?'Проверьте новый интерфейс':
    lockedFs?(restore?'Возврат к сохранённой версии':'Восстановление интерфейса'):cfg[1]));
  text('description',finish || waiting?'':trial?'Если не подтвердить выбор, сохранится прежняя версия.':
    lockedFs ? active?(restore?'Настройки и расписание сохранятся.':'Интерфейс работает. Других сохранённых версий нет.'):
      'Сначала попробуйте открыть сохранённую версию.':
    fs && state?.filesystem.mounted?'Сначала попробуйте вкладку «Интерфейс». Полная запись удалит обе копии.':
    unusable?'Хранилище недоступно. Откройте «Восстановление».':cfg[2]);
  show('finish',finish); show('continueUi',finish && mode==='firmware' && active);
  show('steps',step && !trial && !finish); text('steps',step);
  show('upload',uploading); show('access',access); show('next',uploading);
  show('trial',trial);
  const box=el(trial?'trialResult':'normalResult');
  if(el('result').parentNode!==box) box.append(el('result'));
  show('restore',!waiting && !finish && !trial && (fs || ui) && restore);
  show('restoreSummary',!single);
  if(single || fs && lockedFs) el('restore').open=true;
  show('releases',releases.length>1);
  text('select',single ? (active?'Вернуться к версии ':'Восстановить версию ')+version(single.id) : 'Переключить интерфейс');
  text('pick',fs && bin && !json && !/\.aura$/i.test(bin.name)?'Добавить файл .json':
    fs && json && !bin?'Добавить файл .bin':ui?'Выбрать пакет':fs?'Выбрать файлы':mode==='all'?'Выбрать комплект':'Выбрать прошивку');
  text('formats',cfg[3]);
  el('files').accept=fs?'.aura,.bin,.json':mode==='all'?'.aura':'.bin';
  el('files').multiple=fs;
  el('files').disabled=busy || !online;
  el('clear').disabled=el('eye').disabled=busy;
  for(const field of digits) field.disabled=busy;
  text('next',busy?'Подождите…':cfg[4]);
  el('next').disabled=blocked || preparing || !plan || plan.skip;
  el('commit').disabled=blocked || !trial || checked!==trial;
  el('discard').disabled=blocked || !trial;
  text('discard',active?'Оставить прежний':'Отменить');
  el('preview').disabled=!online || busy;
  el('select').disabled=blocked || !el('releases').value;
  text('hint',!access || trial || lockedFs?'':ui?(restore?'При загрузке заменится резервная копия интерфейса.':'До подтверждения действует прежняя версия.'):
    'При записи прошивки или хранилища реле выключится. Не отключайте питание.');
  text('link',online?'На связи':state?'Нет связи':'Подключение…');
  el('link').classList.toggle('online', online);
  meter(progress);
  if (!state) return;
  const f=state.filesystem;
  text('chip',board(state.profile));
  text('verLabel',ui?'Прошивка':'Интерфейс'); text('version',ui?state.firmware:version(active));
  text('diskLabel',fs?'Прошивка':'Хранилище');
  text('disk',fs?state.firmware:f.mounted?'Свободно '+kb(f.total-f.used):'Недоступно');
  text('relay',state.relayLocked?'Да':'Нет');
  text('info','Плата  '+state.profile+'\nСборка  '+state.running.build+'\nРаздел  0x'+state.running.address.toString(16)+
    '\nСостояние  '+state.running.state+'\nЭтап  '+state.phase+' / '+state.stage+'\nСброс  '+state.resetReason+
    '\nИнтерфейс  '+(active || '—')+' '+(state.active.directory || '/')+'\nОшибка  '+(state.error || '—'));
  if(trial) text('trialText',version(active)+' → '+version(trial)+' · Снимок состояния');
  show('home',active && !waiting);
  show('report',finish);
  if(finish) text('report','Прошивка '+state.firmware+' · Web UI '+version(active)+' · '+(online?'На связи':'Нет связи')+
    (state.relayLocked?' · Реле заблокировано':' · Блокировки реле нет'));
  el('finish').querySelector('a').hidden=!active;
}
const errors = {
  unauthorized:'Проверьте ключ доступа. Он указан в журнале устройства.',
  'forbidden origin':'Откройте страницу по локальному адресу термостата.',
  ota_busy_or_pending:'Устройство занято. Дождитесь окончания проверки.',
  ota_low_heap:'Недостаточно памяти. Закройте другие вкладки термостата и повторите.',
  ui_no_space:'В хранилище мало места для этого пакета.',
  ui_release_exists:'Эта версия уже есть на устройстве. Выберите её в разделе восстановления.',
  ui_stream_open:'Закройте другие вкладки термостата и повторите.',
  ui_manifest:'Этот пакет не подходит для платы или версии прошивки.',
  ui_trial_missing:'Время проверки истекло. Загрузите пакет заново.',
  ui_trial_expired:'Проверка завершилась без подтверждения. Сохранена прежняя версия.',
  ui_selection_unknown_reboot:'Не удалось проверить выбор. Перезапустите устройство и проверьте активную версию.',
  upload_sha256:'Контрольная сумма не совпала. Проверьте файлы обновления.',
  ui_hash:'Пакет повреждён. Получите его заново.',
  firmware_header:'Файл прошивки повреждён или предназначен для другой платы.',
  littlefs_header:'Образ хранилища не подходит для этой платы.',
  ota_size_or_ui_api:'Размер или версия прошивки несовместимы с устройством.'
};
async function read(path,timeout=4500) {
  const controller = new AbortController();
  const timer = setTimeout(()=>controller.abort(),timeout);
  try {
    const headers=path==='/api/ota/access'?{'X-Auth-Token':key()}:{};
    const response = await fetch(path,{headers,cache:'no-store',redirect:'error',signal:controller.signal});
    if (response.status===401) throw Error(errors.unauthorized);
    if (!response.ok) throw Error('HTTP '+response.status);
    return await response.json();
  } finally { clearTimeout(timer); }
}
function status(message, error=false) {
  text('status',message);
  el('status').classList.toggle('error',error);
}
function resetTrial() {
  clearTimeout(checkTimer); checked=previewId='';
  if (!el('frame').hidden) el('frame').src='about:blank';
  show('frame',false); show('preview',false);
}
function completed(title,message) {
  finish=title; step=''; waiting=null;
  clearKey(); clearFiles(); resetTrial(); tell(message,'ok');
}
function interrupted(message) {
  waiting=null; step=finish=''; clearKey(); clearFiles(); tell(message,'error');
}
function tick() {
  if(waiting && Date.now()-waiting.start>=240000) {
    timedOut=true;
    interrupted('За 4 минуты не удалось подтвердить результат. Проверьте питание, Wi-Fi и версию в диагностике перед повторной записью.');
    status('Время ожидания истекло. Продолжаем проверять связь.',true);
    render();
  }
  if(state?.candidate.id && Date.now()>=trialEnd) {
    el('commit').disabled=true;
    if(!online) clearKey();
  }
  meter(progress);
}
async function refresh() {
  if(busy || reading) return;
  reading=true;
  try {
    const next=await read('/api/ota/status');
    if(busy) return;
    if(state?.candidate.id!==next.candidate.id) resetTrial();
    state=next; online=true; timedOut=false;
    const {candidate,phase,stage,active,available,filesystem,running}=state;
    if(candidate.id) {
      if(mode!=='ui') clearFiles();
      mode='ui'; finish=step='';
      if(lastTrial!==candidate.id) trialEnd=Date.now()+120000;
      if(Number.isFinite(state.trialMs)) trialEnd=Date.now()+state.trialMs;
      if(!previewId) preview();
    } else if(lastTrial && !finish) {
      clearKey(); step='';
      if(active.id===lastTrial) completed('Интерфейс обновлён','Новая версия активна.');
      else tell(active.id?'Проверка завершилась без подтверждения. Сохранена прежняя версия.':'Проверка завершилась без подтверждения. Загрузите пакет заново.','error');
    } else if(first && !hashMode() && !active.id) mode=available.length || !filesystem.mounted?'filesystem':'ui';
    lastTrial=candidate.id;
    const old=el('releases').value;
    if(JSON.stringify(available)!==el('releases').dataset.list) {
      el('releases').replaceChildren(...available.map(r=>new Option(version(r.id)+' · '+(r.directory?'сохранённая версия':'исходная версия'),r.id)));
      if(available.some(r=>r.id===old)) el('releases').value=old;
      el('releases').dataset.list=JSON.stringify(available);
    }
    const rolled=state.rollback==='rolled_back' && phase==='normal';
    if(waiting && stage==='idle' && phase!=='pending') {
      if(rolled && !waiting.fs) interrupted('Устройство вернулось к прежней прошивке. Интерфейс не изменён.');
      else if(state.canUpdate && !state.relayLocked && (waiting.fs || running.state==='valid')) {
        const job=waiting;
        waiting=null;
        if(job.fs) {
          if(active.id) completed('Хранилище восстановлено','Интерфейс снова доступен. Проверьте настройки и расписание.');
          else interrupted('Интерфейс не найден. Проверьте образ хранилища.');
        } else if(job.build!==running.build) interrupted('Запущена другая сборка. Проверьте диагностику. Интерфейс не изменён.');
        else if(job.pkg) {
          if(active.id!==job.active || !filesystem.mounted || state.profile!==job.headers['X-OTA-Profile'])
            interrupted('Прошивка подтверждена. Состояние устройства изменилось. Проверьте интерфейс вручную.');
          else {
            busy=true;
            try {
              await inspectUi(job.pkg);
              await sendUi(job.pkg,true);
            } catch(error) { interrupted('Прошивка подтверждена. '+error.message); }
            finally { busy=false; progress=null; }
          }
        } else completed('Прошивка обновлена','Прошивка подтверждена. Термостат готов к работе.');
      }
    }
    if(phase==='pending') status('Термостат проверяет прошивку. Это займёт до трёх минут.');
    else if(waiting || stage==='written') status('Запись завершена. Ждём перезапуска термостата…');
    else if(stage==='receiving') status('Идёт запись обновления. Не отключайте питание.');
    else if(!state.canUpdate && !candidate.id) status(errors[state.error] || 'Обновление недоступно. Проверьте диагностику устройства.',true);
    else if(rolled) status('Последняя прошивка не прошла проверку. Термостат вернулся к прежней версии.',true);
    else if(!active.id) status('Основной интерфейс недоступен. Открыта встроенная страница восстановления.',true);
    else status('');
    if(first && state.error==='ui_trial_expired' && !candidate.id) tell(errors[state.error],'error');
    if(first && stage==='failed') tell(errors[state.error] || 'Предыдущая запись прервана. Проверьте диагностику.','error');
    first=false;
  } catch {
    if(busy) return;
    online=false;
    status(waiting?'Термостат перезапускается. Ждём восстановления связи…':
      timedOut?'Время ожидания истекло. Проверьте питание и Wi-Fi.':
      'Нет ответа от термостата. Проверьте Wi-Fi. Подключение повторится автоматически.',!waiting);
  } finally { reading=false; render(); }
}
function post(path,file,headers={}) {
  return new Promise((resolve,reject)=>{
    const req = new XMLHttpRequest();
    req.open('POST',path);
    req.timeout = file ? 240000 : 15000;
    req.setRequestHeader('X-Auth-Token',key());
    if (file) req.setRequestHeader('Content-Type','application/octet-stream');
    for (const [k,v] of Object.entries(headers)) req.setRequestHeader(k,v);
    req.upload.onprogress = e=>{
      if (!file || !e.lengthComputable) return;
      progress=Math.floor(e.loaded*100/e.total);
      meter(progress);
      tell(progress===100?'Файл передан. Устройство проверяет запись…':'Передано '+progress+'%. Не отключайте питание.');
    };
    req.onerror = req.ontimeout = req.onabort = ()=>reject(Error('Связь прервалась. Проверьте состояние устройства перед повторной записью.'));
    req.onload = ()=>{
      let answer;
      try { answer=JSON.parse(req.responseText); } catch {}
      const code=answer?.error || answer?.result;
      if (req.status>=200 && req.status<300 && answer?.ok) resolve(answer.result);
      else reject(Error(errors[code] || 'Операция не выполнена. Код ошибки — '+(code || req.status)));
    };
    req.send(file || null);
  });
}
const hex = bytes => Array.from(bytes, n=>n.toString(16).padStart(2,'0')).join('');
// FIPS 180-4 SHA-256 for local HTTP, where browsers disable crypto.subtle.
// OTA images are bounded by otaMax, so their bit length fits in 32 bits.
function sha256Local(bytes) {
  const constants = [
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
  ];
  const hash = new Uint32Array([0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
    0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19]);
  const padded = new Uint8Array(Math.ceil((bytes.length+9)/64)*64);
  padded.set(bytes);
  padded[bytes.length] = 128;
  const view = new DataView(padded.buffer);
  view.setUint32(padded.length-4, bytes.length*8);
  const words = new Uint32Array(64);
  const rotate = (word, bits) => (word>>>bits) | (word<<(32-bits));
  for (let offset=0;offset<padded.length;offset+=64) {
    for (let i=0;i<16;i++) words[i]=view.getUint32(offset+i*4);
    for (let i=16;i<64;i++) {
      const x=words[i-15], y=words[i-2];
      const s0=rotate(x,7)^rotate(x,18)^(x>>>3);
      const s1=rotate(y,17)^rotate(y,19)^(y>>>10);
      words[i]=words[i-16]+s0+words[i-7]+s1;
    }
    let [a,b,c,d,e,f,g,h]=hash;
    for (let i=0;i<64;i++) {
      const choose=(e&f)^(~e&g);
      const majority=(a&b)^(a&c)^(b&c);
      const t1=(h+(rotate(e,6)^rotate(e,11)^rotate(e,25))+choose+constants[i]+words[i])>>>0;
      const t2=((rotate(a,2)^rotate(a,13)^rotate(a,22))+majority)>>>0;
      h=g; g=f; f=e; e=(d+t1)>>>0;
      d=c; c=b; b=a; a=(t1+t2)>>>0;
    }
    [a,b,c,d,e,f,g,h].forEach((word,i)=>{hash[i]+=word;});
  }
  return Array.from(hash,word=>word.toString(16).padStart(8,'0')).join('');
}
async function sha256(bytes) {
  return crypto.subtle ? hex(new Uint8Array(await crypto.subtle.digest('SHA-256',bytes))) : sha256Local(bytes);
}
async function prepareFirmware(file) {
  const bytes=new Uint8Array(await file.arrayBuffer());
  const header=new DataView(bytes.buffer);
  // Match FirmwareDescriptor and otaImageHeaderMatches() in port/ota_runtime.cpp.
  const chip=({'esp32dev':0,'esp32-c3-devkitm-1':5})[state.profile];
  if (bytes.length<328+32 || bytes[0]!==0xe9 || bytes[23]!==1 ||
      header.getUint16(12,true)!==chip || header.getUint32(32,true)!==0xabcd5432 ||
      hex(bytes.subarray(288,296))!=='54484f5441303100') throw Error(errors.firmware_header);
  const profile=new Uint8Array(24);
  profile.set(new TextEncoder().encode(state.profile));
  const layout=header.getUint16(320,true);
  const apiMin=header.getUint16(322,true), apiMax=header.getUint16(324,true);
  if (hex(bytes.subarray(296,320))!==hex(profile) || layout!==state.layout ||
      header.getUint16(326,true)!==0 || !apiMin || apiMax<apiMin ||
      (state.active.id && (apiMin>state.api || apiMax<state.api))) throw Error(errors.firmware_header);
  // esptool appends the image digest. Verify it before sending any bytes.
  if (await sha256(bytes.subarray(0,-32))!==hex(bytes.subarray(-32))) throw Error(errors.upload_sha256);
  return {
    'X-OTA-Profile':state.profile,'X-OTA-Layout':layout,'X-OTA-Size':bytes.length,
    'X-OTA-SHA256':await sha256(bytes),'X-OTA-API-Min':apiMin,'X-OTA-API-Max':apiMax
  };
}
function older(target,current) {
  const a=target.split('.').map(Number), b=current.split('.').map(Number);
  for(let i=0;i<3;i++) if(a[i]!==b[i]) return a[i]<b[i];
  return false;
}
const decode=bytes=>new TextDecoder().decode(bytes).split('\0')[0];
async function unpack(file,kind) {
  const head=new Uint8Array(await file.slice(0,12).arrayBuffer());
  if(decode(head.slice(0,8))!=='AURAOTA1' || head.length!==12) throw Error('Выберите файл '+kind+'.aura.');
  const size=new DataView(head.buffer).getUint32(8,true);
  let pos=12+size, m;
  try { if(size<=4096) m=JSON.parse(await file.slice(12,pos).text()); } catch {}
  if(m?.type!==kind || m.profile!==state.profile || m.layout!==state.layout)
    throw Error('Нужен комплект '+kind+'.aura для '+board(state.profile)+'.');
  const files=[];
  for(const name of kind==='update'?['firmware','thermostat-ui']:['littlefs']) {
    const item=m[name];
    if(!Number.isInteger(item?.size) || item.size<1 || pos+item.size>file.size) throw Error(errors.upload_sha256);
    const part=file.slice(pos,pos+item.size);
    if(await sha256(new Uint8Array(await part.arrayBuffer()))!==item.sha256) throw Error(errors.upload_sha256);
    files.push(part); pos+=item.size;
  }
  if(pos!==file.size) throw Error(errors.upload_sha256);
  return files;
}
async function inspectUi(file) {
  const bytes=new Uint8Array(await file.arrayBuffer()), h=new DataView(bytes.buffer);
  if(bytes.length<476 || bytes.length>327680 || decode(bytes.slice(0,4))!=='THUI' ||
     bytes[4]!==1 || bytes[5]!==({'esp32dev':1,'esp32-c3-devkitm-1':2})[state.profile] ||
     bytes[6]!==11 || bytes[7] || h.getUint16(8,true)>state.api || h.getUint16(10,true)<state.api)
    throw Error(errors.ui_manifest);
  const id=decode(bytes.slice(12,36));
  if(!/^\d+\.\d+\.\d+-[a-f0-9]{10}$/.test(id)) throw Error(errors.ui_manifest);
  let pos=476;
  for(let i=0;i<11;i++) {
    const offset=36+40*i, size=h.getUint32(offset+4,true);
    if(h.getUint32(offset,true)!==i || size>(144<<10) || size<(i<9?18:1) || pos+size>bytes.length ||
       (i<9 && hex(bytes.slice(pos,pos+3))!=='1f8b08') ||
       await sha256(bytes.subarray(pos,pos+size))!==hex(bytes.subarray(offset+8,offset+40))) throw Error(errors.ui_hash);
    pos+=size;
  }
  if(pos!==bytes.length) throw Error(errors.ui_hash);
  return id;
}
async function prepare(file,meta,task) {
  const fs=task==='filesystem', all=task==='all', ui=task==='ui';
  if(!file.size || file.size>(all?state.otaMax+332000:fs?921612:ui?327680:state.otaMax))
    throw Error('Размер файла не подходит. Выберите '+modes[task][3]+'.');
  const info={active:state.active.id, running:state.running.build, summary:'',warn:false};
  if(fs) {
    let image=file;
    if(/\.aura$/i.test(file.name)) [image]=await unpack(file,'recovery');
    if(image.size!==917504) throw Error(errors.littlefs_header);
    const digest=await sha256(new Uint8Array(await image.arrayBuffer()));
    if(image===file) {
      let m;
      try { if(meta && meta.size<=4096) m=JSON.parse(await meta.text()); } catch {}
      if(m?.format!==1 || m.type!==task || m.profile!==state.profile || m.layout!==state.layout || m.size!==image.size)
        throw Error('Выберите .bin и .json одной сборки для '+board(state.profile)+'.');
      if(digest!==m.sha256) throw Error(errors.upload_sha256);
    }
    info.image=image;
    info.headers={'X-OTA-Profile':state.profile,'X-OTA-Layout':state.layout,'X-OTA-Size':image.size,'X-OTA-SHA256':digest};
    info.summary='✓ Образ для '+board(state.profile)+' проверен';
    return info;
  }
  const [fw,pkg]=all?await unpack(file,'update'):ui?[null,file]:[file,null];
  const lines=['✓ Файлы проверены · '+board(state.profile)];
  if(fw) {
    if(fw.size<200000 || fw.size>state.otaMax) throw Error(errors.firmware_header);
    info.headers=await prepareFirmware(fw);
    const head=new Uint8Array(await fw.slice(0,348).arrayBuffer());
    const target=decode(head.slice(328,332))==='THV1'?decode(head.slice(332,348)):'';
    info.build=hex(head.slice(176,184));
    const known=/^\d+\.\d+\.\d+$/.test(target);
    if(info.build!==state.running.build) info.image=fw;
    lines.push('Прошивка '+state.firmware+' → '+(known?target:'версия неизвестна')+(info.image?'':' · уже установлена'));
    if(info.image && (!known || older(target,state.firmware))) {
      info.warn=true;
      lines.push(known?'Внимание! Понижение версии прошивки.':'Версию нельзя проверить. Возможен откат на старую прошивку.');
    }
  }
  if(pkg) {
    if(!state.filesystem.mounted) throw Error('Сначала восстановите хранилище.');
    info.release=await inspectUi(pkg);
    const target=version(info.release);
    if(info.release!==info.active) info.pkg=pkg;
    lines.push('Web UI '+version(info.active)+' → '+target+(info.pkg?'':' · уже установлен'));
    if(info.pkg && state.available.some(r=>r.id===info.release))
      throw Error('Версия '+target+' уже сохранена. Выберите её на вкладке «Восстановление».');
    if(info.pkg && info.active && older(target,version(info.active))) {
      info.warn=true; lines.push('Внимание! Понижение версии интерфейса.');
    }
    const backup=state.available.find(r=>r.directory);
    if(info.pkg && backup) lines.push('Заменится резервная версия '+version(backup.id)+'.');
  }
  info.skip=!info.image && !info.pkg;
  info.summary=lines.join('\n');
  return info;
}
function confirmAction(title,message,caption) {
  text('questionTitle',title);text('warning',message);text('accept',caption);
  const dialog=el('question');
  if (!dialog.showModal) return Promise.resolve(confirm(title+'\n'+message));
  return new Promise(resolve=>{
    dialog.returnValue='';
    dialog.onclose=()=>resolve(dialog.returnValue==='accept');
    el('accept').onclick=()=>dialog.close('accept');
    el('cancel').onclick=()=>dialog.close();
    dialog.showModal();
  });
}
function action(id,fn) {
  el(id).onclick=async()=>{
    if (busy || !online || !state.canUpdate || waiting) return;
    if (!validKey()) {
      tell('Введите 16 знаков ключа доступа. Дефис можно оставить.','error');
      (digits.find(field=>!field.value) || digits[0]).focus(); return;
    }
    busy=true; render();
    try {
      if(id==='next') {
        tell('Проверяем ключ доступа…');
        if(!(await read('/api/ota/access')).ok) throw Error(errors.unauthorized);
        tell('');
      }
      await fn();
    } catch(error) {
      step='';
      if(state?.candidate.id || error.message===errors.unauthorized) clearKey();
      tell(error.name==='AbortError' || error instanceof TypeError ?
        'Нет связи с термостатом. Проверьте Wi-Fi и повторите попытку.' : error.message,'error');
    }
    finally { progress=null; busy=false; render(); await refresh(); }
  };
}
async function sendUi(pkg,confirmed=false) {
  step=(confirmed?'✓ Прошивка подтверждена':'✓ Файлы проверены')+'\nПередаём веб-интерфейс…';
  clearFiles(); mode='ui'; progress=0; reveal(false); render();
  await post('/api/ota/ui',pkg);
  step='';
  tell('Открываем новый интерфейс…');
}
action('next',async()=>{
  const job=plan;
  if(!job || job.skip) return;
  const fs=mode==='filesystem';
  const warning=(fs?'Обе копии интерфейса будут удалены. ':'')+
    (job.image?'Реле временно выключится. Термостат перезапустится. Не отключайте питание. ':'')+
    (job.pkg?'После загрузки проверьте интерфейс. ':'')+
    'Оставьте страницу открытой.';
  if(!await confirmAction(modes[mode][4]+'?',bin.name+' · '+kb(bin.size)+'\n'+job.summary+'\n\n'+warning,fs?'Стереть и восстановить':job.warn?'Установить с риском отката':'Начать запись')) return;
  const now=await read('/api/ota/status');
  if(now.active.id!==job.active || now.running.build!==job.running || now.candidate.id || !now.canUpdate || now.relayLocked)
    throw Error('Состояние термостата изменилось. Выберите файл заново.');
  if(!job.image) return sendUi(job.pkg);
  step='✓ Файлы проверены\nЗаписываем '+(fs?'хранилище':'прошивку')+'…';
  progress=0; render(); tell('Начинаем передачу…');
  await post(fs?'/api/ota/recovery-fs?erase=1':'/api/ota/firmware'+(job.active?'':'?recovery=1'),job.image,job.headers);
  clearFiles();
  waiting={start:Date.now(),fs,build:job.build,pkg:job.pkg,active:job.active,headers:job.headers};
  if(!job.pkg) clearKey(); else reveal(false);
  step='✓ Запись завершена\nПерезапуск и проверка'+(job.pkg?'\nЗатем обновим веб-интерфейс':'');
  tell(''); status('Запись завершена. Ждём перезапуска термостата…');
});
function preview() {
  resetTrial();
  previewId=state.candidate.id;
  show('frame',true);
  el('frame').src='/index.html?trial='+encodeURIComponent(previewId);
  tell('Проверяем загрузку и связь с термостатом…');
  checkTimer=setTimeout(()=>{
    show('preview',true);tell('Нет ответа от новой версии. Повторите проверку.','error');
  },25000);
  render();
}
el('preview').onclick=preview;
addEventListener('message',async event=>{
  if (event.origin!=='null' || el('frame').hidden || event.source!==el('frame').contentWindow ||
      !state?.candidate.id || event.data?.ui!==state.candidate.id) return;
  if (event.data.step==='status') {
    let snapshot;
    try { snapshot=await read('/api/status',6000); } catch {}
    event.source.postMessage({ui:event.data.ui,step:'status',status:snapshot},'*');
  } else if (event.data.step==='checked') {
    clearTimeout(checkTimer);
    checked=event.data.ok===true?event.data.ui:'';
    show('preview',!checked);
    tell(checked?'Проверка пройдена. Убедитесь, что всё отображается правильно.':'Проверка не пройдена. Текущая версия сохранена.',checked?'ok':'error');
    render();
    el('trial').scrollIntoView({block:'nearest'});
  }
});
action('commit',async()=>{
  if(!checked || checked!==state.candidate.id || Date.now()>=trialEnd) throw Error(errors.ui_trial_expired);
  await post('/api/ota/ui/commit?release='+encodeURIComponent(checked),null,{'X-UI-Checked':checked});
  completed('Интерфейс обновлён','Новая версия активна.');
});
action('discard',async()=>{
  await post('/api/ota/ui/cancel?release='+encodeURIComponent(state.candidate.id));
  lastTrial=''; resetTrial(); clearKey(); step='';
  tell(state.active.id?'Сохранена прежняя версия.':'Проверка отменена.');
});
action('select',async()=>{
  const release=el('releases').value;
  if(!release || !await confirmAction('Сменить интерфейс?',version(release)+' станет основной версией. Настройки сохранятся.','Переключить')) return;
  await post('/api/ota/ui/select?release='+encodeURIComponent(release));
  completed('Версия переключена','Интерфейс переключён на '+version(release)+'.');
});
render();
refresh();
setInterval(refresh,4000);
setInterval(tick,500);
</script></body></html>)RECOVERY";

} // namespace th::web
