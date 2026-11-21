#ifndef TH_THERMOSTAT_FREEZE_GUARD_H
#define TH_THERMOSTAT_FREEZE_GUARD_H

/**
 * freeze_guard.h — ЧИСТАЯ арифметика антизаморозки [FREEZE].
 *
 * Зачем отдельный файл: те же причины, что у cycle_estimate.h, mode_rule.h,
 * mode_debounce.h — арифметика решает, включит ли прошивка нагрев вслепую
 * при потере всех датчиков, и живёт в чистом заголовке, который нативный
 * тест проверяет тем же кодом, что работает в прошивке.
 *
 * ===========================================================================
 * ИДЕЯ: комнатную температуру даёт кристалл, но не напрямую
 * ===========================================================================
 * Внутренний сенсор ESP32-C3 измеряет температуру die, а она выше комнатной
 * на собственный нагрев (замер .168 21.11.2026: die 63.1 °C при комнате
 * 23.75 °C). При этом дельта K = die − комната СТАБИЛЬНА при неизменном
 * профиле нагрузки: выход платы — оптопара без катушки, нагрев котла не
 * меняет потребление чипа, остаётся только дрожь Wi-Fi ±2 °C.
 *
 * Пока датчики живы (NORMAL), прошивка одновременно видит и комнатную
 * (активный источник), и die — Offset копит дельты и выдаёт медиану.
 * Медиана, а не среднее: одиночный Wi-Fi-бёрст или сработка компилятора
 * не сдвинут оценку (тот же принцип, что [AUD-07] в cycle_estimate.h).
 *
 * Триггер антизаморозки — «расчётная комнатная ниже TH_FREEZE_TRIGGER»:
 *     die − K < 5 °C   <=>   комната < 5 °C
 * Абсолютный порог на самом die НЕ работает: при дельте 39 °C кристалл
 * опустился бы до 5 °C только при комнате −34 °C.
 *
 * Вес берётся по позиции в кольце, как в [AUD-07] — вытеснение старых
 * выборок не меняет статистику задним числом. Все величины в сотых градуса
 * (int16/int32), как в настройках проекта, чтобы float-ноли не портили
 * сравнения порогов.
 */

#include <stdint.h>

namespace th {
namespace fz {

#ifndef TH_FREEZE_K_SAMPLES
#define TH_FREEZE_K_SAMPLES      32  // глубина копилки дельт (тиков датчика, ~1 с)
#endif
#ifndef TH_FREEZE_K_MIN_SAMPLES
#define TH_FREEZE_K_MIN_SAMPLES  8   // меньше — медиана ещё шумная, K не выдаём
#endif

/** Копилка дельт «die − комната» в сотых градуса с медианой. */
class Offset {
public:
    /** Одна выборка: delta = (dieC − roomC) * 100, уже округлённая вызывающим. */
    void add(int16_t deltaCentiC) {
        buf_[idx_] = deltaCentiC;
        idx_ = (uint8_t)((idx_ + 1) % TH_FREEZE_K_SAMPLES);
        if (count_ < TH_FREEZE_K_SAMPLES) count_++;
    }

    /** Калибровка готова: набрано достаточно выборок для устойчивой медианы. */
    bool valid() const { return count_ >= TH_FREEZE_K_MIN_SAMPLES; }

    /** Медиана копилки, сотые градуса. При count_ == 0 возвращает 0. */
    int32_t median() const {
        int16_t s[TH_FREEZE_K_SAMPLES];
        uint8_t m = 0;
        for (uint8_t i = 0; i < count_; i++) s[m++] = buf_[i];
        // Сортировка вставками — как cycleMedian(): массив крошечный,
        // буфер на стеке, никакой кучи.
        for (uint8_t i = 1; i < m; i++) {
            const int16_t x = s[i];
            uint8_t j = i;
            while (j > 0 && s[j - 1] > x) { s[j] = s[j - 1]; j--; }
            s[j] = x;
        }
        return s[(m - 1) / 2];
    }

    /** Полный сброс: после него нужен новый набор выборок. */
    void reset() { count_ = 0; idx_ = 0; }

private:
    int16_t  buf_[TH_FREEZE_K_SAMPLES] = {0};
    uint8_t  count_ = 0;
    uint8_t  idx_   = 0;
};

/** Триггер входа: расчётная комнатная (die − K) ниже порога. */
inline bool triggered(int32_t dieCentiC, int32_t kCentiC, int32_t triggerCentiC) {
    return (dieCentiC - kCentiC) < triggerCentiC;
}

/** Условие снятия: расчётная комнатная поднялась выше порога + гистерезис. */
inline bool released(int32_t dieCentiC, int32_t kCentiC,
                     int32_t triggerCentiC, int32_t marginCentiC) {
    return (dieCentiC - kCentiC) >= (triggerCentiC + marginCentiC);
}

} // namespace fz
} // namespace th

#endif // TH_THERMOSTAT_FREEZE_GUARD_H
