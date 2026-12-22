#include "Global.h"
#include "classes/IoTItem.h"
#include "Arduino.h"

// Фазовый диммер (симистор) для ESP32 и ESP32-S3 с детектором нуля на PC817. Поля и работа как у Dimmer8266.
// Значение 0..100 (%). 0 = выкл. Только один экземпляр на устройство.
//
// mode = 1: оптрон видит только одну полуволну (один светодиод + диод) —
//           импульс раз за ПЕРИОД, вторая полуволна открывается ровно через полпериода.
// mode = 0: импульс на каждую полуволну (диодный мост / встречные светодиоды).
//
// Пока ESP32 пишет во flash, прерывания ждут, иногда десятки миллисекунд. Открыть симистор с опозданием значит
// открыть его в чужой фазе, поэтому опоздавший импульс пропускается, а после пропуска нужен один верный период сети.
// Вентилятор по инерции этого не замечает.

namespace {
const uint32_t T_MIN = 300;       // мин. задержка (макс. мощность), мкс
const uint32_t T_END = 600;       // запас до конца полупериода, мкс
const uint32_t T_IDLE = 1000000;  // таймеру нечего делать, мкс
const int32_t LATE_MAX = 300;     // импульс, опоздавший сильнее, пропускаем, мкс

hw_timer_t* g_timer = nullptr;       // не nullptr - диммер уже есть
volatile uint32_t g_pm = 0;          // мощность в промилле 0..1000 (с учётом минимума)
volatile uint32_t g_halfUs = 10000;  // длина полупериода сети, мкс (измеряется)
volatile uint32_t g_lastZc = 0;
volatile uint32_t g_due = 0;         // когда должен быть импульс, micros()
volatile int32_t g_shift = 0;        // поправка на смещение импульса детектора, мкс (может быть < 0)
volatile uint32_t g_zcCount = 0;     // импульсы детектора, пришедшие вовремя
volatile uint32_t g_zcBad = 0;       // и не вовремя: помеха, не тот mode или пауза на запись во flash
volatile uint8_t g_left = 0;         // сколько полуволн ещё открыть до следующего импульса детектора
volatile uint32_t g_minDt = 12000;   // защита от дребезга, мкс
volatile uint32_t g_dtLo = 18400, g_dtHi = 21600;  // допустимый интервал между импульсами, мкс
volatile uint8_t g_div = 2;          // 2 - интервал это период, 1 - интервал это полупериод
volatile uint32_t g_pulseUs = 200;   // длительность импульса на управляющий электрод, мкс
volatile uint8_t g_zcLevel = HIGH;   // ожидаемый уровень на входе в момент прерывания
volatile uint8_t g_triacOn = HIGH;   // уровень, открывающий симистор (inv = 1 - LOW)
uint8_t g_triacPin = 4;
uint8_t g_zcPin = 18;
}  // namespace

// Сработал таймер: импульс на управляющий электрод симистора.
// Счётчик таймера в этот момент сам начал отсчёт с нуля, поэтому вторая полуволна не зависит от задержки прерывания.
// Автоперезапуск нужен и потому, что без него драйвер после этой функции выключает таймер
void IRAM_ATTR dim32FireISR() {
    if (!g_left) {
        timerAlarmWrite(g_timer, T_IDLE, true);
        return;
    }
    int32_t late = (int32_t)(micros() - g_due);
    if (late < -100) return;  // срабатывание от прошлого периода, новое время уже задано
    if (late > LATE_MAX || !g_pm) {
        g_left = 0;
        timerAlarmWrite(g_timer, T_IDLE, true);
        return;
    }
    if (--g_left) {
        g_due = g_due + g_halfUs;
        timerAlarmWrite(g_timer, g_halfUs, true);
    } else {
        timerAlarmWrite(g_timer, T_IDLE, true);
    }
    digitalWrite(g_triacPin, g_triacOn);
    delayMicroseconds(g_pulseUs);  // не отдельным срабатыванием: иначе запись во flash могла бы затянуть импульс
    digitalWrite(g_triacPin, !g_triacOn);
}

// Импульс детектора нуля: взводим таймер на угол открытия
void IRAM_ATTR dim32ZcISR() {
    uint32_t now = micros();
    uint32_t dt = now - g_lastZc;
    if (dt < g_minDt) return;                       // дребезг / помеха
    if (digitalRead(g_zcPin) != g_zcLevel) return;  // фронт не тот (ложное срабатывание)
    g_lastZc = now;
    g_left = 0;
    if (dt < g_dtLo || dt > g_dtHi) {  // этот или прошлый импульс не на своём месте: фаза неизвестна, ждём следующий
        g_zcBad = g_zcBad + 1;
        return;
    }
    g_halfUs = (g_halfUs * 7 + dt / g_div) / 8;
    g_zcCount = g_zcCount + 1;

    uint32_t pm = g_pm;
    if (pm == 0) return;
    int32_t span = (int32_t)g_halfUs - (int32_t)T_MIN - (int32_t)T_END;
    int32_t d = (int32_t)T_MIN + (int32_t)(((1000 - pm) * (uint32_t)span) / 1000) + g_shift;
    if (d < 100) d = 100;
    if (d > (int32_t)g_halfUs - 200) d = (int32_t)g_halfUs - 200;
    timerWrite(g_timer, 0);  // сначала счётчик: иначе он мог бы уже пройти новое время
    timerAlarmWrite(g_timer, d, true);
    g_due = now + d;
    g_left = g_div;
}

class Dimmer32 : public IoTItem {
   private:
    int _zc = 18, _triac = 4, _edge = 1, _minPwr = 40, _shift = 500, _mains = 50, _mode = 1, _pulse = 200;
    int _inv = 0;
    float _failPwr = 100;    // мощность, если пришло не число (nan): например, обрыв датчика в формуле сценария
    int _zcHold = 1;         // 1 - без импульсов детектора нуля держать симистор открытым (полная мощность)
    uint32_t _lastCount = 0, _lastBad = 0;
    uint32_t _seenCount = 0;
    unsigned long _zcAt = 0, _checkAt = 0;
    bool _zcLost = false;
    bool _ok = false;  // выводы и таймер наши

    void triacOff() { digitalWrite(_triac, _inv ? HIGH : LOW); }

    void applyPower(float v) {
        if (!_ok) return;
        if (isnan(v)) v = _failPwr;
        if (v < 0) v = 0;
        if (v > 100) v = 100;
        if (v < 1) {
            g_pm = 0;  // выключено
            triacOff();
        } else {
            float eff = _minPwr + v * (100 - _minPwr) / 100.0f;  // 1..100% -> minPwr..100%
            g_pm = (uint32_t)(eff * 10);
        }
    }

   public:
    Dimmer32(String parameters) : IoTItem(parameters) {
        _interval = _interval / 1000;

        jsonRead(parameters, "zc", _zc);
        jsonRead(parameters, "triac", _triac);
        jsonRead(parameters, "edge", _edge);
        jsonRead(parameters, "minPwr", _minPwr);
        jsonRead(parameters, "shift", _shift);
        jsonRead(parameters, "mains", _mains);
        jsonRead(parameters, "mode", _mode);
        jsonRead(parameters, "pulse", _pulse);
        jsonRead(parameters, "inv", _inv, false);
        jsonRead(parameters, "failPwr", _failPwr, false);
        jsonRead(parameters, "zcHold", _zcHold, false);

        if (g_timer) {
            SerialPrint("E", F("Dimmer32"), F("на плате может быть только один диммер, этот не работает"), _id);
            return;
        }
        if (!digitalPinIsValid(_zc) || !digitalPinCanOutput(_triac) || _zc == _triac) {
            SerialPrint("E", F("Dimmer32"), F("проверьте номера выводов zc и triac"), _id);
            return;
        }

        if (_pulse < 20 || _pulse > 1000) _pulse = 200;
        if (_mains < 40 || _mains > 70) _mains = 50;
        if (_minPwr < 0 || _minPwr > 90) _minPwr = 40;

        g_triacPin = _triac;
        g_zcPin = _zc;
        g_shift = _shift;
        g_pulseUs = _pulse;
        g_halfUs = 1000000UL / (2 * _mains);
        g_div = _mode ? 2 : 1;
        uint32_t step = g_halfUs * g_div;  // сколько должно быть между импульсами детектора
        g_minDt = step * 6 / 10;
        g_dtLo = step - step * 8 / 100;
        g_dtHi = step + step * 8 / 100;
        g_zcLevel = _edge ? HIGH : LOW;
        g_triacOn = _inv ? LOW : HIGH;
        g_left = 0;
        _lastCount = _seenCount = g_zcCount;
        _lastBad = g_zcBad;

        // Прерывания таймера и детектора нуля работают на том ядре, где их включили: здесь это одно ядро,
        // и прервать друг друга они не могут
        g_timer = timerBegin(0, 80, true);  // 1 тик = 1 мкс
        if (!g_timer) {
            SerialPrint("E", F("Dimmer32"), F("таймер не запустился"), _id);
            return;
        }
        _ok = true;

        triacOff();  // уровень задаём до включения выхода, чтобы симистор не открылся на мгновение
        pinMode(_triac, OUTPUT);
        triacOff();
        _zcAt = millis();
        pinMode(_zc, INPUT_PULLUP);

        applyPower(value.valD);

        timerAttachInterrupt(g_timer, dim32FireISR, false);
        timerAlarmWrite(g_timer, T_IDLE, true);
        timerAlarmEnable(g_timer);
        attachInterrupt(digitalPinToInterrupt(_zc), dim32ZcISR, _edge ? RISING : FALLING);
    }

    // Если int > 0 (мс) — пишет в лог диагностику детектора
    void doByInterval() {
        uint32_t c = g_zcCount, bad = g_zcBad;
        String text = String(F("ZC импульсов: ")) + String(c - _lastCount) + F(", не вовремя: ") + String(bad - _lastBad) + F(", полупериод, мкс: ") + String(g_halfUs);
        _lastCount = c;
        _lastBad = bad;
        SerialPrint("i", F("Dimmer32"), text);
    }

    // Детектор нуля: без его импульсов симистор не открывается, а значение показывает, что вентилятор крутится
    void loop() {
        IoTItem::loop();
        if (!_ok) return;
        unsigned long now = millis();
        if (now - _checkAt < 250) return;
        _checkAt = now;
        uint32_t c = g_zcCount;
        if (c != _seenCount) {
            _seenCount = c;
            _zcAt = now;
            if (_zcLost) {
                _zcLost = false;
                SerialPrint("I", F("Dimmer32"), F("импульсы детектора нуля появились"), _id);
                if (_zcHold) triacOff();  // дальше открывает прерывание
            }
            return;
        }
        if (g_pm == 0) {
            _zcAt = now;  // при нулевой мощности импульсы не нужны
            return;
        }
        if (now - _zcAt < 1000) return;
        if (!_zcLost) {
            _zcLost = true;
            SerialPrint("E", F("Dimmer32"), _zcHold ? F("нет импульсов детектора нуля, симистор открыт постоянно") : F("нет импульсов детектора нуля, симистор не открывается"), _id);
        }
        if (_zcHold) digitalWrite(_triac, g_triacOn);
    }

    void setValue(const IoTValue& Value, bool genEvent = true) {
        value = Value;
        applyPower(value.valD);
        regEvent(value.valD, F("Dimmer32"), false, genEvent);
    }

    ~Dimmer32() {
        if (!_ok) return;
        detachInterrupt(digitalPinToInterrupt(_zc));
        g_pm = 0;
        g_left = 0;
        timerAlarmDisable(g_timer);
        timerDetachInterrupt(g_timer);
        timerEnd(g_timer);
        g_timer = nullptr;
        triacOff();
    }
};

void* getAPI_Dimmer32(String subtype, String param) {
    if (subtype == F("Dimmer32")) {
        return new Dimmer32(param);
    } else {
        return nullptr;
    }
}
