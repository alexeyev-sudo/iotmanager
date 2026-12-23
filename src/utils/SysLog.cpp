#include "utils/SysLog.h"
#include "Global.h"
#include "EspFileSystem.h"
#include "NTP.h"
#include "utils/SafeStart.h"
#include "utils/LoopStat.h"
#include "utils/TimeUtils.h"
#include "utils/StringUtils.h"
#include "utils/SysConfig.h"
#include "utils/WiFiUtils.h"
#include "WsServer.h"
#include "MqttClient.h"

// Одинаковые долгие остановки не должны занимать все записи диагностики (DIAG_RECORDS_MAX): первые
// DIAG_SLOW_RECORDS пишутся по одной, следующие считаются и раз в DIAG_SLOW_SUMMARY_MS уходят одной строкой
#define DIAG_SLOW_RECORDS 3
#define DIAG_SLOW_SUMMARY_MS (6UL * 3600 * 1000)

#define SYSLOG_TMP "/syslog.tmp"
#define SYSLOG_ALIVE "/alive.txt"  // последняя отметка "работает", переписывается целиком

static bool bootWithoutTime = false;

// "17.12.26 09:30:00 | 00:00:03 | ": местное время (если известно) и сколько плата работает
static String stamp() {
    time_t t = getSystemTime();
    String s = t > MIN_DATETIME ? getDateTimeDotFormatedFromUnix(t + sysConfig.timezone * 3600L) : String(F("--.--.-- --:--:--"));
    s += F(" | ");
    s += prettySeconds(millis() / 1000);
    s += F(" | ");
    return s;
}

// Оставить последние SYSLOG_KEEP байт, с начала строки
static void trim() {
    File f = FileFS.open(SYSLOG_PATH, "r");
    if (!f) return;
    size_t size = f.size();
    if (size > SYSLOG_KEEP) {
        f.seek(size - SYSLOG_KEEP);
        f.readStringUntil('\n');
    }
    File t = FileFS.open(SYSLOG_TMP, "w");
    if (!t) {
        f.close();
        return;
    }
    uint8_t buf[128];
    int n;
    while ((n = f.read(buf, sizeof(buf))) > 0) t.write(buf, n);
    f.close();
    t.close();
    FileFS.remove(SYSLOG_PATH);
    FileFS.rename(SYSLOG_TMP, SYSLOG_PATH);
}

void sysLog(const String& msg) {
    String line = stamp();
    line += msg;
    line += '\n';
    size_t size = 0;
    File f = FileFS.open(SYSLOG_PATH, "r");
    if (f) {
        size = f.size();
        f.close();
    }
    if (size + line.length() > SYSLOG_MAX) trim();
    f = FileFS.open(SYSLOG_PATH, "a");
    if (!f) return;
    f.print(line);
    f.close();
    SerialPrint("i", F("SysLog"), msg);
}

bool sysLogDiag(const String& msg) {
#if DIAG_SYSLOG
    static uint8_t count = 0;
    if (count > DIAG_RECORDS_MAX) return false;
    if (++count > DIAG_RECORDS_MAX) {
        sysLog(F("Диагностика: записей за этот запуск больше не будет"));
        return false;
    }
    sysLog(String(F("Диагностика. ")) + msg);
    return true;
#else
    SerialPrint("i", F("Diag"), msg);
    return false;
#endif
}

#ifdef ESP8266
static String excName(uint32_t cause) {
    String s = String(cause);
    switch (cause) {
        case 0: s += F(" (неверная команда)"); break;
        case 2: s += F(" (ошибка чтения команды)"); break;
        case 3: s += F(" (ошибка доступа к памяти)"); break;
        case 6: s += F(" (деление на ноль)"); break;
        case 9: s += F(" (невыровненный доступ к памяти)"); break;
        case 28: s += F(" (чтение по неверному адресу, часто пустой указатель)"); break;
        case 29: s += F(" (запись по неверному адресу, часто пустой указатель)"); break;
        default: break;
    }
    return s;
}
#endif

void sysLogBoot() {
    // питание пропало, пока файл переписывался: остался только временный
    if (!FileFS.exists(SYSLOG_PATH) && FileFS.exists(SYSLOG_TMP)) FileFS.rename(SYSLOG_TMP, SYSLOG_PATH);
    bootWithoutTime = getSystemTime() <= MIN_DATETIME;

    // последняя отметка "работает" перед этим запуском: после зависания видно, когда плата остановилась
    String alive;
    File af = FileFS.open(SYSLOG_ALIVE, "r");
    if (af) {
        alive = af.readStringUntil('\n');
        af.close();
        FileFS.remove(SYSLOG_ALIVE);
    }

    const SafePrev& p = safeStartPrev();
    String s = F("Запуск, прошивка ");
    s += String(FIRMWARE_VERSION);
    s += F(" от ");
    s += jsonReadStr(errorsHeapJson, F("bt"), false);  // по дате находится firmware.elf этой сборки
    s += F(". Причина: ");
#ifdef ESP8266
    const rst_info* ri = ESP.getResetInfoPtr();
    switch (ri->reason) {
        case REASON_DEFAULT_RST: s += F("включение питания"); break;
        case REASON_WDT_RST: s += F("аппаратный сторож (программа зависла намертво)"); break;
        case REASON_EXCEPTION_RST:
            s += F("сбой программы, исключение ");
            s += excName(ri->exccause);
            break;
        case REASON_SOFT_WDT_RST: s += F("программный сторож (цикл не отдавал управление системе больше 3 с)"); break;
        case REASON_SOFT_RESTART:
            if (p.watch) s += restartReason();
            else if (p.planned) s += F("перезагрузка по команде");
            else s += F("программная перезагрузка");
            break;
        case REASON_DEEP_SLEEP_AWAKE: s += F("пробуждение после сна"); break;
        case REASON_EXT_SYS_RST: s += F("кнопка Reset или вывод RST"); break;
        default: s += String(ri->reason); break;
    }
    if (ri->reason == REASON_EXCEPTION_RST || ri->reason == REASON_SOFT_WDT_RST || ri->reason == REASON_WDT_RST) {
        char b[100];
        snprintf_P(b, sizeof(b), PSTR(" [epc1=0x%08x epc2=0x%08x epc3=0x%08x excvaddr=0x%08x depc=0x%08x]"),
                   ri->epc1, ri->epc2, ri->epc3, ri->excvaddr, ri->depc);
        s += b;
    }
#else
    s += restartReason();
#endif
    if (!p.known) {
        s += F(". О прошлой работе сведений нет: питание пропадало или прошивка сменилась");
    } else if (p.uptime) {
        s += F(". До этого работала ");
        s += prettySeconds(p.uptime);
        if (p.heapMin && p.heapMin != 0xFFFFFFFFUL) {
            s += F(", наименьший остаток памяти ");
            s += prettyBytes(p.heapMin);
        }
    }
    if (p.stage[0]) {
        s += F(". Была занята: ");
        if (p.stage[0] == '#') {
            s += F("элемент ");
            s += p.stage + 1;
        } else {
            s += p.stage;
        }
    }
#ifdef ESP8266
    if (p.crash) {
        if (p.crash == 254) s += p.failSize ? F(". Программа остановлена ядром, похоже, из-за нехватки памяти") : F(". Программа остановлена ядром");
        else if (p.crash == 253) s += F(". Переполнение стека");
        s += F(". Место сбоя");
        s += p.background ? F(" (системная часть):") : F(":");
        char b[16];
        for (uint8_t i = 0; i < SAFE_CRASH_CALLS && p.calls[i]; i++) {
            snprintf_P(b, sizeof(b), PSTR(" 0x%08x"), p.calls[i]);
            s += b;
        }
        if (!p.calls[0]) s += F(" не определено");
        s += F(", свободно было ");
        s += prettyBytes(p.crashHeap);
        if (p.failSize) {
            s += F(", последний отказ в памяти ");
            s += String(p.failSize);
            snprintf_P(b, sizeof(b), PSTR(" 0x%08x"), p.failAddr);
            s += F(" байт");
            s += b;
        }
    }
#endif
    if (alive.length()) {
        s += F(". Последняя отметка «работает»: ");
        s += alive;
    }
    if (safeStartActive()) {
        s += F(". БЕЗОПАСНЫЙ ЗАПУСК: конфигурация и сценарий не загружены, сбоев подряд ");
        s += String(p.failures);
    } else if (p.retry) {
        s += F(". Пробный обычный запуск после безопасного");
    }
    sysLog(s);
}

void sysLogLoop() {
    static unsigned long last = 0, alive = 0;
    static bool lowSaid = false;
    unsigned long now = millis();
    if (now - last < 1000) return;
    last = now;
    if (bootWithoutTime && getSystemTime() > MIN_DATETIME) {
        bootWithoutTime = false;
        sysLog(F("Время получено"));
    }
    if (!lowSaid && heapStatMinValue() < SYSLOG_LOW_HEAP) {
        lowSaid = true;
        String s = F("Мало памяти: ");
        s += heapStatMin();
        s += F("; сейчас свободно ");
        s += prettyBytes(ESP.getFreeHeap());
#if defined(ESP8266)
        s += F(", самый большой кусок ");
        s += prettyBytes(ESP.getMaxFreeBlockSize());
#elif defined(ESP32)
        s += F(", самый большой кусок ");
        s += prettyBytes(ESP.getMaxAllocHeap());
#endif
        s += F(", страниц открыто ");
        s += String(getNumWSClients());
        s += F(", от MQTT ждало прочтения до ");
        s += String(mqttRxBacklogPeak());
        s += F(" байт");
        sysLog(s);
    }
    // Долгая остановка замечена посреди цикла, а пишем здесь, в начале следующего: запись во flash сама занимает время
    static uint8_t slowWritten = 0;
    static uint16_t slowMore = 0;              // сколько остановок не записано по одной
    static unsigned long slowMoreMax = 0, slowSummaryAt = 0;
    static String slowMoreName;
    unsigned long slowMs;
    String slowName;
    if (loopStatSlowTake(slowMs, slowName)) {
        if (slowWritten < DIAG_SLOW_RECORDS) {
            slowWritten++;
            slowSummaryAt = now;
            String slow = String(F("Долгая остановка цикла: ")) + loopStatText(slowMs, slowName);
            slow += F(", страниц открыто ");
            slow += String(getNumWSClients());
            slow += F(", Wi-Fi ");
            slow += isNetworkActive() ? String(WiFi.RSSI()) + F(" dBm") : String(F("нет"));
            slow += F(", свободно ");
            slow += prettyBytes(ESP.getFreeHeap());
            sysLogDiag(slow);
        } else {
            slowMore++;
            if (slowMs > slowMoreMax) {
                slowMoreMax = slowMs;
                slowMoreName = slowName;
            }
        }
    }
    if (slowMore && now - slowSummaryAt >= DIAG_SLOW_SUMMARY_MS) {
        String s = String(F("Долгих остановок цикла за ")) + prettyMillis(now - slowSummaryAt) + F(" ещё ") + String(slowMore);
        s += F(", самая долгая ");
        s += loopStatText(slowMoreMax, slowMoreName);
        sysLogDiag(s);
        slowSummaryAt = now;
        slowMore = 0;
        slowMoreMax = 0;
        slowMoreName = String();
    }
    if (now - alive >= (alive ? SYSLOG_ALIVE_MS : SYSLOG_ALIVE_FIRST_MS)) {
        alive = now;
        time_t t = getSystemTime();
        String s = t > MIN_DATETIME ? getDateTimeDotFormatedFromUnix(t + sysConfig.timezone * 3600L) : String(F("время неизвестно"));
        s += F(", работала ");
        s += prettySeconds(now / 1000);
        s += F(", свободно ");
        s += prettyBytes(ESP.getFreeHeap());
        s += F(", наименьший остаток ");
        s += prettyBytes(heapStatMinValue());
        File f = FileFS.open(SYSLOG_ALIVE, "w");
        if (f) {
            f.print(s);
            f.close();
        }
    }
}
