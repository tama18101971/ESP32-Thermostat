/**
 * main.cpp — ESP8266 Wi-Fi термостат.
 *
 * Портировано с Arduino Uno (Thermostat v2.b8) БЕЗ изменения математики
 * регулирования. См. README.md, раздел «Анализ оригинала».
 *
 * ===========================================================================
 *  ДВА НЕЗАВИСИМЫХ УРОВНЯ  [SPEC §21]
 * ===========================================================================
 *
 *   LEVEL 1 — THERMOSTAT CORE (не зависит от Wi-Fi)
 *       temperature -> Median3 -> Kalman -> GyverRelay -> реле
 *       cycle history, SENSOR_BACKUP, SAFE MODE, safety
 *       Вызывается ПЕРВЫМ в loop() и не блокируется ничем.
 *
 *   LEVEL 2 — USER INTERFACE (может полностью исчезнуть)
 *       Wi-Fi, HTTP, WebSocket, REST API, Web UI
 *       Вызывается ПОСЛЕ ядра; обращается к ядру только через Thermostat API.
 *
 *  Ни в setup(), ни в loop() нет бесконечных ожиданий и длительных delay().
 *  Даже если Wi-Fi не поднимется, LEVEL 1 продолжает управлять отоплением.
 */

#include <Arduino.h>

#include "config.h"
#include "log.h"

#include "safety/safety.h"
#include "storage/storage.h"
#include "settings/settings.h"
#include "history/history.h"
#include "temperature/temperature.h"
#include "thermostat/thermostat.h"
#include "thermostat/api.h"
#include "clock/clock.h"
#include "schedule/schedule.h"
#include "auth/auth.h"
#include "port/board.h"
#include "port/sys.h"
#include "port/http.h"   // otaPendingVerify()/otaMarkValid() [шаг 7 плана порта]
#include "port/ota_runtime.h"
#include "web/web.h"
#include "mqtt/mqtt.h"
#if TH_BLE_USE
#include "ble/ble_service.h"
#endif

// ---------------------------------------------------------------------------
//  Диагностика
// ---------------------------------------------------------------------------
static uint32_t s_heartbeatMs = 0;

static void printBanner() {
    Serial.println();
    Serial.println(F("================================================="));
    Serial.println(F("THERMOSTAT START"));
    Serial.print(F("Firmware: "));  Serial.println(TH_FIRMWARE_VERSION);
    Serial.print(F("Device: "));    Serial.println(TH_DEVICE_MODEL);
    Serial.println(F("================================================="));
}

// Поставщик времени для префикса лога. Слой лога нижний и не должен
// зависеть от clock, поэтому main регистрирует этот вызов сразу после
// tlog::begin(). До clock().begin() и при отсутствии часов valid=false —
// лог печатает uptime.
static bool logTimeSource(tlog::Stamp& out) {
    out.valid     = th::clock().timeValid();
    out.epochUtc  = th::clock().epochUtc();
    out.offsetMin = th::settings().utcOffsetMin();
    return out.valid;
}

// Этап петли, на котором она выполнялась на последнем проходе. Только для
// диагностики зависаний, см. [BUG-026] в heartbeat().
static const char* s_loopStage = "старт";

// Разрыв между проходами петли и этап, на котором петля стояла.
static uint32_t    s_loopLastMs    = 0;
static uint32_t    s_loopMaxGapMs  = 0;
static const char* s_loopGapStage  = "старт";
// Прошёл ли проход до конца.
//
// Без этого признака строка о разрыве неотличима в двух разных случаях, а
// ведут они к разным действиям:
//   * проход НЕ завершился — петля стояла на этапе s_loopGapStage, то есть
//     завис наш код;
//   * проход завершился (этап «yield») — наш код отработал и отдал управление
//     ядру ESP8266, а пауза произошла уже ВНУТРИ него: `yield()` на ESP8266
//     уходит в esp_suspend_within_cont(), а тот после возобновления дергает
//     run_scheduled_recurrent_functions() (ядро ESP8266,
//     core_esp8266_main.cpp), где сетевой стек и задачи WiFi.
//
// Без разделения оба случая выглядят одинаково — «завис веб-интерфейс» — и
// винить приходится не то место. Именно это стоило ложного вывода при
// разборе обрыва отдачи файла 05.10.2026.
static bool        s_loopPrevDone  = false;
// Текущий проход дошёл до конца. Ставится перед yield(), читается на
// следующем проходе вместе с этапом, на котором петля стояла.
static bool        s_loopDone      = false;

#if TH_RELIABLE_OTA
static th::ota::Trial s_trial;
static port::TrialTicket s_ticket{};
static bool s_knownTicket = false;
static bool s_trialWatchdog = false;
static bool s_layoutOk = false;
static uint32_t s_lastProbeMs = 0;
static bool s_finalProbe = false;
static uint32_t s_heapSampleMs = 0;
static uint32_t s_largestBlock = 0;
static uint32_t s_minHeap = UINT32_MAX;
static uint32_t s_bootExitMs = 0;
static uint32_t s_maxGap = 0;

static void beginOtaTrial() {
    const auto boot = port::otaBootState();
    s_trial.begin(boot, 0);
    th::web::otaSetBootStatus(s_trial.canUpdate() ? "normal" :
        boot == th::ota::BootState::Pending ? "pending" : "state_read_error", s_trial.canUpdate());
    if (boot == th::ota::BootState::Pending) {
        s_trialWatchdog = port::otaWatchdogStart();
        s_knownTicket = port::otaReadTrialTicket(s_ticket);
        s_layoutOk = port::otaLayoutMatches();
    }
    const auto running = port::otaRunningImage();
    const auto other = port::otaOtherImage();
    LOG_I("OTA", "running=%s @0x%x %s other=%s @0x%x %s reset=%s loopWdt=%u",
          running.build, (unsigned)running.address, running.state, other.build, (unsigned)other.address,
          other.state, port::sysResetReason(), (unsigned)s_trialWatchdog);
}

static void serviceOtaTrial(uint32_t now, uint32_t gap, bool previousPassCompleted) {
    using namespace th::ota;
    const auto heap = port::sysFreeHeap();
    if (heap < s_minHeap) s_minHeap = heap;
    if (gap > s_maxGap) s_maxGap = gap;
    if (!s_bootExitMs && th::thermostat().mode() != th::THERMOSTAT_MODE_BOOT) {
        s_bootExitMs = now;
        LOG_I("OTA", "BOOT exited at %u ms, min heap=%u, max loop gap=%u ms",
              (unsigned)s_bootExitMs, (unsigned)s_minHeap, (unsigned)s_maxGap);
    }
    th::web::otaReportHealth(s_minHeap, s_maxGap, s_bootExitMs);
    if (s_trial.phase() != Phase::Pending) return;

    if (s_trialWatchdog) port::otaWatchdogFeed();
    uint8_t digest[32];
    bool uiPresent = false;
    const bool uiChecked = th::web::otaUiIdentity(digest, uiPresent);
    const bool recovery = s_knownTicket && s_ticket.recoveryOnly;
    const char* reason = nullptr;
    if (!s_layoutOk) reason = "flash_layout";
    else if (!s_trialWatchdog) reason = "loop_watchdog_unavailable";
    else if (uiChecked && !uiPresent && !recovery) reason = "ui_missing";
    else if (uiChecked && uiPresent && s_knownTicket && !recovery &&
             memcmp(digest, s_ticket.uiDigest, sizeof(digest))) reason = "ui_identity_changed";

    // The largest-block query walks the heap under allocator locks. Sample it
    // periodically, and again at confirmation, instead of on every loop turn.
    if (!s_heapSampleMs || now - s_heapSampleMs >= 250 ||
        (s_finalProbe && port::otaHttpProbeFinished())) {
        s_largestBlock = port::sysMaxFreeBlock();
        s_heapSampleMs = now;
    }
    const TrialHealth health{
        s_bootExitMs && previousPassCompleted && th::storage().ready() &&
            !port::boardRelayWatchdogTripped(),
        port::otaHttpProbeHealthy(now), th::storage().writeFailed(), s_largestBlock, gap
    };
    const auto readiness = reason ? Readiness::Critical : health.readiness(heap, TH_HEAP_LOW_WARN);
    const auto action = s_trial.update(now, readiness);
    if (action == Action::None) {
        s_finalProbe = false;
        // Avoid competing with initial BLE/radio setup. No STA connection is required.
        if (heap >= TH_HEAP_LOW_WARN && s_largestBlock >= 8192 &&
            s_bootExitMs && now - s_bootExitMs >= 2000 && uiChecked && th::web::otaHttpStarted() &&
            (!s_lastProbeMs || now - s_lastProbeMs >= 8000) && port::otaStartHttpProbe(!uiPresent)) {
            s_lastProbeMs = now;
        }
        return;
    }
    if (action == Action::Confirm) {
        // A successful earlier HEAD is insufficient. Re-read all active files
        // off the regulator task and require a fresh response before marking valid.
        if (!uiChecked || !th::web::otaHttpStarted()) return;
        if (!s_finalProbe) {
            s_finalProbe = port::otaStartHttpProbe(!uiPresent, uiPresent ? th::web::otaVerifyRunningUi : nullptr);
            return;
        }
        if (!port::otaHttpProbeFinished() || !port::otaHttpProbeHealthy(millis())) return;
    }
    if (action == Action::Confirm && port::otaMarkValid()) {
        s_trial.confirmed();
        th::web::otaSetBootStatus("confirmed", true);
    } else {
        if (!reason) reason = action == Action::Confirm ? "confirm_failed" : "trial_deadline";
        LOG_E("OTA", "trial failed: %s; requesting rollback", reason);
        th::web::otaSetBootStatus(reason, false);
        port::otaRequestRollback();
        s_trial.diagnostic();
        LOG_E("OTA", "rollback did not restart the device; diagnostic mode");
    }
    if (s_trialWatchdog) port::otaWatchdogStop();
    s_trialWatchdog = false;
}
#endif

static void heartbeat(uint32_t nowMs) {
    if (TH_SERIAL_HEARTBEAT_MS == 0) return;
    if ((uint32_t)(nowMs - s_heartbeatMs) < TH_SERIAL_HEARTBEAT_MS) return;
    s_heartbeatMs = nowMs;

    const th::Thermostat& t = th::thermostat();
    LOG_I("CORE",
          "mode=%s relay=%s temp=%.2f filtered=%.2f fresh=%d cycle=%us heap=%u wifi=%s%s",
          th::thermostatModeName(t.mode()),
          t.relayState() ? "ON" : "OFF",
          (double)t.measured(), (double)t.filtered(),
          (int)t.measuredFresh(),
          (unsigned)t.currentCycleSeconds(),
          (unsigned)port::sysFreeHeap(),
          th::web::wifiConnected() ? "up" : "down",
          th::safety::locked() ? " LOCKED" : "");

    // [BUG-026] Диагностика зависаний петли.
    //
    // По журналу разборов: реле гасло по watchdog, но в логе не было НИЧЕГО,
    // что указывало бы на причину — только обрыв между двумя строками
    // heartbeat. watchdog по симптому неотличим от зависания, зависания
    // самого по симптому неотличимы друг от друга.
    //
    // Поэтому запоминаем САМЫЙ длинный разрыв между проходами петли и этап,
    // на котором петля стояла (этап прошлого прохода). Теперь любое
    // повторение опознаётся по одной строке, а не требует археологии.
    if (s_loopMaxGapMs >= TH_LOOP_GAP_REPORT_MS) {
        LOG_W("CORE",
              "loop stalled: longest gap %u ms while running \"%s\"%s"
              " (watchdog limit %u ms)",
              (unsigned)s_loopMaxGapMs, s_loopGapStage,
              s_loopPrevDone
                  ? ", pass finished: stall is inside the ESP8266 core"
                  : ", pass NOT finished",
              (unsigned)TH_SAFETY_LOOP_TIMEOUT_MS);
    }
    s_loopMaxGapMs = 0;   // сообщаем один раз на провал, дальше тишина

    // [A-M9] Порог свободной кучи. Значение задаёт СБОРКА (TH_HEAP_LOW_WARN в
    // build_flags) по фактическому замеру на конкретной плате, потому что
    // свободная куча у ESP8266 и ESP32 отличается на порядок.
    //
    // Обоснование и замеры — в include/config.h у этого макроса. Коротко:
    // на ESP8266 нормальный пол составляет 7568 Б с одним WebSocket-клиентом
    // и 3952 Б с двумя, поэтому порог обязан быть ниже 3952, иначе
    // «LOW HEAP» печатается постоянно и не означает проблему.
    if (port::sysFreeHeap() < TH_HEAP_LOW_WARN) {
        LOG_W("HEAP", "low heap: %u B free", (unsigned)port::sysFreeHeap());
    }
}

/**
 * Печать токена аутентификации  [BUG-003]
 *
 * Секрет генерируется из chip ID и НЕ хранится в прошивке, поэтому
 * единственный способ узнать его — этот лог. Пользователь подключает
 * устройство к USB и читает токен один раз при первом запуске, после
 * чего настраивает Web UI или интеграцию.
 */
static void printAuthToken() {
    if (!TH_AUTH_REQUIRED) {
        LOG_W("AUTH", "DISABLED by TH_AUTH_REQUIRED=0 - REST API is OPEN");
        return;
    }

    char tok[TH_AUTH_TOKEN_LEN];
    th::auth::token(tok, sizeof(tok));

    // Печатаем двумя блоками по 8 символов через дефис: длинный hex на глаз
    // не сверяется, а блоки можно прочитать вслух и сверить при вводе.
    // Дефис — только разделитель для читаемости, в заголовок уходит слитная
    // строка (см. auth::normalizeIncoming).
    char grouped[TH_AUTH_TOKEN_LEN + 1];
    const size_t n = strlen(tok);
    const size_t split = (n / 2);
    memcpy(grouped, tok, split);
    grouped[split] = '-';
    memcpy(grouped + split + 1, tok + split, n - split);
    grouped[n + 1] = '\0';

    Serial.println();
    Serial.println(F("================================================="));
    Serial.println(F("AUTH TOKEN (required for write operations)"));
    Serial.print  (F("  "));
    Serial.println(grouped);
    Serial.println(F("  Send as HTTP header:  X-Auth-Token: <token>"));
    Serial.println(F("  GET requests stay open; PUT/POST need the token."));
    Serial.println(F("================================================="));
    Serial.println();
}

// ---------------------------------------------------------------------------
//  setup()
// ---------------------------------------------------------------------------
void setup() {
    // --- Диагностика (ограниченное ожидание, не блокирует термостат) ---
    port::boardInit();
    tlog::begin();
    tlog::setTimeSource(&logTimeSource);
    printBanner();

    // --- ШАГ 0. БЕЗОПАСНОСТЬ: реле ВЫКЛЮЧЕНО до всего остального ---
    th::safety::begin();
#if TH_RELIABLE_OTA
    beginOtaTrial();
#endif

    // [AUD-030] Аварийный резерв кучи выделяется раньше всего, пока куча ещё
    // не фрагментирована: на ESP8266 единственный способ пережить внезапный
    // провал кучи — заранее отложенный блок, который освобождается в момент
    // провала. На ESP32 вызов пустой.
    port::heapGuardBegin();

    // --- LEVEL 1: ядро ---
    th::storage().begin();
    th::safety::setNvsHealthy(th::storage().ready());

    // [BUG-003] Токен аутентификации живёт в том же NVS, поэтому инициализация
    // идёт сразу после хранилища. Если он не сгенерировался — все изменяющие
    // запросы будут отклонены (fail-closed), а не пройдут без проверки.
    th::auth::begin();

    th::settings().begin();
    th::cycleHistory().begin();
    th::graphHistory().begin();

    // [v2] Часы. Ставятся после настроек (смещение к местному приходит оттуда)
    // и после истории графика (её привязка к календарю заполняется в первом
    // же tick()). Отсутствие RTC не является отказом: время берётся по SNTP,
    // а если нет и сети, устройство честно живёт без часов.
    th::clock().begin();

    // [v3] Расписание. ОБЯЗАТЕЛЬНО после часов: оно спрашивает у них время и
    // само выбирает, действовать ли ему, — при выключенных часах первая же
    // загрузка дала бы состояние «расписание включено, времени нет».
    // И ОБЯЗАТЕЛЬНО до термостата: core() на старте берёт действующую уставку
    // у расписания, и до его begin() отвечать некому.
    th::schedule().begin();

    // [BLE] Имена датчиков читаются после хранилища и до ядра: снимок статуса
    // должен быть готов к первому же HTTP-запросу. Сам BLE-стек инициализируется
    // позже, из loop(), чтобы не отнимать кучу у первого преобразования DS18B20.
#if TH_BLE_USE
    th::ble::service().begin(millis());
    th::ble::service().loadNames();
#endif

    const uint32_t now = millis();
    th::thermostat().begin(now);
#if TH_BLE_USE
    th::ble::service().setInitAt(th::thermostat().bootReadyMs() + 1000UL);
#endif
    th::api().begin();

    LOG_I("CFG", "setpoint=%.2f", (double)th::settings().setpoint());
    LOG_I("CFG", "hysteresis=%.2f", (double)th::settings().hysteresis());
    LOG_I("CFG", "k=%.2f", (double)th::settings().k());
    // [v3] Расписание печатается на старте отдельной строкой. Причина не в
    // красоте: «отопление не переключается по расписанию» — это первые слова
    // владельца при неисправности, и в журнале должно быть видно, действует
    // расписание сейчас, выключено ли оно, и — главное — есть ли время.
    {
        th::ScheduleInfo si;
        th::schedule().info(si);
        LOG_I("SCHED", "state=%s enabled=%d points=%u active=%.2f",
              th::scheduleStateName((th::ScheduleState)si.state),
              (int)si.enabled, (unsigned)si.count, (double)si.activeSetpoint);
    }
    LOG_I("CORE", "mode=%s", th::thermostatModeName(th::thermostat().mode()));

    printAuthToken();

#if TH_RELIABLE_OTA
    // Only completed setup stages count as progress. A stalled stage still trips WDT.
    if (s_trialWatchdog) port::otaWatchdogFeed();
#endif
    // --- LEVEL 2: интерфейс (не блокирует, может не подняться) ---
    th::web::begin();
#if TH_RELIABLE_OTA
    if (s_trialWatchdog) port::otaWatchdogFeed();
#endif

    // MQTT / Home Assistant. Стоит ПОСЛЕ web::begin(): топики и discovery
    // привязаны к chip id, а подключение возможно только когда есть сеть.
    // При пустом host вызов ничего не делает — ни аллокации, ни попытки.
    th::mqtt::mqtt().begin();

    s_heartbeatMs = millis();
    port::boardArmRelayWatchdog(TH_SAFETY_LOOP_TIMEOUT_MS);
}

// ---------------------------------------------------------------------------
//  loop()
//
//  ПОРЯДОК ВЫЗОВОВ ЗАЧИМ ТАКОЙ  [BUG-010]
//
// safety::tick() стоит ДО web::loop() намеренно. Раньше он выполнялся
// последним, и это полностью обесценивало watchdog: если петля
// блокировалась (запись прошивки во Flash, стирание сектора, долгий
// HTTP-запрос), tick() просто не вызывался — ровно в той ситуации,
// ради которой он написан. Реле всё это время сохраняло последнее
// состояние без всякого контроля.
//
// Теперь контроль живости стоит ПЕРЕД потенциально блокирующим кодом.
// Простой порядок «проверить -> сделать» означает: если предыдущий проход
// завис, авария обнаружится на первой же строке следующего.
//
// Thermostat::applyLatch() идёт следом и физически гасит реле, если
// блокировка уже стоит: setRelay() внутри ядра тоже это делает, но на
// тике регулятора, а он раз в 10 секунд. Для аварийного выключения это
// слишком медленно.
// ---------------------------------------------------------------------------
void loop() {
    const uint32_t now = millis();
#if TH_RELIABLE_OTA
    const bool previousPassCompleted = s_loopLastMs != 0 && s_loopDone;
    const uint32_t gapMs = previousPassCompleted ? now - s_loopLastMs : 0;
#endif

    // [A-L15] Новый проход петли: открывает окно бюджета вывода в журнал.
    tlog::loopBegin();

    // [BUG-026] Замер разрыва между проходами. Если петля встала, значит
    // s_loopStage содержит этап, на котором она стояла — см. heartbeat().
    if (s_loopLastMs != 0) {
        const uint32_t gap = now - s_loopLastMs;
        if (gap > s_loopMaxGapMs) {
            s_loopMaxGapMs = gap;
            s_loopGapStage = s_loopStage;
            s_loopPrevDone = s_loopDone;
        }
    }
    s_loopLastMs = now;
    s_loopDone   = false;   // текущий проход ещё не дошёл до yield()

    // 0) Контроль живости ПЕРЕД всем, что может заблокировать петлю.
    s_loopStage = "безопасность";
    th::safety::tick();
    th::safety::feed();

    // 0.1) Применить аварийную блокировку к реле немедленно [BUG-001].
    s_loopStage = "аварийная блокировка";
    th::thermostat().applyLatch(now);

    // 0.2) Команды, оставленные сетевыми обработчиками.
    //
    // Место выбрано так, чтобы команда, меняющая уставку или расписание, была
    // видена регулятору в ЭТОМ ЖЕ проходе: иначе она применилась бы на
    // следующем, то есть реакция на смену уставки запаздывала бы на цикл петли.
    // На ESP32 это единственное место, где сетевой обработчик получает доступ
    // к состоянию термостата — напрямую из задачи AsyncTCP он писать в него
    // не должен.
    s_loopStage = "команды сети";
    th::web::serviceCommands();

    // 1) LEVEL 1 — ЯДРО. Всегда первым, всегда без блокировок.
    s_loopStage = "ядро регулятора";
#if TH_BLE_USE
    // Разбор очереди BLE-реклам ДО ядра: новое измерение предпочтительного
    // датчика должно быть видно селектору на этом же тике. Не больше
    // TH_BLE_DRAIN_PER_PASS элементов — петля не блокируется.
    th::ble::service().pump(now);
#endif
    // Команда autoMode уже могла поставить паузу с более свежей меткой millis().
    th::thermostat().update(millis());
    // 2) Часы: сверка RTC (раз в минуту) и запуск синхронизации SNTP.
    //    Идёт ДО записи Flash и ДО graphHistory().tick(), потому что от
    //    известного времени зависит граница часового агрегата графика.
    s_loopStage = "часы";
    th::clock().tick(now);

    // 2.1) Расписание. Сразу ПОСЛЕ часов и по той же причине: пересчёт
    //      уставки опирается на то, что часы только что обновились. До
    //      записи Flash — потому что само расписание в этот же проход может
    //      дописаться в NVS по своему отложенному таймауту.
    s_loopStage = "расписание";
    th::schedule().tick(millis());

    // 3) Отложенные записи в Flash (debounce 5 с, циклы — по факту).
    s_loopStage = "запись Flash";
    th::settings().tick(millis());
#if TH_FREEZE_PROTECT
    th::thermostat().saveFreezeCalibration();
#endif
    th::cycleHistory().tick(millis());
    // Закрытие часа и запись страницы агрегатов графика: 1 запись в Flash
    // на 18 часов, износ пренебрежимо мал [SPEC §13, §17].
    th::graphHistory().tick(millis());

#if TH_BLE_USE
    // Автомат BLE-сессий и отложенная запись имён. Стоит рядом с тиками
    // настроек/истории: старт сессии не должен попадать в поток отдачи HTTP.
    s_loopStage = "BLE";
    th::ble::service().tick(millis());
#endif

    // 4) Отложенные опасные операции (reboot / factory reset).
    s_loopStage = "отложенные операции";
    th::api().service();
    th::storage().service(millis());

    // 5) LEVEL 2 — интерфейс. Может блокировать, поэтому watchdog уже
    //    отработал выше.
    s_loopStage = "веб-интерфейс";
    th::web::loop();

    // 5.1) MQTT / Home Assistant. Свой этап ПОСЛЕ web::loop(): все операции
    //      ограничены таймаутом TH_MQTT_OP_TIMEOUT_MS, connect — только по
    //      backoff (одна попытка на проход), а единственная штатная пауза —
    //      delay(TH_MQTT_POST_LOOP_DELAY_MS) внутри tick(). На регуляцию и
    //      расписание MQTT не влияет никак: он часть LEVEL 2.
    s_loopStage = "MQTT";
    th::mqtt::mqtt().tick(now);

    // 6) Диагностика.
    s_loopStage = "диагностика";
    heartbeat(now);
#if TH_RELIABLE_OTA
    const uint32_t passEnd = millis();
    serviceOtaTrial(passEnd, th::ota::loopDuration(passEnd, now, gapMs), previousPassCompleted);
#endif

    s_loopStage = "yield";
    s_loopDone  = true;
    yield();
}
