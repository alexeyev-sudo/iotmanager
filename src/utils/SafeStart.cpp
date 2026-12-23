#include "utils/SafeStart.h"
#include "Global.h"
#include "NTP.h"
#include "WsServer.h"
#include "utils/LoopStat.h"

#if defined(ESP8266) || defined(ESP32)
#define HAS_RTC_MEMORY
#endif

#ifdef HAS_RTC_MEMORY
#include <sys/time.h>
#ifdef ESP8266
#include <Ticker.h>
#else
#include <esp_task_wdt.h>
#endif

#define RTC_MAGIC 0x496F5404UL  // менять вместе с RtcRecord
#define RTC_OFFSET 64  // в словах по 4 байта. Первые 32 слова занимает загрузчик при обновлении прошивки

enum RtcFlag : uint32_t {
    RTC_PLANNED = 1,  // перезагрузка по команде
    RTC_RETRY = 2,    // безопасный запуск закончился, пробуем обычный. Первый же сбой вернёт безопасный
    RTC_WATCH = 4     // основной цикл остановился, плату перезагрузил сторож
};

struct RtcRecord {
    uint32_t magic;
    uint32_t failures;  // сколько запусков подряд закончились сбоем
    uint32_t flags;
    uint32_t time;  // время, 0 - неизвестно
    uint32_t uptime;   // сколько секунд плата работает, обновляется раз в секунду
    uint32_t heapMin;  // наименьший остаток памяти за это время
    char stage[32];    // чем был занят цикл, когда сработал сторож или случился сбой. "#id" - элемент
    uint32_t crash;    // остальное заполняется только при сбое программы, см. SafePrev. Старший бит crash - background
    uint32_t calls[SAFE_CRASH_CALLS];
    uint32_t crashHeap, failSize, failAddr;
    uint32_t check;
};

static_assert(RTC_OFFSET * 4 + sizeof(RtcRecord) <= 512, "RTC memory is only 512 bytes");
#define CRASH_BACKGROUND 0x80000000UL

#ifdef ESP32
RTC_NOINIT_ATTR static RtcRecord rtcMemory;
#endif

static RtcRecord record;
static bool safeMode = false;
static bool startedWell = false;
static unsigned long workingSince = 0;
static bool clockRestored = false;
static bool restartedByWatch = false;
static SafePrev prev;

// Чем сейчас занят основной цикл: только указатели, чтобы не тратить время. Текст копируется при сбое
static const __FlashStringHelper* stageName = nullptr;
static const char* stageItem = nullptr;
void loopStage(const __FlashStringHelper* name) {
    stageName = name;
    stageItem = nullptr;
}
void loopStageItem(const char* id) { stageItem = id; }
static void stageSave() {
    char* d = record.stage;
    const size_t n = sizeof(record.stage);
    memset(d, 0, n);
    if (stageItem) {
        d[0] = '#';
        strncpy(d + 1, stageItem, n - 2);
    } else if (stageName) {
        strncpy_P(d, (PGM_P)stageName, n - 1);
    }
    d[n - 1] = 0;
}

static uint32_t recordCheck(const RtcRecord& r) {
    return hashFNV1a((const char*)&r, sizeof(r) - sizeof(r.check));
}

static void saveRecord() {
    record.magic = RTC_MAGIC;
    record.check = recordCheck(record);
#ifdef ESP8266
    ESP.rtcUserMemoryWrite(RTC_OFFSET, (uint32_t*)&record, sizeof(record));
#else
    rtcMemory = record;
#endif
}

static bool loadRecord() {
#ifdef ESP8266
    if (!ESP.rtcUserMemoryRead(RTC_OFFSET, (uint32_t*)&record, sizeof(record))) return false;
#else
    record = rtcMemory;
#endif
    return record.magic == RTC_MAGIC && record.check == recordCheck(record);
}

// Включение питания, кнопка Reset и выход из сна - не сбои
static bool startedAfterFailure() {
#ifdef ESP8266
    uint32_t reason = ESP.getResetInfoPtr()->reason;
    return reason != REASON_DEFAULT_RST && reason != REASON_EXT_SYS_RST && reason != REASON_DEEP_SLEEP_AWAKE;
#else
    esp_reset_reason_t reason = esp_reset_reason();
    return reason == ESP_RST_SW || reason == ESP_RST_PANIC || reason == ESP_RST_INT_WDT || reason == ESP_RST_TASK_WDT || reason == ESP_RST_WDT;
#endif
}

#ifdef ESP8266
// Ядро перезагружает плату, только если программа не отдаёт управление системе. Цикл, который ждёт ответа и при этом
// вызывает yield(), может ждать вечно, а реле в это время никто не управляет
#define LOOP_WATCH_STEP_S 10
static Ticker loopWatch;
static volatile uint8_t loopSilent = 0;

static void onLoopWatch() {
    if (++loopSilent < LOOP_WATCH_S / LOOP_WATCH_STEP_S) return;
    stageSave();
    record.flags = RTC_WATCH;
    saveRecord();
    ESP.restart();
}
extern "C" {
extern char _irom0_text_start, _irom0_text_end, _text_start, _text_end;
extern void* umm_last_fail_alloc_addr;
extern int umm_last_fail_alloc_size;
}

// Похоже ли число из стека на адрес возврата: перед ним в программе должна стоять команда вызова (call0 или callx0).
// Иначе в журнал попали бы и случайные числа
static bool isReturnAddress(uint32_t a) {
    bool flash = a >= (uint32_t)&_irom0_text_start + 3 && a < (uint32_t)&_irom0_text_end;
    bool iram = a >= (uint32_t)&_text_start + 3 && a < (uint32_t)&_text_end;
    if (!flash && !iram) return false;
    uint8_t op = pgm_read_byte((const void*)(a - 3));
    if ((op & 0x3F) == 0x05) return true;
    return op == 0xC0 && (pgm_read_byte((const void*)(a - 2)) & 0xF0) == 0 && pgm_read_byte((const void*)(a - 1)) == 0;
}

static void saveCalls(uint32_t from, uint32_t to) {
    uint8_t n = 0;
    for (uint32_t p = from & ~3UL; p < to && n < SAFE_CRASH_CALLS; p += 4) {
        uint32_t a = *(const uint32_t*)p;
        if (isReturnAddress(a) && (!n || record.calls[n - 1] != a)) record.calls[n++] = a;
    }
}

// Ядро вызывает это при исключении и срабатывании программного сторожа, перед перезагрузкой.
// Память RTC переживёт перезагрузку: при следующем запуске системный журнал напишет, чем плата была занята
extern "C" void custom_crash_callback(struct rst_info* info, uint32_t stack, uint32_t stackEnd) {
    stageSave();
    uint32_t uptime = millis() / 1000;
    if (record.time && uptime > record.uptime) record.time += uptime - record.uptime;  // долгая операция: часы отстали бы на всё её время
    record.uptime = uptime;
    record.crash = info->reason ? info->reason : 0x7F;
    if (stackEnd == 0x3fffffb0) record.crash |= CRASH_BACKGROUND;
    record.crashHeap = ESP.getFreeHeap();
    record.failSize = umm_last_fail_alloc_size;
    record.failAddr = (uint32_t)umm_last_fail_alloc_addr;
    memset(record.calls, 0, sizeof(record.calls));
    saveRecord();  // если стек испорчен и разбор его сорвётся, остальное уже сохранено
    // При исключении ядро кладёт регистры в стек перед этим местом, 0x100 байт. Среди них адрес возврата из функции,
    // в которой случился сбой: сама она могла его в стек не записать
    saveCalls(info->reason == REASON_EXCEPTION_RST ? stack - 0x100 : stack, stackEnd);
    saveRecord();
}
#endif

void safeStartInit() {
    prev.known = loadRecord();
    if (!prev.known) memset(&record, 0, sizeof(record));
    uint32_t flags = record.flags;
    prev.planned = flags & RTC_PLANNED;
    prev.watch = flags & RTC_WATCH;
    prev.retry = flags & RTC_RETRY;
    prev.uptime = record.uptime;
    prev.heapMin = record.heapMin;
    memcpy(prev.stage, record.stage, sizeof(prev.stage));
    prev.stage[sizeof(prev.stage) - 1] = 0;
    prev.crash = record.crash & ~CRASH_BACKGROUND;
    prev.background = record.crash & CRASH_BACKGROUND;
    memcpy(prev.calls, record.calls, sizeof(prev.calls));
    prev.crashHeap = record.crashHeap;
    prev.failSize = record.failSize;
    prev.failAddr = record.failAddr;
    record.crash = record.crashHeap = record.failSize = record.failAddr = 0;
    memset(record.calls, 0, sizeof(record.calls));
    record.uptime = 0;
    record.heapMin = 0;
    memset(record.stage, 0, sizeof(record.stage));
    restartedByWatch = flags & RTC_WATCH;
    if (flags & RTC_RETRY) {
        record.failures = SAFE_START_FAILURES - 1;
    } else if ((flags & RTC_PLANNED) || !startedAfterFailure()) {
        record.failures = 0;
    } else {
        record.failures++;
    }
    record.flags = 0;
    prev.failures = record.failures;
    safeMode = record.failures >= SAFE_START_FAILURES;
    if (record.time > MIN_DATETIME) {
        timeval tv{(time_t)record.time + 1, 0};
        settimeofday(&tv, nullptr);
        clockRestored = true;
    }
    saveRecord();
#ifdef ESP8266
    loopWatch.attach(LOOP_WATCH_STEP_S, onLoopWatch);
#endif
    if (safeMode) SerialPrint("E", F("CORE"), F("SAFE START: configuration and scenario are not loaded"));
}

bool safeStartActive() { return safeMode; }

static unsigned long usedAt = 0;
void safeStartInUse() { usedAt = millis(); }

void safeStartConfigured() {
    // если новая конфигурация тоже роняет плату, счётчик сбоев продолжит расти с прежнего значения
    if (safeMode) jsonWriteInt(errorsHeapJson, F("safe"), 0);
    safeMode = false;
    startedWell = false;
    workingSince = millis();
}

void longWork() {
#ifdef ESP8266
    loopSilent = 0;
#elif !defined(esp32c6_4mb) && !defined(esp32c6_8mb)
    esp_task_wdt_reset();
#endif
}

void safeStartLoop() {
#ifdef ESP8266
    loopSilent = 0;
#endif
    static unsigned long last = 0;
    unsigned long now = millis();
    if (now - last < 1000) return;
    last = now;

    record.time = isTimeSynch ? getSystemTime() : 0;
    record.uptime = now / 1000;
    record.heapMin = heapStatMinValue();
    if (!safeMode && !startedWell && now - workingSince >= SAFE_START_OK_MS) {
        startedWell = true;
        record.failures = 0;
    }
    saveRecord();

    if (safeMode && now >= SAFE_START_RETRY_MS && ((!getNumWSClients() && now - usedAt >= SAFE_START_RETRY_MS / 2) || now >= SAFE_START_RETRY_MAX_MS)) {
        record.flags = RTC_RETRY;
        saveRecord();
        ESP.restart();
    }
}

void safeStartSleep(uint32_t seconds) {
    record.time = isTimeSynch ? getSystemTime() + seconds : 0;
    record.flags = RTC_PLANNED;
    saveRecord();
}

void plannedRestart() {
    record.time = isTimeSynch ? getSystemTime() : 0;
    record.flags = RTC_PLANNED;
    saveRecord();
    ESP.restart();
}

bool timeRestored() { return clockRestored; }
const SafePrev& safeStartPrev() { return prev; }

// В безопасном режиме конфигурация не загружается, и выходами никто не управляет: вентилятор конденсатора стоял бы.
// Настройка safePins вида "12=1, 13=0" задаёт уровни выводов на это время. Например, 12=1 держит открытым
// оптосимистор вентилятора, то есть полная скорость
void safeStartOutputs() {
    String list = jsonReadStr(settingsFlashJson, F("safePins"));
    list.replace(';', ',');
    list.replace(' ', ',');
    int from = 0;
    while (from < (int)list.length()) {
        int to = list.indexOf(',', from);
        if (to < 0) to = list.length();
        String one = list.substring(from, to);
        from = to + 1;
        int eq = one.indexOf('=');
        if (eq <= 0) continue;
        int pin = one.substring(0, eq).toInt();
        int level = one.substring(eq + 1).toInt() ? HIGH : LOW;
#ifdef ESP8266
        bool ok = pin >= 0 && pin <= 16 && (pin < 6 || pin > 11);  // 6-11 - выводы flash
#else
        bool ok = pin >= 0 && pin < 40 && (pin < 6 || pin > 11);
#endif
        if (!ok) {
            SerialPrint("E", F("SafeStart"), String(F("safePins: вывод ")) + pin + F(" нельзя использовать"));
            continue;
        }
        digitalWrite(pin, level);  // уровень до включения выхода, чтобы не было короткого импульса
        pinMode(pin, OUTPUT);
        digitalWrite(pin, level);
        SerialPrint("I", F("SafeStart"), String(F("вывод ")) + pin + F(" = ") + (level == HIGH ? 1 : 0));
    }
}

String restartReason() {
    if (restartedByWatch) return String(F("сторож: основной цикл остановился на ")) + String(LOOP_WATCH_S) + F(" с");
    return ESP_getResetReason();
}

#else  // платы без такой памяти
void safeStartInit() {}
bool safeStartActive() { return false; }
void safeStartConfigured() {}
void safeStartInUse() {}
void safeStartLoop() {}
void safeStartSleep(uint32_t seconds) {}
void longWork() {}
void plannedRestart() { ESP.restart(); }
bool timeRestored() { return false; }
String restartReason() { return ESP_getResetReason(); }
void safeStartOutputs() {}
void loopStage(const __FlashStringHelper* name) {}
void loopStageItem(const char* id) {}
const SafePrev& safeStartPrev() {
    static SafePrev none;
    return none;
}
#endif
