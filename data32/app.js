'use strict';

const UI_VERSION = '6.5.2';
const uiRelease = globalThis.document?.documentElement?.dataset.uiRelease;
const uiTrial = Boolean(uiRelease && new URLSearchParams(location.search).get('trial') === uiRelease);
const $ = id => document.getElementById(id);
const fmt = (number, digits = 2) => Number.isFinite(number)
  ? number.toLocaleString('ru-RU', { minimumFractionDigits: digits, maximumFractionDigits: digits }) : '—';
const deg = (number, digits = 2) => Number.isFinite(number) ? fmt(number, digits) + ' °C' : '—';
const escapeHTML = value => String(value ?? '—').replace(/[&<>"']/g, char =>
  ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' })[char]);
const row = (label, value) =>
  `<div class="line5"><span>${escapeHTML(label)}</span><strong>${escapeHTML(value)}</strong></div>`;
const title = (section, name, description) =>
  `<h1>${name}</h1><p class="lead5">${description}</p>`;
const stat = (label, value, extra = '') =>
  `<div class="bigstat5"><span>${label}</span><div class="value5 ${extra}">${value}</div></div>`;
const saveButton = (text = 'Сохранить') =>
  `<div class="actions5"><button type="submit" class="btn5 primary">${text}</button></div>`;
const binary = value => value === true ? 'Да' : value === false ? 'Нет' : '—';
const unit = (value, suffix) => Number.isFinite(value) ? value + ' ' + suffix : '—';
const at = (epoch, offset) => Number.isFinite(epoch) && epoch > 0 && Number.isFinite(offset)
  ? new Date((epoch + offset * 60) * 1000).toISOString().slice(0, 19).replace('T', ' ') : '—';
const scheduleState = value =>
  ({ off: 'Выключено', active: 'Активно', 'no-time': 'Нет времени', 'unverified-time': 'Время не подтверждено' })[value] || '—';
const duration = (seconds, alwaysHours = false) => Number.isFinite(seconds)
  ? (alwaysHours || seconds >= 3600 ? Math.floor(seconds / 3600) + ' ч ' : '') +
    Math.floor(seconds % 3600 / 60) + ' мин ' + Math.floor(seconds % 60) + ' с' : '—';
const phaseTime = seconds => Number.isFinite(seconds) ?
  [Math.floor(seconds / 3600), Math.floor(seconds % 3600 / 60), seconds % 60]
    .map(value => String(value).padStart(2, '0')).join(':') : '—';
// Kept in the existing app bundle so the instrument needs no extra request.
const FocusDial = (() => {
  const MIN_SPAN = 1, SPAN_PADDING = .5, SPAN_FACTOR = 1.15;
  const EXPAND_TAU_MS = 100, CONTRACT_TAU_MS = 320, STABLE_TAU_MS = 115, EPSILON = .002;
  const ORIGIN = 220, TRACK_RADIUS = 171, MANUAL_RADIUS = 204;
  const SWEEP = 270, TOP = 270, START = TOP - SWEEP / 2;
  const TICK_INTERVALS = 108;
  const fields = ['center', 'span', 'delta', 'manualDelta'];
  const formatScale = new Intl.NumberFormat('ru-RU', {
    minimumFractionDigits: 2, maximumFractionDigits: 2, roundingMode: 'halfEven',
  });

  function target(temperature, center, manual, valid) {
    if (valid !== true || !Number.isFinite(temperature) || !Number.isFinite(center)) return;
    const delta = temperature - center;
    const span = Math.max(MIN_SPAN, SPAN_PADDING + SPAN_FACTOR * Math.abs(delta));
    if (!Number.isFinite(center - span) || !Number.isFinite(center + span) || center - span >= center + span) return;
    const manualDelta = Number.isFinite(manual) ? manual - center : undefined;
    return { center, span, delta, manualDelta: Number.isFinite(manualDelta) ? manualDelta : undefined };
  }

  function equal(a, b, epsilon = 0) {
    return fields.every(key => a[key] === b[key] || Math.abs(a[key] - b[key]) <= epsilon);
  }

  function advance(current, next, dt) {
    const spanChange = next.span - current.span;
    const tau = spanChange > 0 ? EXPAND_TAU_MS : spanChange < 0 ? CONTRACT_TAU_MS : STABLE_TAU_MS;
    const alpha = -Math.expm1(-dt / tau);
    // Shared weights keep |delta| inside span throughout the transition.
    const mix = (from, to) => from === to || from === undefined || to === undefined ? to : (1 - alpha) * from + alpha * to;
    const visual = {
      center: mix(current.center, next.center), span: mix(current.span, next.span),
      delta: mix(current.delta, next.delta), manualDelta: mix(current.manualDelta, next.manualDelta),
    };
    return equal(visual, next, EPSILON) || (dt > 0 && equal(visual, current)) ? next : visual;
  }

  function point(angle, radius) {
    const radians = angle * Math.PI / 180;
    return [ORIGIN + radius * Math.cos(radians), ORIGIN + radius * Math.sin(radians)];
  }

  function geometry({ center, span, delta, manualDelta }) {
    const normalized = Math.max(-1, Math.min(1, delta / span));
    const manualOutside = Math.abs(manualDelta) > span ? Math.sign(manualDelta) : 0;
    return {
      min: center - span, max: center + span,
      progress: (1 + normalized) / 2,
      temperature: point(TOP + normalized * SWEEP / 2, TRACK_RADIUS),
      manual: Math.abs(manualDelta) > EPSILON && !manualOutside
        ? point(TOP + manualDelta / span * SWEEP / 2, MANUAL_RADIUS) : undefined,
      manualOutside,
    };
  }

  function mount(root, motion) {
    const scale = root.querySelector('#focus-scale');
    const temperature = scale.querySelector('#focus-temperature');
    const manual = scale.querySelector('#focus-manual');
    const outside = scale.querySelector('#focus-manual-outside');
    const min = scale.querySelector('#focus-min'), max = scale.querySelector('#focus-max');
    const arc = root.querySelector('#focus-fill');
    const ring = arc.querySelector('#ring'), glow = arc.querySelector('#glowring');
    const xy = point => point.map(value => value.toFixed(3)).join(' ');
    const ticks = [];
    for (let i = 0; i <= TICK_INTERVALS; i++) {
      if (i === TICK_INTERVALS / 2) continue; // The active-setpoint mark is already in the SVG.
      const angle = START + SWEEP * i / TICK_INTERVALS;
      ticks.push(`M${xy(point(angle, TRACK_RADIUS + 11))}L${xy(point(angle, TRACK_RADIUS + (i % 9 ? 17 : 24)))}`);
    }
    scale.querySelector('#focus-ticks').setAttribute('d', ticks.join(' '));
    let current, goal, raf, lastTime;

    function setAttr(node, name, value) {
      if (node.getAttribute(name) !== value) node.setAttribute(name, value);
    }

    function paintArc(progress, origin = 0) {
      // Only illuminate the distance from the active target in normal operation.
      const size = Math.abs(progress - origin);
      arc.toggleAttribute('hidden', !(size > 0));
      if (!(size > 0)) return;
      for (const stroke of [ring, glow]) {
        setAttr(stroke, 'stroke-dasharray', size + ' 1');
        setAttr(stroke, 'stroke-dashoffset', String(-Math.min(origin, progress)));
      }
    }

    function paint() {
      const drawing = geometry(current);
      const boundary = value => formatScale.format(Math.abs(value) < .005 ? 0 : value) + '°';
      setContent(min, boundary(drawing.min));
      setContent(max, boundary(drawing.max));
      paintArc(drawing.progress, .5);
      setAttr($('beam'), 'transform', `rotate(${(drawing.progress - .5) * SWEEP} 220 220)`);
      setAttr(temperature, 'transform', `translate(${xy(drawing.temperature)})`);
      manual.toggleAttribute('hidden', !drawing.manual);
      if (drawing.manual) setAttr(manual, 'transform', `translate(${xy(drawing.manual)})`);
      outside.toggleAttribute('hidden', !drawing.manualOutside);
      if (drawing.manualOutside) setContent(outside, drawing.manualOutside < 0 ? 'Ручная ниже шкалы' : 'Ручная выше шкалы');
    }

    function stop() {
      if (raf !== undefined) cancelAnimationFrame(raf);
      raf = undefined;
    }

    function reset() {
      stop();
      current = goal = undefined;
    }

    function tick(time) {
      raf = undefined;
      if (document.hidden || !root.isConnected) return reset();
      // Limit the visual step after a main-thread stall.
      current = advance(current, goal, Math.min(64, Math.max(0, time - lastTime)));
      lastTime = time;
      paint();
      if (current !== goal) raf = requestAnimationFrame(tick);
    }

    function update(mode, next, isDraft, phaseProgress) {
      if (document.hidden) return reset();
      setAttr(root, 'data-mode', mode === 'normal' && !next ? 'boot' : mode);
      scale.toggleAttribute('hidden', !next);
      if (!next) {
        reset();
        paintArc(phaseProgress);
        return;
      }
      manual.classList.toggle('draft', isDraft);
      if (!goal || !equal(goal, next)) goal = next;
      if (!current || motion.matches) {
        stop();
        if (current === goal) return;
        current = goal;
        paint();
      } else if (current !== goal && raf === undefined) {
        lastTime = performance.now();
        raf = requestAnimationFrame(tick);
      }
    }

    return { update, reset };
  }

  return { target, advance, geometry, mount };
})();

const pages = {
  home: ['Главная', 'M3 11 12 3l9 8v10h-6v-7H9v7H3z', ['/api/settings']],
  climate: ['Климат', 'M10 15V5a2 2 0 014 0v10a4 4 0 11-4 0z M12 11v7', ['/api/settings'], climateView],
  schedule: ['Расписание', 'M4 5h16v15H4zM8 3v4m8-4v4M4 10h16', ['/api/schedule'], scheduleView],
  graph: ['Графики', 'M3 3v18h18 M5 16l5-6 5 3 6-8', [], graphView],
  history: ['История', 'M4 9a8 8 0 112 9M4 9V4m0 5h5m3-2v5l4 2', ['/api/history', '/api/graph'], historyView],
  sensors: ['Датчики', esp8266UI ? 'M10 15V5a2 2 0 014 0v10a4 4 0 11-4 0z M12 11v7'
    : 'M12 12h.01M8 16a6 6 0 010-8m8 0a6 6 0 010 8M5 19a10 10 0 010-14m14 0a10 10 0 010 14',
    esp8266UI ? ['/api/sensors'] : ['/api/sensors', '/api/ble'], sensorsView],
  system: ['Система', 'M4 5h16v5H4zm0 9h16v5H4zm3-7h.01m0 9h.01',
    esp8266UI ? ['/api/settings'] : ['/api/mqtt', '/api/settings'], systemView],
  wifi: ['Настройка Wi-Fi', 'M2 8a16 16 0 0 1 20 0M5 12a11 11 0 0 1 14 0M8 16a6 6 0 0 1 8 0M12 20h.01', ['/api/wifi'], wifiPage],
  ota: ['Обновление по Wi-Fi', 'M12 16V3m-6 6 6-6 6 6M4 16v5h16v-5', [], otaPage],
};

let page = 'home', snapshot, frame, connection = 'offline', manualDraft;
let lastFrameTemperature;
let commandBusy = false, holdWrites = false, waitingRestart, notice = '';
let light = false, pageDirty = false, remoteChanged = false, pageGeneration = 0;
let lastPagePoll = -Infinity;
let homeBle = {}, homeBlePending = false;
let noticeTimer;

async function refreshHomeBle(previous) {
  if (esp8266UI) return;
  const { source } = liveStatus();
  if (previous && (previous.active !== source.active ||
      (previous.mac && source.mac && previous.mac !== source.mac))) homeBle = {};
  if (page !== 'home' || source.active !== 'ble' || transport.inOTA() || homeBlePending ||
      performance.now() < (homeBle.nextPoll ?? 0)) return;

  const poll = homeBle;
  homeBlePending = true;
  try {
    poll.data = await transport.get('/api/ble');
    poll.fetchedAt = performance.now();
    const device = activeBleDevice(poll.data, liveStatus().source);
    // The BLE list can lag behind a source change reported in telemetry.
    poll.nextPoll = poll.fetchedAt + (liveBleReading(device, 0) ? 30000 : 5000);
  } catch {
    // Keep the last reading until its normal expiry while retrying the HTTP poll.
    poll.nextPoll = performance.now() + 5000;
  } finally {
    homeBlePending = false;
    if (poll === homeBle) renderHome();
    else void refreshHomeBle();
  }
}
const resources = new Map();
const failures = new Map();
const draftPages = new Map();
const detailsStorageKey = 'aura.details.v1';
const maxSensorDetails = 128;
const detailsKeys = {
  climate: /^climateAdvanced$/,
  home: /^(?:regulationDetails|graphdetails)$/,
  wifi: /^(?:wifiDetails|wifiEdit|authDetails)$/,
  system: /^(?:deviceDetails|flashDetails|mqttDetails|mqttEdit|clockDetails|clockEdit|maintenanceDetails|authDetails)$/,
  sensors: /^(?:busDiagnostics|ble:(?:[0-9a-f]{2}:){5}[0-9a-f]{2}|ds18b20:28-(?!0{12}$)[0-9a-f]{12})$/,
};
const pageDetails = loadDetailsState();
const renderedDetails = new WeakMap();
const dialMotion = matchMedia('(prefers-reduced-motion: reduce)');
const focusDial = FocusDial.mount($('focus-dial'), dialMotion);

const transport = createTransport({
  readOnly: uiTrial,
  onStatus(status, hasLaterFrame) {
    const previousSource = liveStatus().source;
    if (snapshot && status.system?.uptimeSeconds < snapshot.system?.uptimeSeconds && !hasLaterFrame) onDeviceReset();
    if (waitingRestart !== undefined && status.system?.uptimeSeconds < waitingRestart) waitingRestart = undefined;
    snapshot = status;
    if (!hasLaterFrame) frame = lastFrameTemperature = undefined;
    if (page === 'system' && $('clockRows')) $('clockRows').innerHTML = clockRows(liveStatus().clock);
    if (page === 'system' && $('flashRows')) $('flashRows').innerHTML = flashRows(status.system || {});
    if (transport.resumeAfterOTA(status)) {
      otaFormat = undefined;
      otaAttempted = false;
      setNotice('Устройство доступно. Блокировка OTA снята по данным статуса.');
      holdWrites = false;
    }
    if (holdWrites && !waitingRestart && !transport.inOTA()) holdWrites = false;
    void refreshHomeBle(previousSource);
    renderHome();
    updateControls();
    updateLivePage();
    if (!transport.inOTA() && performance.now() - lastPagePoll >= 29000) void refreshPage({ quiet: true });
  },
  onFrame(value) {
    const previousSource = liveStatus().source;
    frame = value;
    void refreshHomeBle(previousSource);
    if (value.tv === true && Number.isFinite(value.t)) lastFrameTemperature = value.t;
    renderHome();
    updateControls();
    updateLivePage();
  },
  onConnection(kind) {
    connection = kind;
    renderHome();
    updateControls();
    updateLivePage();
  },
  onReset: onDeviceReset,
  onAuth() {
    renderHome();
    updateControls();
    updateAuth();
  },
});

function onDeviceReset() {
  snapshot = frame = lastFrameTemperature = undefined;
  focusDial.reset();
  waitingRestart = undefined;
  resources.clear();
  failures.clear();
  manualDraft = undefined;
  homeBle = {};
  $('graphDetail').replaceChildren();
  graphFetched = undefined;
  lastPagePoll = -Infinity;
}

function phaseSeconds(value) {
  if (typeof value !== 'string') return;
  const parts = /^(\d{2,}):([0-5]\d):([0-5]\d)$/.exec(value);
  if (!parts) return;
  const seconds = Number(parts[1]) * 3600 + Number(parts[2]) * 60 + Number(parts[3]);
  return Number.isSafeInteger(seconds) ? seconds : undefined;
}

function backupStatus(backup, telemetry) {
  if (!telemetry) return {
    ...backup, phaseDurationSeconds: phaseSeconds(backup.phaseDuration),
    phaseElapsedSeconds: phaseSeconds(backup.phaseElapsed), phaseRemainingSeconds: phaseSeconds(backup.phaseRemaining),
  };
  const f = telemetry;
  const lastTemperature = f.bv === 1
    ? lastFrameTemperature ?? (backup.lastTempValid === true ? backup.lastTemperature : undefined) : undefined;
  return {
    ...backup, phase: ({ H: 'HEATING', C: 'COOLING' })[f.ph],
    available: f.bA === undefined ? backup.available : f.bA === 1,
    ...(f.m === 'SENSOR BACKUP' ? {
      scheduleHeatingSeconds: f.bH ?? backup.scheduleHeatingSeconds,
      scheduleCoolingSeconds: f.bC ?? backup.scheduleCoolingSeconds,
    } : {
      estimatedHeatingSeconds: f.bH ?? backup.estimatedHeatingSeconds,
      estimatedCoolingSeconds: f.bC ?? backup.estimatedCoolingSeconds,
    }),
    phaseDurationSeconds: f.pd, phaseElapsedSeconds: f.pe, phaseRemainingSeconds: f.pr,
    suspended: f.bs, coldStart: f.bc === 1, lastTemperature, lastTempValid: Number.isFinite(lastTemperature),
    lastTempAgeSeconds: Number.isFinite(f.bl) ? f.bl * 60 : undefined,
  };
}

function liveStatus() {
  const base = snapshot || {};
  const backup = backupStatus(base.backup || {}, frame);
  if (!frame) return { ...base, backup, schedule: base.schedule || {}, source: base.source || {}, clock: base.clock || {}, system: base.system || {} };
  const f = frame;
  return {
    ...base,
    mode: f.m, temperature: f.t, temperatureValid: f.tv, filteredTemperature: f.tf,
    setpoint: f.sp, hysteresis: f.hy, k: f.k, relay: f.r, autoMode: f.am,
    relayForcedOff: f.fo, otaLocked: f.ol, stuckVerifying: f.sv === 1,
    lastReason: f.lr,
    relayLatchedNoData: base.relayLatchedNoData && !f.r && f.m === base.mode && f.lr === base.lastReason,
    currentCycle: duration(f.cs), currentCycleSeconds: f.cs,
    clock: { ...base.clock, valid: f.cv === 1, epochUtc: f.ce },
    schedule: {
      ...base.schedule, activeSetpoint: f.as, nextChange: f.nc, enabled: f.se === 1,
      state: ['off', 'active', 'no-time', 'unverified-time'][f.sc],
    },
    source: { ...base.source, preferred: f.sb === 1 ? 'ble' : f.sb === 0 ? 'ds18b20' : base.source?.preferred,
      active: f.sa === 1 ? 'ble' : f.tv ? 'ds18b20' : base.source?.active },
    backup,
    system: { ...base.system, freeHeap: f.hf, uptimeSeconds: f.bt },
  };
}

function fresh() {
  return connection === 'ws' || connection === 'poll' || (uiTrial && Boolean(snapshot));
}

function otaLocked() {
  return transport.inOTA() || liveStatus().otaLocked === true;
}

function writeAllowed() {
  return fresh() && !commandBusy && !holdWrites && !otaLocked() && transport.hasToken();
}

function canAdjust() {
  const s = liveStatus();
  return Boolean(snapshot) && writeAllowed() && s.mode === 'NORMAL' && s.temperatureValid === true &&
    !s.relayForcedOff && !s.relayLatchedNoData && !s.stuckVerifying;
}

function setContent(element, value) {
  if (element && element.textContent !== value) element.textContent = value;
}

function setText(id, value) {
  setContent($(id), value);
}

const lockIcon = `<svg class="lockicon" viewBox="0 0 64 64" fill="none" aria-hidden="true">
  <rect x="14" y="29" width="36" height="28" rx="6" stroke="currentColor" stroke-width="2.5"/>
  <path d="M21 29V19a11 11 0 0 1 22 0v10" stroke="currentColor" stroke-width="2.5"/>
  <circle cx="32" cy="42" r="2.5" fill="currentColor"/></svg>`;

function orbitState(s) {
  const connected = fresh();
  if (transport.inOTA() || (connected && s.otaLocked === true)) {
    return ['lock', 'Блокировка OTA', 'Обновление устройства', '231,125,140', '#ae4357'];
  }
  if (!connected) {
    return ['offline', snapshot || frame ? 'Нет связи' : 'Подключение', 'Температура', '151,160,172', '#5f6975'];
  }
  if (s.mode === 'FREEZE' && !s.relayForcedOff && !s.relayLatchedNoData) {
    return ['freeze', 'Антизаморозка · FREEZE', 'Антизаморозка', '145,228,223', '#076d71'];
  }
  if (s.mode === 'SAFE MODE' || s.relayForcedOff || s.relayLatchedNoData) {
    return ['lock', 'Защитный режим', 'Регулирование заблокировано', '231,125,140', '#ae4357'];
  }
  if (s.mode === 'BOOT') return ['boot', 'Инициализация', 'Ожидание измерений', '155,165,178', '#5f6975'];
  if (s.mode === 'SENSOR BACKUP') return ['backup', 'Резервное регулирование', 'Температура недоступна', '219,190,111', '#88681e'];
  if (s.stuckVerifying) return ['boot', 'Проверка датчика', 'Проверяется застывшее показание', '219,190,111', '#88681e'];
  if (s.mode !== 'NORMAL' || s.temperatureValid !== true || !Number.isFinite(s.temperature)) {
    return ['boot', 'Нет измерений', 'Температура недоступна', '219,190,111', '#88681e'];
  }
  if (s.autoMode === false) return ['normal', 'Регулирование отключено', 'Температура', '151,160,172', '#5f6975'];
  return s.relay
    ? ['normal', 'Нагрев активен', 'Температура', '255,173,114', '#b04c14']
    : ['normal', 'Ожидание нагрева', 'Температура', '137,201,245', '#166ba3'];
}

const orbitFavicon = $('orbit-favicon');
const orbitFaviconBoot = orbitFavicon?.getAttribute('href');
let orbitFaviconColor;

function updateOrbitFavicon(accent) {
  if (!orbitFaviconBoot || accent === orbitFaviconColor) return;
  orbitFavicon.href = orbitFaviconBoot.replace(/%23777f89/g, encodeURIComponent(accent));
  orbitFaviconColor = accent;
}

function backupPhase(backup) {
  const name = backup.phase === 'HEATING' ? 'Фаза нагрева' : backup.phase === 'COOLING' ? 'Фаза охлаждения' : '';
  const { phaseDurationSeconds: total, phaseElapsedSeconds: elapsed, phaseRemainingSeconds: remaining } = backup;
  const known = name && Number.isSafeInteger(total) && total > 0;
  const inPhase = value => known && Number.isSafeInteger(value) && value >= 0 && value <= total;
  const elapsedValid = inPhase(elapsed), remainingValid = inPhase(remaining);
  const consistent = !(elapsedValid && remainingValid) || elapsed + remaining === total;
  return {
    name, progress: elapsedValid && consistent ? elapsed / total : undefined,
    remaining: remainingValid && consistent ? remaining : undefined,
  };
}

function nextSetpoint(s, stamp) {
  const plan = required('/api/schedule');
  // WS carries the next timestamp, but not the next value. Only use a matching plan.
  if (!plan || failures.has('/api/schedule') || !Array.isArray(plan.points) ||
      plan.state !== 'active' || plan.nextChange !== s.schedule.nextChange ||
      plan.activeSetpoint !== s.schedule.activeSetpoint || s.schedule.nextChange <= s.clock.epochUtc) return;
  const point = plan.points.find(p => Number.isInteger(p.minute) && minutesLabel(p.minute) === stamp.slice(11, 16));
  if (Number.isInteger(point?.setpoint)) return point.setpoint / 100;
}

function activeBleDevice(ble, source) {
  const mac = ble?.active?.mac;
  return ble?.active?.kind === 'ble' && isMac(mac) && (!source.mac || source.mac === mac) &&
    Array.isArray(ble.devices) && ble.devices.find(d => d.act && d.mac === mac);
}

function liveBleReading(device, elapsed) {
  return device?.hasValue === true && device.state === 'live' &&
    elapsed < 45000 && Number.isFinite(device.ageS) && device.ageS >= 0 && device.ageS + elapsed / 1000 < 300;
}

function renderSource(s, valid, kind) {
  const wired = valid && (s.source.active === 'ds18b20' || !s.source.active);
  const device = !esp8266UI && valid && s.source.active === 'ble' && activeBleDevice(homeBle.data, s.source);
  const live = liveBleReading(device, performance.now() - homeBle.fetchedAt);
  const humidity = live && Number.isInteger(device.h) && device.h >= 0 && device.h <= 10000;
  const battery = live && Number.isInteger(device.b) && device.b >= 0 && device.b <= 100;
  $('environment').hidden = !humidity && !battery;
  $('humidityMetric').hidden = !humidity;
  $('batteryMetric').hidden = !battery;
  setText('humidity', humidity ? fmt(device.h / 100, 0) + ' %' : '');
  setText('battery', battery ? device.b + ' %' : '');
  setText('source', kind === 'freeze' ? 'ESP32-C3' : wired ? 'DS18B20' :
    valid && s.source.active === 'ble' ? device?.name || 'Датчик BLE' : fresh() ? 'Нет измерений' : 'Нет связи');
  setText('source-note', kind === 'freeze' ? 'Встроенный датчик' : wired ?
    (s.source.preferred === 'ble' ? 'Проводной источник · BLE недоступен' : 'Проводной источник') :
    valid && s.source.active === 'ble' ? (device?.name ? 'Датчик BLE' : 'Беспроводной источник') : 'Перейти к датчикам');
}

/* ESP32 only */
const winterKey = 'aura.winter';
let winterMode = 'auto';
try {
  const saved = localStorage.getItem(winterKey);
  if (saved === 'always' || saved === 'off') winterMode = saved;
} catch { /* Storage is optional. */ }

function bindWinterMode(anchor) {
  anchor.insertAdjacentHTML('afterend', `<label class="line5"><span>Праздничное оформление<small>Автоматически — с 15 декабря по 15 января</small></span>
    <select id="winterMode" class="field5"><option value="auto">Автоматически</option>
    <option value="always">Всегда</option><option value="off">Выключено</option></select></label>`);
  const select = $('winterMode');
  select.value = winterMode;
  select.onchange = () => {
    winterMode = select.value;
    try { localStorage.setItem(winterKey, winterMode); } catch { /* Keep the session choice. */ }
    renderHome();
  };
}

let homeSkyHeight, homeDialWidth, stopSparks;

function fitWinterSky() {
  // Keep the original fall speed over the longer viewport distance.
  if (!$('home5').hidden) {
    homeSkyHeight = document.querySelector('.orbit').clientHeight;
    homeDialWidth = $('focus-dial').getBoundingClientRect().width;
  }
  if (homeSkyHeight) $('winterSky')?.style.setProperty('--fall-scale', innerHeight / homeSkyHeight);
}

function startSparks(sky) {
  const canvas = document.createElement('canvas');
  const ctx = canvas.getContext('2d');
  if (!ctx || !window.ResizeObserver) return;
  sky.append(canvas);
  const dial = $('focus-dial');
  const sparks = [];
  const random = (min, max) => min + Math.random() * (max - min);
  let width, height, size, rise;
  let frame, last, nextBurst, nextRim;

  function resize() {
    const area = canvas.getBoundingClientRect();
    width = area.width;
    height = area.height;
    const scale = Math.min(devicePixelRatio, 2);
    canvas.width = Math.round(width * scale);
    canvas.height = Math.round(height * scale);
    ctx.scale(scale, scale);
    ctx.lineCap = 'round';
    const rim = dial.getBoundingClientRect();
    size = rim.width || homeDialWidth || Math.min(width, height, 420);
    // Keep launch speed constant across different flight distances.
    const band = Math.min(homeSkyHeight || height, size * 1.1);
    rise = band ? Math.max(1, height / band) : 1;
    sparks.length = 0;
    nextBurst = 0;
    nextRim = rim.width ? random(.1, .5) : Infinity;
    frame ??= requestAnimationFrame(draw);
  }

  function burst(atRim) {
    // The background stays fixed while the dial scrolls with the page.
    const rim = atRim && dial.getBoundingClientRect();
    if (atRim && (rim.bottom <= 0 || rim.bottom > height)) return;
    const side = Math.random() < .5 ? -1 : 1;
    const x = atRim ? rim.left + size * (.5 + side * random(.4, .47)) : random(0, width);
    const base = atRim ? rim.bottom : height;
    const flight = atRim ? 1 : rise;
    const lift = random(.64, 1.38);
    const count = atRim ? 2 : Math.floor(random(2, 4 + Math.min(width / 260, 5)));
    for (let i = 0; i < count; i++) {
      if (page !== 'home' && Math.random() < .325) continue;
      sparks.push({
        x: x + size * random(-.045, .045), y: base - size * random(0, .09),
        vx: side * size * random(.18, .78), vy: size * lift * random(.65, 1.35),
        age: 0, life: random(.65, 2.65) * flight, flight, phase: random(0, 6.28),
        thickness: 1 + Math.random() ** 3 * 1.5,
      });
    }
  }

  function draw(now) {
    const dt = Math.min(.05, (now - (last ?? now)) / 1000);
    last = now;
    ctx.clearRect(0, 0, width, height);
    nextBurst -= dt;
    nextRim -= dt;
    if (nextBurst <= 0) {
      burst(false);
      nextBurst = random(.08, .195);
    }
    if (nextRim <= 0) {
      burst(true);
      nextRim = random(.55, 1);
    }
    for (let i = sparks.length - 1; i >= 0; i--) {
      const p = sparks[i];
      p.age += dt;
      const t = p.age / p.life;
      if (t >= 1 || p.y < -8) {
        sparks.splice(i, 1);
        continue;
      }
      // Nearby embers ride the same eddy, then separate as launch speed decays.
      const wind = Math.sin(now * .003 + p.y * .032 + p.x * .015);
      const swirl = Math.sin(p.age * 11 + p.phase);
      p.vx += (size * (.15 * wind + .19 * swirl) - p.vx) * 5 * dt;
      p.vy += (size * (.29 + .19 * swirl - .25 * t) - p.vy) * 2 * dt / p.flight;
      p.x += p.vx * dt;
      p.y -= p.vy * dt;

      const flicker = .73 + .27 * Math.sin(p.phase + p.age * 19 + wind * 2);
      const intensity = Math.min(1, p.age * 18, (1 - t) * 2) * flicker;
      ctx.beginPath();
      ctx.moveTo(p.x, p.y);
      ctx.lineTo(p.x - p.vx * .009, p.y + p.vy * .009);
      ctx.globalAlpha = intensity * .22;
      ctx.lineWidth = p.thickness * 3;
      ctx.strokeStyle = '#ff6b20';
      ctx.stroke();
      ctx.globalAlpha = intensity;
      ctx.lineWidth = p.thickness;
      ctx.strokeStyle = light ? (t < .45 ? '#ee6512' : '#b4380c') :
        t < .2 ? '#ffe7a2' : t < .55 ? '#ffae4a' : '#ff5524';
      ctx.stroke();
    }
    frame = requestAnimationFrame(draw);
  }

  const observer = new ResizeObserver(resize);
  observer.observe(canvas);
  observer.observe(dial);
  return () => {
    cancelAnimationFrame(frame);
    observer.disconnect();
    canvas.remove();
  };
}

function mountWinter() {
  // Follow the wire from the left star to the right. Only the colour phase is random.
  const perSpan = 12, count = 3 * perSpan, tailY = [18, 42, 66, 90];
  const step = 160;
  const delay = i => (i - count - tailY.length) * step + 'ms';
  const bulb = (x, y, i) => `<use href="#bulb" x="${x}%" y="${y}"
    style="animation-delay:${delay(i)},-${Math.floor(Math.random() * 6000)}ms"/>`;
  const lights = Array.from({ length: count }, (_, i) => {
    const t = (i % perSpan + .5) / perSpan;
    return bulb((i + .5) * 100 / count, 1 + 24 * t * (1 - t), i);
  }).join('');
  const tail = (start, step) => `<path class="wire" d="M0 1q-3 25 0 52t0 58"/>
    ${tailY.map((y, i) => bulb(0, y, start + step * i)).join('')}
    <path class="star" style="animation-delay:${delay(start + step * tailY.length)}" d="M0 105 2 113 8 116 2 118 0 128-2 118-8 116-2 113Z"/>`;
  document.body.insertAdjacentHTML('beforeend', `<svg id="garland" aria-hidden="true" style="--chase:${20 * step}ms">
    <defs><g id="bulb"><path stroke="var(--lip)" stroke-width="3" d="M0 0v3"/>
      <ellipse cy="6" rx="2.6" ry="3.7" fill="currentColor" stroke="currentColor"/><circle cy="5" r="1" fill="white"/></g></defs>
    <svg width="100%" height="10" viewBox="0 0 300 10" preserveAspectRatio="none">
      <path class="wire" d="M0 1q50 12 100 0 50 12 100 0 50 12 100 0"/></svg>
    <g>${lights}</g><g>${tail(-1, -1)}</g><g style="transform:translateX(100%) scaleX(-1)">${tail(count, 1)}</g>
  </svg>`);
  $('focus-dial').querySelector('svg').insertAdjacentHTML('beforeend', `<g id="snowcap">
    <linearGradient id="frost" x2="0" y2="1"><stop stop-color="#fff"/><stop offset="1" stop-color="#b3d9f4"/></linearGradient>
    <path fill="url(#frost)" stroke="#93b9d6" stroke-width=".7" d="M103 39Q108 27 126 21Q137 8 157 8Q175 -6 201 -4Q224 -15 252 -3Q273 -5 297 12Q325 14 336 38Q321 29 310 28Q302 34 299 22Q284 15 272 16Q263 16 261 10Q242 4 231 4Q219 -2 203 5Q179 5 163 16Q150 15 143 21Q138 36 133 26Q124 27 103 39Z"/>
  </g>`);
  const flakes = Array.from({ length: 48 }, (_, i) =>
    `<i style="left:${i * 37 % 100}%;animation-duration:calc(${8 + i % 9}s * var(--fall-scale,1));animation-delay:calc(-${i * 13 % 19}s * var(--fall-scale,1))"></i>`);
  document.body.insertAdjacentHTML('afterbegin',
    `<div id="winterSky" aria-hidden="true"><div class="snow">${flakes.join('')}</div></div>`);
  window.addEventListener('resize', fitWinterSky);
  fitWinterSky();
}

function renderWinter(local, relay) {
  const day = local.slice(5, 10);
  const enabled = winterMode === 'always' || (winterMode === 'auto' && day && (day >= '12-15' || day <= '01-15'));
  const state = enabled && !document.hidden && typeof relay === 'boolean'
    ? (relay ? 'heating' : 'idle') : undefined;
  const body = document.body.dataset;
  if (state) {
    if (!$('garland')) mountWinter();
    if (state !== body.winter) body.winter = state;
  } else if (body.winter) delete body.winter;
  if (state === 'heating' && !dialMotion.matches) {
    stopSparks ??= startSparks($('winterSky'));
  } else if (stopSparks) {
    stopSparks();
    stopSparks = undefined;
  }
}
/* end ESP32 only */
function renderHome() {
  const s = liveStatus();
  const [kind, status, heading, rgb, lightAccent] = orbitState(s);
  const accent = light ? lightAccent : `rgb(${rgb})`;
  const valid = fresh() && s.temperatureValid === true && Number.isFinite(s.temperature);
  const scheduled = s.schedule.state === 'active';
  const normal = kind === 'normal' && valid;
  const manual = normal && ['off', 'no-time', 'unverified-time'].includes(s.schedule.state);
  if (!manual) manualDraft = undefined;
  document.body.style.setProperty('--rgb', rgb);
  document.body.style.setProperty('--accent', accent);
  updateOrbitFavicon(accent);
  const local = fresh() && s.clock.valid ? at(s.clock.epochUtc, s.clock.utcOffsetMin) : '';
  setText('clockHome', local.slice(11, 16) || '—');
  setText('provenance', (uiTrial ? 'Предпросмотр · снимок состояния' : connection === 'ws' ? 'Телеметрия · WebSocket' :
    connection === 'poll' ? 'Телеметрия · опрос HTTP' :
      transport.inOTA() ? 'Режим OTA · обычный опрос приостановлен' : 'Ожидание связи с термостатом') + ' · UI ' + UI_VERSION);
  $('otaLink').hidden = !otaLocked() || page === 'ota';
  const alarm = !normal || s.autoMode === false;
  /* ESP32 only */
  renderWinter(local, alarm ? undefined : s.relay);
  /* end ESP32 only */
  $('warning').hidden = !alarm;
  setText('status', status);
  setText('explanation', kind === 'freeze' ? 'Контроллер оценивает риск замерзания по датчику кристалла ESP32-C3.' :
    kind === 'backup' ? (s.backup.coldStart ? 'Холодный старт' : 'Управление по истории циклов') :
    kind === 'offline' ? 'Текущее состояние неизвестно.' :
    kind === 'lock' ? (otaLocked() ? 'Управление реле приостановлено.' : s.relayLatchedNoData ? 'Нет достоверных данных.' : 'Регулирование заблокировано.') : '');
  if (page !== 'home' || document.hidden) return;
  setText('readlabel', normal ? 'В комнате' : heading);
  $('dialState').hidden = !normal || typeof s.relay !== 'boolean';
  $('dialState').classList.toggle('idle', !s.relay);
  const reading = $('reading');
  reading.className = 'read';
  const chosen = manualDraft ?? s.setpoint;
  const scale = kind === 'normal' ? FocusDial.target(s.temperature, s.schedule.activeSetpoint, manual ? chosen : undefined, valid) : undefined;
  const backup = kind === 'backup' ? backupPhase(s.backup) : undefined;
  focusDial.update(kind, scale, manualDraft !== undefined && !equals(manualDraft, s.setpoint), backup?.progress);
  if (kind === 'backup') {
    reading.classList.add('clock');
    setText('reading', phaseTime(backup.remaining));
    setText('filtered', backup.name ? backup.name + (s.backup.suspended ? ' · приостановлена' :
      backup.remaining !== undefined ? ' · до конца' : '') : 'Нет данных о фазе');
    const lastValid = s.backup.lastTempValid === true && Number.isFinite(s.backup.lastTemperature);
    const age = s.backup.lastTempAgeSeconds;
    setText('active', lastValid ? deg(s.backup.lastTemperature) : '—');
    setText('active-label', lastValid ? 'Последняя достоверная' +
      (Number.isFinite(age) && age > 0 ? ' · ' + duration(age) + ' назад' : '') : 'Нет достоверного значения');
  } else if (kind === 'freeze') {
    reading.classList.add('freeze');
    setText('reading', 'FREEZE');
    setText('filtered', s.autoMode === false ? 'Приостановлено' : s.relay ? 'Импульс нагрева' : 'Пауза');
    setText('active', deg(s.system.chipTemp));
    setText('active-label', 'Кристалл');
  } else if (kind === 'lock') {
    reading.classList.add('symbol');
    if (!reading.firstElementChild?.classList.contains('lockicon')) reading.innerHTML = lockIcon;
    const protection = s.relayLatchedNoData ? 'Реле заблокировано из-за потери данных' :
      s.relayForcedOff ? 'Реле принудительно отключено' : '';
    setText('filtered', otaLocked() ? 'OTA · управление недоступно' :
      [s.mode === 'SAFE MODE' ? 'SAFE MODE' : '', protection].filter(Boolean).join(' · '));
    setText('active', valid ? deg(s.temperature) : '—');
    setText('active-label', valid ? 'Измеренная температура' : 'Нет достоверной температуры');
  } else if (kind === 'normal' && valid) {
    const value = fmt(s.temperature);
    reading.classList.toggle('long', value.length > 5);
    if (reading.firstChild?.textContent !== value || !reading.firstElementChild) {
      reading.innerHTML = value + '<span class="unit">°C</span>';
    }
    const deviation = s.temperature - s.schedule.activeSetpoint;
    const deviationText = Number.isFinite(deviation)
      ? (deviation > 0 ? '+' : deviation < 0 ? '−' : '') + fmt(Math.abs(deviation)) + ' °C' : '—';
    setText('filtered', deviation === 0 ? 'Точно по цели' : deviationText + ' от цели');
    setText('active', deg(s.schedule.activeSetpoint));
    setText('active-label', scheduled ? 'По расписанию' : manual ? 'Ручная цель' : 'Цель');
  } else {
    setText('reading', '—');
    setText('filtered', kind === 'offline' ? 'Актуальное состояние неизвестно' : 'Ожидание данных');
    setText('active', '—');
    setText('active-label', 'Активная уставка');
  }
  const limits = resources.get('/api/settings')?.limits;
  const disabled = !manual || !limits || !Number.isFinite(chosen) || !canAdjust();
  $('manualPanel').hidden = !manual;
  $('manualConfirm').hidden = manualDraft === undefined;
  $('minus').disabled = disabled || chosen <= limits.setpointMin;
  $('plus').disabled = disabled || chosen >= limits.setpointMax;
  $('apply').disabled = disabled || manualDraft === undefined || equals(chosen, s.setpoint);
  $('cancelManual').disabled = commandBusy;
  setText('manual', manual ? deg(chosen) : '—');
  setText('hint', notice || (manual && !transport.hasToken() ? 'Только чтение · ключ доступа в разделе «Система»' :
    manual && disabled ? 'Изменение цели сейчас недоступно.' : ''));
  renderSource(s, valid, kind);
  const next = normal && scheduled && s.clock.valid ? at(s.schedule.nextChange, s.clock.utcOffsetMin) : '—';
  const point = next !== '—' ? nextSetpoint(s, next) : undefined;
  $('scheduleRow').hidden = !normal || s.schedule.state === 'off';
  setText('nextLabel', next !== '—' ? 'Следующая цель' : 'Расписание');
  setText('schedule', !fresh() ? 'Неизвестно' : next !== '—' ? next.slice(11, 16) : scheduleState(s.schedule.state));
  setText('schedule-note', Number.isFinite(point) ? ' → ' + deg(point) : '');
  setText('relay', !fresh() || typeof s.relay !== 'boolean' ? 'Неизвестно' : s.relay ? 'Включено' : 'Выключено');
  setText('relay-note', fresh() ? phaseTime(s.currentCycleSeconds) : '—');
  const rows = [
    ['Режим', s.mode], ['После фильтра', valid ? deg(s.filteredTemperature) : '—'], ['Гистерезис', deg(s.hysteresis)],
    ['Коэффициент k', fmt(s.k)], ['Текущий цикл', fresh() ? phaseTime(s.currentCycleSeconds) : '—'],
    ['Проверка датчика', binary(s.stuckVerifying)],
    ['Блокировка при потере данных', binary(s.relayLatchedNoData)], ['Блокировка OTA', binary(s.otaLocked)],
    ['Wi-Fi', s.wifi?.connected ? unit(s.wifi.rssi, 'dBm') : 'Нет подключения'],
  ];
  if (!esp8266UI && Number.isFinite(s.system?.chipTemp)) {
    rows.push(['Температура процессора', deg(s.system.chipTemp)]);
  }
  const html = rows.map(([label, value]) =>
    `<div class="detailrow"><span>${label}</span><b>${escapeHTML(fresh() ? value : '—')}</b></div>`).join('');
  if ($('details').dataset.rendered !== html) {
    $('details').innerHTML = html;
    $('details').dataset.rendered = html;
  }
}

function updateControls() {
  if (page === 'system') updateMaintenanceDetails();
  $('page5').querySelectorAll('fieldset[data-write]').forEach(fieldset => {
    const changingWifi = page === 'wifi' && (wifiConnecting || resources.get('/api/wifi')?.testing);
    fieldset.disabled = fieldset.dataset.write === 'climate' ? !canAdjust() : changingWifi || !writeAllowed();
  });
  $('page5').querySelectorAll('[data-maintenance]').forEach(button => {
    button.disabled = !transport.hasToken() || commandBusy ||
      (button.dataset.maintenance === 'release' ? !otaLocked() : !writeAllowed());
  });
  updateSystemControls();
  const cancel = $('discardDraft');
  if (cancel) cancel.hidden = !pageDirty || commandBusy;
  const note = $('pageLink');
  if (note) note.textContent = transport.inOTA() ? '' : !fresh() ? 'Нет свежего статуса · сохранение недоступно.' :
    remoteChanged && pageDirty ? 'Устройство изменило данные. Проверьте изменения перед сохранением.' : '';
}

function setNotice(message, transient = false) {
  clearTimeout(noticeTimer);
  if (transient) noticeTimer = setTimeout(() => setNotice(''), 5000);
  notice = message;
  setText('pageNotice', message);
  renderHome();
}

function errorText(error) {
  return error.uncertain ? 'Результат неизвестен. ' + error.message + ' Команда не повторена.' : error.message;
}

function equals(actual, expected) {
  return typeof expected === 'number' ? Number.isFinite(actual) && Math.abs(actual - expected) < .006 : actual === expected;
}

function readbackMatches(path, payload, value) {
  if (path === '/api/schedule') {
    if (payload.enabled !== value.enabled || value.points?.length !== payload.minutes.length) return false;
    return value.points.every((p, i) => p.minute === payload.minutes[i] && equals(p.setpoint / 100, payload.setpoints[i]));
  }
  if (path === '/api/ble/source') {
    return value.preferred?.kind === payload.source &&
      (payload.source !== 'ble' || value.preferred.mac?.toLowerCase() === payload.mac.toLowerCase());
  }
  if (path === '/api/ble/name') {
    return value.devices?.some(item => item.mac.toLowerCase() === payload.mac.toLowerCase() && item.name === payload.name);
  }
  return Object.entries(payload).every(([field, expected]) => {
    if (field === 'password') return value.hasPassword === Boolean(expected);
    return equals(value[field === 'hostname' ? 'mdns' : field], expected);
  });
}

async function save(path, payload, options = {}) {
  if (!(options.climate ? canAdjust() : writeAllowed())) return false;
  if (!Object.keys(payload).length) {
    if (options.form) cleanForm(options.form);
    setNotice('Нет изменений.');
    return true;
  }
  const origin = page;
  const network = path === '/api/settings' && ['ssid', 'hostname', 'password', 'staChannel'].some(field => field in payload);
  commandBusy = true;
  setNotice('Отправка команды…');
  updateControls();
  let verified = false;
  try {
    const result = await transport.put(path, payload, {
      confirmed: true,
      matches: value => readbackMatches(path, payload, value),
      onAccepted: () => setNotice('Принято · сверяем состояние устройства…'),
    });
    if (result.snapshot) resources.set(result.target, result.snapshot);
    verified = result.verified;
    if (page === origin && verified) {
      if (options.form) cleanForm(options.form);
      if (!pageDirty) renderPage(true);
    }
    const detail = Object.hasOwn(payload, 'password') && payload.password ? ' · проверено наличие пароля' : '';
    const sourceSelection = path === '/api/ble/source';
    const sourceFailed = sourceSelection && !verified && result.snapshot?.selectionFailed;
    setNotice(sourceFailed ? 'Не удалось сохранить выбранный источник. Текущий источник сохранён.' :
      verified && sourceSelection && result.snapshot?.selectionFailed === false ? 'Выбор источника сохранён.' :
      verified ? 'Принято · значения сверены' + detail + '. Сохранение во flash подтверждается отдельно.' :
      'Принято · устройство пока не вернуло ожидаемые значения. Проверьте состояние перед новой командой.', verified);
    if (network && !verified) holdWrites = true;
  } catch (error) {
    if (error.uncertain) holdWrites = true;
    setNotice(errorText(error));
  } finally {
    commandBusy = false;
    if (options.manual) {
      manualDraft = undefined;
      renderHome();
    }
    updateControls();
    if (network && holdWrites) {
      transport.stop();
      transport.start();
    } else {
      void transport.sync();
    }
  }
  return verified;
}

function required(route) {
  return resources.get(route);
}

function loadMessage(route) {
  const error = failures.get(route);
  return `<p class="empty5">${escapeHTML(error || 'Запрашиваем данные…')}</p>` +
    (error ? '<button type="button" class="btn5" data-retry-read>Перечитать</button>' : '');
}

async function refreshPage({ quiet = false, force = false } = {}) {
  if (transport.inOTA()) return;
  const expected = pageGeneration;
  const routes = page === 'graph' ? [graphRoute()] : [...pages[page][2]];
  if (page === 'graph' && graphRange === 'long') routes.push('/api/graph');
  if (page === 'home') {
    if (!snapshot || liveStatus().schedule.state === 'active') routes.push('/api/schedule');
  }
  lastPagePoll = performance.now();
  if (page === 'home') homeGraphOpen = $('graphdetails').open;
  const requested = page === 'home' && homeGraphOpen ? [...routes, '/api/graph'] : routes;
  let changed = false, graphChanged = false;
  for (const route of requested) {
    if (expected !== pageGeneration || transport.inOTA()) return;
    const summaryOnly = route === '/api/graph' && (page === 'history' || page === 'graph' && graphRange === 'long');
    if ((quiet || summaryOnly) && !force && route.startsWith('/api/graph') && !failures.has(route) &&
        Date.now() - (graphFetched?.[route] || 0) < 60000) continue;
    try {
      const next = await transport.get(route);
      if (expected !== pageGeneration || transport.inOTA()) return;
      const before = resources.get(route);
      const different = JSON.stringify(before) !== JSON.stringify(next);
      if (different && pageDirty && configVersion(route, before) !== configVersion(route, next)) remoteChanged = true;
      resources.set(route, next);
      if (route.startsWith('/api/graph')) graphFetched = { ...graphFetched, [route]: Date.now() };
      if (route === '/api/graph') graphChanged = different || failures.has(route);
      changed ||= different || failures.has(route);
      failures.delete(route);
    } catch (error) {
      if (expected !== pageGeneration || transport.inOTA()) return;
      if (!resources.has(route) || !quiet || ['/api/ble', '/api/schedule'].includes(route) || route.startsWith('/api/graph') || route === '/api/history') {
        if (route === '/api/graph') graphChanged = true;
        failures.set(route, error.message);
        changed = true;
      }
    }
  }
  renderHome();
  if (page === 'home' && $('graphdetails').open && (graphChanged || !quiet)) renderHomeGraph();
  if (changed || !quiet) renderPage(force && !pageDirty);
  updateControls();
}

function configVersion(route, value) {
  if (!value) return '';
  const fields = {
    '/api/settings': ['setpoint', 'hysteresis', 'k', 'autoMode', 'utcOffsetMin'],
    '/api/schedule': ['enabled', 'points'], '/api/wifi': ['ssid', 'mdns', 'hasPassword'],
    '/api/mqtt': ['host', 'port', 'prefix', 'user', 'enabled', 'hasPassword'], '/api/ble': ['preferred'],
  };
  const names = fields[route];
  return names ? JSON.stringify(names.map(name => value[name]).concat(route === '/api/ble' ?
    (value.devices || []).map(d => [d.mac, d.name]) : [])) : '';
}

function updateLivePage() {
  const s = liveStatus();
  if (page === 'history') {
    setText('currentCycleLive', fresh() ? phaseTime(s.currentCycleSeconds) : '—');
    updateBackupCycle(s);
  }
  if (page === 'system') {
    const chip = $('chipTempLive');
    if (chip) {
      chip.parentElement.hidden = esp8266UI || !Number.isFinite(s.system.chipTemp);
      setText('chipTempLive', fresh() ? deg(s.system.chipTemp) : '—');
    }
    setText('uptimeLive', fresh() ? duration(s.system.uptimeSeconds, true) : '—');
    setText('clockLive', fresh() && s.clock.valid ? at(s.clock.epochUtc, s.clock.utcOffsetMin) : '—');
    setText('heapLive', fresh() ? fmt(s.system.freeHeap / 1024, 1) : '—');
  }
  if (page === 'climate' || page === 'schedule') setText('activeLive',
    fresh() && s.mode === 'NORMAL' && s.temperatureValid ? deg(s.schedule.activeSetpoint) : '—');
  if (page === 'sensors') updateWired(frame, fresh());
}

function cleanForm(form) {
  delete form.dataset.edited;
  form.querySelectorAll('input[autocomplete=new-password]').forEach(input => { input.value = ''; });
  pageDirty = Boolean($('page5').querySelector('form[data-edited]'));
  if (!pageDirty) remoteChanged = false;
}

function limitSensorDetails(states) {
  const sensorKeys = Array.from(states.keys()).filter(key => key !== 'busDiagnostics');
  for (const key of sensorKeys.slice(0, Math.max(0, sensorKeys.length - maxSensorDetails))) states.delete(key);
}

function loadDetailsState() {
  const states = new Map(Object.keys(detailsKeys).map(view => [view, new Map()]));
  try {
    const saved = JSON.parse(localStorage.getItem(detailsStorageKey));
    if (saved && typeof saved === 'object' && !Array.isArray(saved)) {
      for (const [view, entries] of states) {
        const values = saved[view];
        if (!values || typeof values !== 'object' || Array.isArray(values)) continue;
        for (const [key, open] of Object.entries(values)) {
          if (typeof open === 'boolean' && detailsKeys[view].test(key)) entries.set(key, open);
        }
      }
    }
    limitSensorDetails(states.get('sensors'));
  } catch { /* Storage is optional. */ }
  return states;
}

function saveDetailsState() {
  try {
    const entries = Array.from(pageDetails, ([view, states]) => [view, Object.fromEntries(states)]);
    localStorage.setItem(detailsStorageKey, JSON.stringify(Object.fromEntries(entries)));
  } catch { /* Keep the in-memory preferences when storage is unavailable. */ }
}

function getDetailsKey(view, item) {
  const key = item.dataset.detailsKey ?? item.id;
  if (detailsKeys[view]?.test(key)) return key;
}

function rememberDetailsState(item) {
  const state = renderedDetails.get(item);
  if (!state || item.open === state.open) return;
  if (state.forced) {
    item.open = state.open;
    return;
  }
  state.open = item.open;
  const states = pageDetails.get(state.view);
  if (states.get(state.key) === state.open) return;
  states.delete(state.key);
  states.set(state.key, state.open);
  if (state.view === 'sensors') limitSensorDetails(states);
  saveDetailsState();
}

function restoreDetailsState(view, root) {
  if (!pageDetails.has(view)) return;
  for (const item of root.querySelectorAll('details[id]')) {
    const key = getDetailsKey(view, item);
    if (!key) continue;
    const defaultOpen = renderedDetails.get(item)?.defaultOpen ?? item.open;
    const forced = key === 'maintenanceDetails' && otaLocked();
    const open = forced || (pageDetails.get(view).get(key) ?? defaultOpen);
    // toggle is queued even for programmatic changes. Track the applied state before changing the DOM.
    renderedDetails.set(item, { view, key, defaultOpen, forced, open });
    item.open = open;
  }
}

function updateMaintenanceDetails() {
  const item = $('maintenanceDetails');
  const state = renderedDetails.get(item);
  if (!state) return;
  const forced = otaLocked();
  if (state.forced === forced) return;
  if (!state.forced) rememberDetailsState(item);
  state.forced = forced;
  state.open = forced || (pageDetails.get('system').get(state.key) ?? state.defaultOpen);
  item.open = state.open;
}

function renderPage(force) {
  if (page === 'home') return;
  const root = $('page5');
  const active = document.activeElement;
  const focused = root.contains(active) && active !== root &&
    !active.matches('[data-range], [data-retry-read], #chartcursor5');
  if (!force && (pageDirty || focused || commandBusy)) return;
  // A redraw can remove the old nodes before their queued toggle events reach the listener.
  if (root.dataset.view === page && pageDetails.has(page)) {
    root.querySelectorAll('details[id]').forEach(rememberDetailsState);
  }
  root.dataset.view = page;
  const view = pages[page][3]();
  root.innerHTML = `<p id="pageLink" class="notice5" role="status"></p>${view.html}
    <button type="button" id="discardDraft" class="btn5" hidden>Отменить изменения</button>
    <p id="pageNotice" class="notice5" role="status"></p>`;
  restoreDetailsState(page, root);
  /* ESP32 only */
  if (page === 'system') bindWinterMode(root.querySelector('.system-pages'));
  /* end ESP32 only */
  view.bind?.();
  root.querySelectorAll('[data-retry-read]').forEach(button => button.onclick = () => void refreshPage({ force: true }));
  $('discardDraft').onclick = () => confirmAction('Отменить изменения', 'Несохранённые изменения на этой странице будут удалены.',
    'Отменить изменения', () => {
      pageDirty = remoteChanged = false;
      renderPage(true);
    });
  if (active?.dataset.range) root.querySelector('[aria-pressed=true]')?.focus();
  if (active?.id === 'chartcursor5') $('chartcursor5')?.focus({ preventScroll: true });
  setText('pageNotice', notice);
  updateControls();
  updateLivePage();
}

const navIcon = path => `<svg width="20" height="20" viewBox="0 0 24 24" fill="none" stroke="currentColor"
  stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="${path}"/></svg>`;
function nativeHost() {
  try {
    const bridge = window.ThermostatApp;
    return !!bridge && typeof bridge.openAppSettings === 'function';
  } catch { return false; }
}
function appSettingsItem(desktop = false) {
  if (!nativeHost()) return '';
  const sliders = 'M4 7h4m4 0h8M4 12h10m4 0h2M4 17h2m4 0h10M8 5h4v4H8zM14 10h4v4h-4zM6 15h4v4H6z';
  return `<button type="button" class="${desktop ? 'desktoponly5' : ''}" data-app-settings="1" title="Настройки приложения" aria-label="Настройки приложения">${navIcon(sliders)}<span>Настройки приложения</span></button>`;
}
const navigation = Object.entries(pages);
$('nav5').innerHTML = navigation.slice(0, 7).map(([key, [label, path]], i) =>
  `<button data-page5="${key}" ${i > 3 ? 'class="desktoponly5"' : ''}>${navIcon(path)}${label}</button>`).join('') +
  appSettingsItem(true) + `<button class="more5" id="morebtn5" aria-expanded="false" aria-controls="more5">${navIcon('M4 12h.01m8 0h.01m8 0h.01')}Ещё</button>`;
$('more5').innerHTML = navigation.slice(4).map(([key, [label, path]]) =>
  `<button type="button" data-page5="${key}">${navIcon(path)}<span>${label}</span></button>`).join('') + appSettingsItem();

function closeMore() {
  $('more5').hidden = true;
  $('morebtn5').setAttribute('aria-expanded', 'false');
}

function navigate(next, focus = true) {
  if (commandBusy) return;
  const root = $('page5');
  if (page !== 'home' && page !== next) {
    if (pageDetails.has(page)) root.querySelectorAll('details[id]').forEach(rememberDetailsState);
    if (pageDirty) draftPages.set(page, { nodes: Array.from(root.childNodes), remoteChanged });
    root.replaceChildren();
  }
  if (page !== next || !focus) {
    pageGeneration++;
    page = next;
    clearTimeout(noticeTimer);
    notice = '';
    const draft = draftPages.get(next);
    pageDirty = Boolean(draft);
    remoteChanged = Boolean(draft?.remoteChanged);
    if (draft) {
      root.dataset.view = next;
      root.replaceChildren(...draft.nodes);
      restoreDetailsState(next, root);
      draftPages.delete(next);
      setText('pageNotice', '');
    } else {
      renderPage(true);
    }
  }
  $('home5').hidden = page !== 'home';
  root.hidden = page === 'home';
  /* ESP32 only */
  if (page === 'home') fitWinterSky();
  /* end ESP32 only */
  if (page !== 'home') focusDial.reset();
  renderHome();
  closeMore();
  document.querySelectorAll('[data-page5]').forEach(button =>
    button.setAttribute('aria-current', button.dataset.page5 === page || (['wifi', 'ota'].includes(page) && button.matches('#nav5 [data-page5=system]')) ? 'page' : 'false'));
  updateControls();
  if (focus) $(page === 'home' ? 'home5' : 'page5').focus({ preventScroll: true });
  window.scrollTo(0, 0);
  void refreshHomeBle();
  void refreshPage();
}

$('page5').addEventListener('input', event => {
  const form = event.target.closest('form');
  if (form) {
    form.dataset.edited = 'true';
    pageDirty = true;
    updateControls();
  }
});
document.addEventListener('click', event => {
  const button = event.target.closest('button[data-page5]');
  if (button) {
    if (button.classList.contains('expand')) graphRange = 'short';
    navigate(button.dataset.page5);
  } else if (!event.target.closest('#more5, #morebtn5')) closeMore();
});
$('morebtn5').onclick = () => {
  if (!$('more5').hidden) return closeMore();
  $('more5').hidden = false;
  $('morebtn5').setAttribute('aria-expanded', 'true');
  $('more5').querySelector('button').focus();
};
document.addEventListener('click', event => {
  if (!event.target.closest('[data-app-settings]')) return;
  event.preventDefault();
  closeMore();
  try { window.ThermostatApp.openAppSettings(); } catch { /* The app may be closing. */ }
});
$('more5').onkeydown = event => {
  if (event.key !== 'Escape') return;
  closeMore();
  $('morebtn5').focus();
};
document.addEventListener('toggle', event => rememberDetailsState(event.target), true);
restoreDetailsState('home', $('home5'));
// The initial navigation already requests history for a restored open graph.
let homeGraphOpen = $('graphdetails').open;
$('graphdetails').ontoggle = () => {
  const open = $('graphdetails').open;
  if (open && !homeGraphOpen && page === 'home') void refreshPage();
  homeGraphOpen = open;
};
document.addEventListener('visibilitychange', () => {
  if (document.hidden) {
    focusDial.reset();
    /* ESP32 only */
    renderWinter('');
    /* end ESP32 only */
  } else {
    transport.refreshConnection();
    void refreshHomeBle();
    renderHome();
  }
});
dialMotion.addEventListener('change', renderHome);

function applyTheme() {
  document.body.classList.toggle('light', light);
  $('theme').innerHTML = navIcon(light ? 'M20 14A9 9 0 0 1 10 3a9 9 0 1 0 10 11Z' :
    'M17 12a5 5 0 1 1-10 0 5 5 0 1 1 10 0M12 1v3m0 16v3M1 12h3m16 0h3M4 4l2 2m12 12 2 2M4 20l2-2M18 6l2-2');
  $('theme').setAttribute('aria-pressed', String(light));
  renderHome();
}

try {
  light = localStorage.getItem('aura.theme') === 'light';
} catch { /* Storage is optional. */ }
$('theme').onclick = () => {
  light = !light;
  try { localStorage.setItem('aura.theme', light ? 'light' : 'dark'); } catch { /* Storage is optional. */ }
  applyTheme();
};

function adjust(step) {
  const settings = resources.get('/api/settings');
  if ($('manualPanel').hidden || !canAdjust() || !settings?.limits) return;
  const { setpointMin, setpointMax } = settings.limits;
  const current = liveStatus().setpoint;
  const next = Math.max(setpointMin, Math.min(setpointMax, Math.round(((manualDraft ?? current) + step) * 100) / 100));
  manualDraft = equals(next, current) ? undefined : next;
  setNotice('');
}

$('cancelManual').onclick = () => { manualDraft = undefined; setNotice(''); };
$('minus').onclick = () => adjust(-.1);
$('plus').onclick = () => adjust(.1);
$('apply').onclick = () => {
  if (!$('manualPanel').hidden && Number.isFinite(manualDraft)) void save('/api/settings', { setpoint: manualDraft }, { climate: true, manual: true });
};

applyTheme();
if (!uiTrial) transport.start();
navigate('home', false);

if (uiTrial) {
  const readTrialStatus = () => new Promise(resolve => {
    const receive = event => {
      if (event.source !== parent || event.origin !== location.origin ||
          event.data?.ui !== uiRelease || event.data.step !== 'status') return;
      clearTimeout(timer);
      removeEventListener('message', receive);
      resolve(event.data.status);
    };
    const timer = setTimeout(() => {
      removeEventListener('message', receive);
      resolve(undefined);
    }, 7500);
    addEventListener('message', receive);
    parent.postMessage({ ui: uiRelease, step: 'status' }, location.origin);
  });
  const checkTrial = async () => {
    if (parent === window) return;
    let ok = false;
    try {
      const stylesheet = document.querySelector('link[rel=stylesheet]');
      if (!stylesheet?.sheet || ![climateView, graphView, historyView, scheduleView, sensorsView, otaPage]
          .every(view => typeof view === 'function') || window.uiLoadFailed) throw Error('UI resources');
      const status = await readTrialStatus();
      if (!status?.system?.firmware || typeof status.relay !== 'boolean') throw Error('Device status');
      snapshot = status;
      renderHome();
      ok = true;
    } finally {
      parent.postMessage({ ui: uiRelease, step: 'checked', ok }, location.origin);
    }
  };
  addEventListener('load', () => { void checkTrial().catch(() => {}); }, { once: true });
}
