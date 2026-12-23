#include "utils/WiFiLog.h"
#include "Global.h"
#include "utils/SysLog.h"
#include "utils/TimeUtils.h"
#include "utils/WiFiUtils.h"

#define REASON_OWN_LEAVE 8  // отключились сами, это не причина неудачи

// текущий обрыв
static bool out = false;
static bool afterBoot = false;  // после включения ещё не подключались
static bool written = false;    // об этом обрыве в журнале уже есть запись
static bool apWas = false;      // за этот обрыв включалась точка доступа
static unsigned long outAt = 0;
static unsigned long stillMs = 0;
static uint16_t attempts = 0, scans = 0, scansKnown = 0, scansEmpty = 0, scansFailed = 0, restarts = 0;

static int8_t lastRssi = 0;                 // последний сигнал, пока связь была
static volatile uint8_t lastReason = 0;     // последняя причина
static volatile uint8_t attemptReason = 0;  // причина этой попытки
static volatile bool joined = false;

// обрывы, о которых нет отдельной записи
static uint16_t moreCount = 0, moreAp = 0;
static uint32_t moreAttempts = 0;
static unsigned long moreTotal = 0, moreMax = 0, windowAt = 0;

static uint8_t details = 0;     // сколько обрывов записано подробно
static bool shortSaid = false;  // короткий обрыв уже записан
static bool longSaid = false;   // запись о долгом обрыве сверх подробных
static unsigned long longSaidAt = 0;
static unsigned long quietAt = 0;  // с какого времени нет обрывов

static String reasonText() {
    uint8_t r = lastReason;
    String s;
    switch (r) {
        case 0: return F("неизвестна");
        case 2:
        case 15:
        case 202:
        case 204: s = F("роутер отказал: слабый сигнал или неверный пароль"); break;
        case 3:
        case 4:
        case 6:
        case 7: s = F("роутер отключил плату"); break;
        case 5: s = F("у роутера слишком много клиентов"); break;
        case 200: s = F("сигнал роутера пропал"); break;
        case 201: s = F("сеть не найдена"); break;
        case 203: s = F("роутер не принял подключение"); break;
        case WIFI_FAIL_TIMEOUT: return F("роутер не ответил вовремя");
        case WIFI_FAIL_NO_IP: return F("роутер не дал адрес");
        case WIFI_FAIL_MQTT: return F("MQTT не отвечал 15 минут, плата отключилась сама");
        default: s = F("код"); break;
    }
    s += F(" (");
    s += String(r);
    s += ')';
    return s;
}

static void addTail(String& s) {
    s += F(", причина: ");
    s += reasonText();
    if (lastRssi) {
        s += F(", сигнал был ");
        s += String(lastRssi);
        s += F(" dBm");
    }
}

static void write(const __FlashStringHelper* head, const __FlashStringHelper* tail = nullptr) {
    String s = head;
    s += F(" Без связи ");
    s += prettyMillis(millis() - outAt);
    s += F(", попыток ");
    s += String(attempts);
    if (scans) {
        s += F(", поисков ");
        s += String(scans);
        s += F(" (сеть видна ");
        s += String(scansKnown);
        if (scansEmpty) {
            s += F(", пустых ");
            s += String(scansEmpty);
        }
        if (scansFailed) {
            s += F(", сорвалось ");
            s += String(scansFailed);
        }
        s += ')';
    }
    if (restarts) {
        s += F(", перезапусков радио ");
        s += String(restarts);
    }
    addTail(s);
    if (tail) s += tail;
    written = true;
    sysLog(s);
}

static void begin(bool boot) {
    out = true;
    afterBoot = boot;
    written = apWas = false;
    outAt = millis();
    stillMs = WIFI_LOG_STILL_MS;
    attempts = scans = scansKnown = scansEmpty = scansFailed = restarts = 0;
}

void wifiLogStart() { begin(true); }

void wifiLogLost(uint8_t reason) {
    if (out) return;
    if (quietAt && millis() - quietAt >= WIFI_LOG_WINDOW_MS) {
        details = 0;
        shortSaid = false;
    }
    if (reason) lastReason = reason;
    begin(false);
}

void wifiLogAttempt() {
    attempts++;
    attemptReason = 0;
    joined = false;
}

void wifiLogAttemptFailed() {
    if (!attemptReason) lastReason = joined ? WIFI_FAIL_NO_IP : WIFI_FAIL_TIMEOUT;
}

void wifiLogJoined() { joined = true; }

void wifiLogReason(uint8_t reason) {
    if (!reason || reason == REASON_OWN_LEAVE) return;
    attemptReason = reason;
    lastReason = reason;
}

void wifiLogScan(int count, bool known) {
    scans++;
    if (known) scansKnown++;
    else if (count < 0) scansFailed++;
    else if (!count) scansEmpty++;
}

void wifiLogRadio() { restarts++; }

void wifiLogAp() {
    if (!out || apWas) return;
    if (afterBoot && !attempts) {  // сети не настроены, это не обрыв
        out = false;
        return;
    }
    apWas = true;
    if (details >= WIFI_LOG_DETAILS) return;
    details++;
    write(afterBoot ? F("Wi-Fi: после включения не подключились.") : F("Wi-Fi пропал."), F(". Включена точка доступа"));
}

void wifiLogBack() {
    if (!out) return;
    out = false;
    unsigned long now = millis(), lasted = now - outAt;
    quietAt = timeMark();
    if (written) {
        write(F("Wi-Fi вернулся."));
    } else if (afterBoot && !apWas) {
        return;  // обычное подключение после включения
    } else if (!apWas && !shortSaid) {
        shortSaid = true;
        write(F("Wi-Fi пропадал ненадолго."));
    } else {
        if (!moreCount) windowAt = outAt;
        moreCount++;
        if (apWas) moreAp++;
        moreAttempts += attempts;
        moreTotal += lasted;
        if (lasted > moreMax) moreMax = lasted;
    }
}

static void writeMore() {
    String s = String(F("Wi-Fi: за ")) + prettyMillis(millis() - windowAt) + F(" ещё обрывов ") + String(moreCount);
    s += F(", без связи всего ");
    s += prettyMillis(moreTotal);
    s += F(", дольше всего ");
    s += prettyMillis(moreMax);
    s += F(", попыток ");
    s += String(moreAttempts);
    s += F(", точка доступа включалась раз: ");
    s += String(moreAp);
    addTail(s);
    moreCount = moreAp = 0;
    moreAttempts = 0;
    moreTotal = moreMax = 0;
    sysLog(s);
}

void wifiLogLoop() {
    static unsigned long last = 0;
    unsigned long now = millis();
    if (now - last < 1000) return;
    last = now;
    if (!out && isNetworkActive()) {
        int rssi = WiFi.RSSI();
        if (rssi < 0 && rssi >= -120) lastRssi = rssi;  // без связи ядро отвечает 31
    }
    if (longSaid && now - longSaidAt >= WIFI_LOG_WINDOW_MS) longSaid = false;
    if (out && now - outAt >= stillMs) {
        stillMs = stillMs > 0xFFFFFFFFUL / 6 ? 0xFFFFFFFFUL : stillMs * 6;
        bool hours = now - outAt >= WIFI_LOG_STILL_MS * 6;  // такой обрыв пишем всегда
        if (written || !longSaid || hours) {
            if (!written) {
                longSaid = true;
                longSaidAt = now;
            }
            if (hours && moreCount) writeMore();  // плату могут перезагрузить, и счёт пропадёт
            write(F("Wi-Fi всё ещё нет."));
        }
    }
    if (moreCount && now - windowAt >= WIFI_LOG_WINDOW_MS) writeMore();
}
