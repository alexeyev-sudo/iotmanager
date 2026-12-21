#include "Global.h"
#include "classes/IoTItem.h"

#include <Wire.h>

// Температура и влажность с датчиков Sensirion SHT4x (SHT40, SHT41, SHT43, SHT45) по I2C, без сторонней библиотеки.
//
// Sht40t - температура, Sht40h - влажность. Оба элемента одного датчика берут числа из одного замера.
// Если датчик не отвечает или пришли испорченные данные, элемент отдаёт nan и создаёт событие <id>_onError.
// Нагрев (поле heat у влажности): при влажности от 95 % датчик раз в 5 минут прогревается на 1 секунду.
// Так он быстрее отходит от росы и не залипает на 100 %. После прогрева 30 секунд показываются прежние числа.

#define SHT4X_MEASURE 0xFD          // замер с высокой точностью, готов через 8,3 мс
#define SHT4X_HEAT 0x39             // нагрев 200 мВт на 1 с
#define SHT4X_FRESH_MS 2000UL       // замер моложе этого второй элемент берёт готовым
#define SHT4X_HEAT_RH 95.0f         // с какой влажности греть
#define SHT4X_HEAT_EVERY_MS 300000UL
#define SHT4X_COOL_MS 30000UL       // столько после нагрева датчик показывает лишнее тепло
#define SHT4X_LOG_MS 60000UL        // как часто повторять ошибку в логе
#define SHT4X_MAX 3                 // адреса у SHT4x бывают 0x44, 0x45 и 0x46

struct Sht4x {
    uint8_t addr = 0;
    bool heat = false;                         // разрешён ли нагрев
    bool heated = false;                       // был ли уже нагрев
    bool cooling = false;                      // идёт остывание после нагрева
    unsigned long readAt = 0, heatAt = 0, logAt = 0;
    float t = NAN, h = NAN;
    const __FlashStringHelper* trouble = nullptr;
    const __FlashStringHelper* logged = nullptr;
    bool everRead = false;
};

static Sht4x sht4x[SHT4X_MAX];

static Sht4x* sht4xFind(uint8_t addr) {
    for (auto& s : sht4x)
        if (s.addr == addr) return &s;
    for (auto& s : sht4x)
        if (!s.addr) {
            s.addr = addr;
            return &s;
        }
    return nullptr;
}

// Шину запускает Main.cpp, если в настройках заданы свои пины I2C. Иначе запускаем на стандартных
static void sht4xWire() {
    static bool started = false;
    if (started) return;
    started = true;
    int own = 0;
    jsonRead(settingsFlashJson, "i2c", own, false);
    if (!own) Wire.begin();
}

static uint8_t sht4xCrc(const uint8_t* data) {
    uint8_t crc = 0xFF;
    for (int i = 0; i < 2; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) crc = crc & 0x80 ? (crc << 1) ^ 0x31 : crc << 1;
    }
    return crc;
}

static const __FlashStringHelper* sht4xMeasure(Sht4x& s) {
    Wire.beginTransmission(s.addr);
    Wire.write(SHT4X_MEASURE);
    if (Wire.endTransmission() != 0) return F("датчик не отвечает: проверьте провода, питание 3,3 В и адрес");
    delay(10);
    if (Wire.requestFrom((int)s.addr, 6) != 6) return F("ответ пришёл не целиком");
    uint8_t b[6];
    for (auto& x : b) x = Wire.read();
    if (sht4xCrc(b) != b[2] || sht4xCrc(b + 3) != b[5]) return F("данные испорчены: помехи или длинный провод");
    s.t = -45 + 175.0f * ((b[0] << 8) | b[1]) / 65535;
    s.h = constrain(-6 + 125.0f * ((b[3] << 8) | b[4]) / 65535, 0.0f, 100.0f);
    return nullptr;
}

static void sht4xUpdate(Sht4x& s, const String& id) {
    unsigned long now = millis();
    if (s.everRead && now - s.readAt < SHT4X_FRESH_MS) return;
    if (s.cooling && now - s.heatAt < SHT4X_COOL_MS) return;
    s.cooling = false;
    s.trouble = sht4xMeasure(s);
    s.readAt = now;
    s.everRead = true;

    if (s.trouble && (s.trouble != s.logged || now - s.logAt >= SHT4X_LOG_MS)) {
        SerialPrint("E", F("Sht40"), String(F("0x")) + String(s.addr, HEX) + F(": ") + s.trouble, id);
        s.logAt = now;
    } else if (!s.trouble && s.logged) {
        SerialPrint("i", F("Sht40"), String(F("0x")) + String(s.addr, HEX) + F(": снова на связи"), id);
    }
    s.logged = s.trouble;

    if (!s.trouble && s.heat && s.h >= SHT4X_HEAT_RH && (!s.heated || now - s.heatAt >= SHT4X_HEAT_EVERY_MS)) {
        Wire.beginTransmission(s.addr);
        Wire.write(SHT4X_HEAT);
        if (Wire.endTransmission() == 0) {  // ответ после нагрева не читаем: он с лишним теплом
            s.heated = s.cooling = true;
            s.heatAt = now;
            SerialPrint("i", F("Sht40"), F("влажность от 95 %, прогрев датчика"), id);
        }
    }
}

class Sht40 : public IoTItem {
   private:
    Sht4x* _s = nullptr;
    bool _hum;

   public:
    Sht40(const String& parameters, bool hum) : IoTItem(parameters), _hum(hum) {
        String addr;
        jsonRead(parameters, "addr", addr, false);
        addr.trim();
        sht4xWire();
        uint8_t a = hexStringToUint8(addr);  // пустое и неразборчивое дают 0
        _s = sht4xFind(a ? a : 0x44);
        if (!_s) SerialPrint("E", F("Sht40"), F("больше трёх адресов: у SHT4x бывают только 0x44, 0x45 и 0x46"), _id);
        if (_s && _hum) {
            int heat = 0;
            jsonRead(parameters, "heat", heat, false);
            _s->heat = heat != 0;
        }
    }

    void doByInterval() {
        if (_s) sht4xUpdate(*_s, _id);
        const String name = _hum ? F("Sht40h") : F("Sht40t");
        if (!_s || _s->trouble)
            regEvent(NAN, name, true);
        else
            regEvent(_hum ? _s->h : _s->t, name);
    }

    ~Sht40(){};
};

void* getAPI_Sht40(String subtype, String param) {
    if (subtype == F("Sht40t")) return new Sht40(param, false);
    if (subtype == F("Sht40h")) return new Sht40(param, true);
    return nullptr;
}
