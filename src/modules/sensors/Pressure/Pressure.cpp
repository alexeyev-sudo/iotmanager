#include "Global.h"
#include "classes/IoTItem.h"

extern IoTGpio IoTgpio;

// Датчик давления с аналоговым выходом и вентилятор конденсатора, который по нему управляется.
//
// Pressure    - датчик: 0,5-4,5 В, 0-5 В, 0-10 В или 4-20 мА через резистор. Обрыв провода, пропавшее питание
//               и замыкание видны по напряжению, тогда вместо давления элемент отдаёт nan.
// PressureFan - регулятор: чем выше давление, тем быстрее вентилятор. Скорость 0-100 % получает другой элемент,
//               например Dimmer8266 или Dimmer32. Нет показаний - полная скорость: конденсатор нельзя оставлять без обдува.

#define PRESSURE_SAMPLES 40      // 40 отсчётов через 7 мс: наводка от сети 50 и 100 Гц усредняется до нуля
#define PRESSURE_SAMPLE_MS 7UL   // АЦП ESP8266 нельзя опрашивать чаще 5 мс, это мешает Wi-Fi
#define PRESSURE_LOG_MS 60000UL  // как часто повторять запись в логе

// Число из настроек. В веб-интерфейсе его могут ввести и через запятую
static float readNumber(const String& parameters, const __FlashStringHelper* key, float def) {
    String text;
    if (!jsonRead(parameters, key, text, false) || text == "") return def;
    text.replace(',', '.');
    return text.toFloat();
}

// Общее для обоих элементов: в лог пишем сразу, как только что-то изменилось, и потом раз в минуту
class PressureItem : public IoTItem {
   private:
    const __FlashStringHelper* _trouble = nullptr;
    unsigned long _logMs;

   protected:
    bool timeToLog(const __FlashStringHelper* trouble) {
        bool yes = trouble != _trouble || millis() - _logMs >= PRESSURE_LOG_MS;
        if (yes) _logMs = millis();
        _trouble = trouble;
        return yes;
    }

   public:
    PressureItem(const String& parameters) : IoTItem(parameters) { _logMs = millis() - PRESSURE_LOG_MS; }
};

class PressureSensor : public PressureItem {
   private:
    int _pin = 0;
    float _adc;                        // предел входа: напряжение датчика, при котором АЦП показывает максимум
    float _uMin = 0.5f, _uMax = 4.5f;  // выход датчика в начале и в конце диапазона, В
    float _pMin, _pMax;                // диапазон датчика, бар

    uint16_t _samples[PRESSURE_SAMPLES];
    uint8_t _next = 0;
    bool _ready = false;
    unsigned long _sampleMs = 0;
    float _last = NAN;  // давление прошлого измерения
    bool _badPin = false;  // на этом выводе измерить нельзя (ESP32)

#ifdef ESP32
    // милливольты с учётом заводской калибровки АЦП
    uint16_t readInput() { return analogReadMilliVolts(_pin); }
    static constexpr float INPUT_MAX = 3300;
#else
    uint16_t readInput() { return IoTgpio.analogRead(_pin); }
    static constexpr float INPUT_MAX = 1023;
#endif

    // Среднее по средней половине отсчётов: выбросы от симистора и передатчика Wi-Fi в него не попадают
    float readVolts() {
        uint16_t sorted[PRESSURE_SAMPLES];
        for (uint8_t i = 0; i < PRESSURE_SAMPLES; i++) {
            uint8_t j = i;
            for (; j > 0 && sorted[j - 1] > _samples[i]; j--) sorted[j] = sorted[j - 1];
            sorted[j] = _samples[i];
        }
        uint32_t sum = 0;
        for (uint8_t i = PRESSURE_SAMPLES / 4; i < PRESSURE_SAMPLES * 3 / 4; i++) sum += sorted[i];
        return sum * _adc / (INPUT_MAX * (PRESSURE_SAMPLES / 2));
    }

   public:
    PressureSensor(const String& parameters) : PressureItem(parameters) {
        jsonRead(parameters, F("pin"), _pin);
        _pMin = readNumber(parameters, F("pMin"), 0);
        _pMax = readNumber(parameters, F("pMax"), 46);

        String out;
        if (jsonRead(parameters, F("out"), out, false) && out.indexOf('-') > 0) {
            out.replace(',', '.');
            _uMin = out.toFloat();
            _uMax = out.substring(out.indexOf('-') + 1).toFloat();
        }
        _adc = readNumber(parameters, F("adc"), 0);
#ifdef ESP32
        // Своего делителя у входа нет, ставим внешний: 10 + 10 кОм - предел 6,6 В, 30 + 10 кОм - 13,2 В
        if (_adc <= 0) _adc = _uMax > 5 ? 13.2f : _uMax > 3.2f ? 6.6f : 3.3f;
        // второй АЦП занят передатчиком Wi-Fi, с ним вместо давления были бы нули
        int channel = digitalPinToAnalogChannel(_pin);
        _badPin = channel < 0 || channel >= SOC_ADC_MAX_CHANNEL_NUM;
#else
        // На D1 mini и NodeMCU вход A0 измеряет до 3,2 В. Резистор перед ним поднимает предел: 180 кОм - до 5 В, 680 кОм - до 10 В
        if (_adc <= 0) _adc = _uMax > 5 ? 10 : _uMax > 3.2f ? 5 : 3.2f;
#endif
        value.valD = NAN;  // до первого измерения давление неизвестно, 0 приняли бы за настоящее
    }

    void loop() {
        if (!_badPin && millis() - _sampleMs >= PRESSURE_SAMPLE_MS) {
            _sampleMs = millis();
            _samples[_next] = readInput();
            if (++_next == PRESSURE_SAMPLES) {
                _next = 0;
                _ready = true;
            }
        }
        if (_ready || _badPin) IoTItem::loop();
    }

    void doByInterval() {
        float volts = readVolts();
        float p = NAN;
        const __FlashStringHelper* trouble = nullptr;
        if (_badPin)
            trouble = F("вывод не подходит: у ESP32-S3 нужен GPIO 1-10, у ESP32 - 32-39");
        else if (_pMax <= _pMin || _uMax <= _uMin)
            trouble = F("проверьте настройки датчика");
        else if (_uMin > 0 && volts < _uMin / 2)  // у выхода 0-5 и 0-10 В обрыв от нулевого давления не отличить
            trouble = F("обрыв провода или нет питания датчика");
        else if (volts > _uMax + _uMin / 2)
            trouble = F("давление выше диапазона или замыкание в проводе");
        else {
            p = _pMin + (volts - _uMin) * (_pMax - _pMin) / (_uMax - _uMin);
            float step = (_pMax - _pMin) / 500;      // 0,2 % диапазона, это меньше погрешности самого датчика
            if (fabsf(p - _last) < step) p = _last;  // показания и события не дёргаются из-за шума
            if (fabsf(p) < step) p = 0;
        }
        _last = p;
        regEvent(p, F("Pressure"), trouble != nullptr);

        if (!timeToLog(trouble)) return;
        String text = String(volts, 2) + F(" В, ");
        if (trouble)
            text += trouble;
        else
            text += getValue() + F(" бар");
        SerialPrint(trouble ? "E" : "i", F("Pressure"), text, _id);
    }
};

class PressureFan : public PressureItem {
   private:
    uint32_t _sensor, _fan;     // хэши ID датчика и диммера
    float _pOff, _pOn, _pFull;  // ниже какого давления выключить, с какого включить, с какого полная скорость
    unsigned long _kickMs;      // сколько разгонять мотор на полной скорости
    unsigned long _kickFrom = 0;
    bool _kick = false;

    static uint32_t readId(const String& parameters, const __FlashStringHelper* key) {
        String id;
        jsonRead(parameters, key, id);
        return hashFNV1a(id);
    }

    // какая скорость нужна при таком давлении, now - текущая
    float speedFor(float p, float now) {
        if (isnan(p) || p >= _pFull) return 100;
        if (p <= _pOff || (now < 1 && p < _pOn)) return 0;
        if (p <= _pOn) return 1;  // самая малая, её мощность задаёт minPwr диммера
        return max(1.0f, roundf((p - _pOn) * 100 / (_pFull - _pOn)));
    }

   public:
    PressureFan(const String& parameters) : PressureItem(parameters) {
        _sensor = readId(parameters, F("sensor"));
        _fan = readId(parameters, F("fan"));
        _pOff = readNumber(parameters, F("pOff"), 13);
        _pOn = readNumber(parameters, F("pOn"), 14);
        _pFull = readNumber(parameters, F("pFull"), 17);
        _kickMs = max(0.0f, readNumber(parameters, F("kick"), 2)) * 1000;

        // Автоматика включена, если не сохранено или не задано другое
        String known;
        if (!jsonRead(parameters, F("val"), known, false) && !(_needSave && jsonRead(valuesFlashJson, _id, known, false))) value.valD = 1;

        setInterval(1);
        suspendNextDoByInt(3000);  // датчик ещё не успел измерить
    }

    void doByInterval() {
        IoTItem* fan = findIoTItem(_fan);
        IoTItem* sensor = findIoTItem(_sensor);
        float p = sensor && sensor->value.isDecimal ? sensor->value.valD : NAN;

        // Ручной режим: скорость задают ползунок и сценарии. Но без показаний давления вентилятор всё равно
        // на полной скорости: ручной режим мог остаться с прошлого раза, а давление некому контролировать
        if (value.valD == 0) {
            if (!fan || !isnan(p)) return;
            if (timeToLog(F("manual"))) SerialPrint("E", F("PressureFan"), F("ручной режим, но нет показаний давления. Вентилятор на полной скорости"), _id);
            if (fan->value.valD != 100) {
                IoTValue full;
                full.valD = 100;
                fan->setValue(full, true);
            }
            return;
        }

        const __FlashStringHelper* trouble = nullptr;
        if (!fan)
            trouble = F("нет элемента, указанного в поле fan");
        else if (!sensor)
            trouble = F("нет элемента, указанного в поле sensor. Вентилятор на полной скорости");
        else if (isnan(p))
            trouble = F("нет показаний давления. Вентилятор на полной скорости");
        if (timeToLog(trouble) && trouble) SerialPrint("E", F("PressureFan"), trouble, _id);
        if (!fan) return;

        float now = fan->value.valD;
        float speed = speedFor(p, now);
        if (speed > 0 && now < 1) {  // с малой скорости мотор может не тронуться, поэтому сначала полная
            _kick = true;
            _kickFrom = millis();
        }
        if (_kick) {
            if (speed > 0 && millis() - _kickFrom < _kickMs)
                speed = 100;
            else
                _kick = false;
        }
        // Мелкие поправки пропускаем: 0,1 бара это уже до 5 % скорости, и диммер получал бы команду каждую секунду
        if (speed == now || (speed > 0 && speed < 100 && now >= 1 && fabsf(speed - now) < 6)) return;

        IoTValue next;
        next.valD = speed;
        fan->setValue(next, true);
    }

    // 1 - автоматика, 0 - ручной режим
    void setValue(const IoTValue& Value, bool genEvent = true) {
        value.isDecimal = true;
        value.valD = Value.isDecimal && Value.valD != 0;
        value.valS = getValue();
        if (value.valD) suspendNextDoByInt(0);
        regEvent(value.valS, F("PressureFan"), false, genEvent);
    }

    String getValue() { return String(value.valD != 0 ? 1 : 0); }
};

void* getAPI_Pressure(String subtype, String param) {
    if (subtype == F("Pressure")) {
        return new PressureSensor(param);
    } else if (subtype == F("PressureFan")) {
        return new PressureFan(param);
    } else {
        return nullptr;
    }
}
