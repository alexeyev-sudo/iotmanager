#include "utils/LoopStat.h"
#include "Global.h"
#include "classes/IoTItem.h"
#include "Const.h"
#ifdef UMM_STATS_FULL
#include <umm_malloc/umm_malloc.h>
#endif

static unsigned long loopStart = 0;
static unsigned long partStart = 0;
static unsigned long partMax = 0;
static String partName;

static unsigned long minuteMax = 0;
static String minuteName;
static unsigned long totalMax = 0;
static String totalName;

static uint32_t heapMin = 0xFFFFFFFF;
static bool heapMinNew = false;  // минимум только что обновился, чем плата была занята - ещё не записано
static unsigned long heapMinAt = 0;
static String heapMinName;

static void heapStatWho(const String& name) {
    if (!heapMinNew) return;
    heapMinNew = false;
    heapMinName = name;
}

// короткие участки не запоминаем, чтобы замер сам не тратил время на строки
#define LOOP_STAT_MIN_MS 5

void loopStatBegin() {
    loopStart = partStart = millis();
    partMax = 0;
}

static unsigned long sinceMax = 0;  // самый долгий участок с loopStatSinceReset()
static String sinceName;
static unsigned long slowMs = 0;  // участок дольше DIAG_SLOW_MS, ещё не записанный в журнал
static String slowName;

// участок закончился: запоминаем, если он самый долгий в этом цикле, с отдельного отсчёта или очень долгий
template <typename Name>
static void partDone(Name name) {
    unsigned long now = millis();
    unsigned long spent = now - partStart;
    partStart = now;
    if (spent < LOOP_STAT_MIN_MS) return;
    if (spent > partMax) {
        partMax = spent;
        partName = name;
    }
    if (spent > sinceMax) {
        sinceMax = spent;
        sinceName = name;
    }
#if DIAG_SYSLOG
    // первая минута - подключение к сети и загрузка, там долгие участки обычны
    if (spent >= DIAG_SLOW_MS && spent > slowMs && now > 60000UL) {
        slowMs = spent;
        slowName = name;
    }
#endif
}

void loopStatPart(const __FlashStringHelper* name) {
    heapStat();
    if (heapMinNew) heapStatWho(name);
    partDone(name);
}

void loopStatPart(IoTItem* item) {
    heapStat();
    if (heapMinNew) heapStatWho(item->getID());
    partDone(item->getID());
}

void loopStatEnd() {
    heapStat();
    if (heapMinNew) heapStatWho("");
    unsigned long now = millis();
    unsigned long spent = now - loopStart;
    if (spent <= minuteMax) return;
    minuteMax = spent;
    if (partMax)
        minuteName = partName;
    else
        minuteName = "";
    // первая минута - подключение к сети и загрузка, в общий итог не входит
    if (now > 60000UL && spent > totalMax) {
        totalMax = spent;
        totalName = minuteName;
    }
}

// Самая малая свободная память с прошлого вызова. Минимум ведёт сама система при каждом выделении,
// поэтому видны и короткие провалы внутри библиотек. Для ESP8266 это включает -DUMM_STATS_FULL в platformio.ini
static uint32_t heapLowest() {
#if defined(UMM_STATS_FULL)
    uint32_t heap = umm_free_heap_size_min();
    umm_free_heap_size_min_reset();
    return heap;
#elif defined(ESP32)
    return ESP.getMinFreeHeap();
#else
    return ESP.getFreeHeap();
#endif
}

uint32_t heapStatStep() {
    uint32_t heap = heapLowest();
    if (heap < heapMin) {
        heapMin = heap;
        heapMinAt = millis();
        heapMinNew = true;
    }
#if !defined(UMM_STATS_FULL) && defined(ESP32)
    return ESP.getFreeHeap();  // здесь минимум ведётся с запуска и не сбрасывается, по шагам видно только текущее
#else
    return heap;
#endif
}

void heapStat() { heapStatStep(); }

void heapStat(const __FlashStringHelper* group, const String& name) {
    heapStat();
    if (heapMinNew) heapStatWho(String(group) + name);
}

static String statText(unsigned long ms, const String& name) {
    String text = String(ms);
    text += F(" мс");
    if (name.length()) {
        text += F(" (");
        text += name;
        text += ')';
    }
    return text;
}

String loopStatMinute() {
    String text = statText(minuteMax, minuteName);
    minuteMax = 0;
    minuteName = "";
    return text;
}

String loopStatMax() { return statText(totalMax, totalName); }

void loopStatSinceReset() {
    sinceMax = 0;
    sinceName = String();
}

String loopStatSince() { return statText(sinceMax, sinceName); }

String loopStatText(unsigned long ms, const String& name) { return statText(ms, name); }

bool loopStatSlowTake(unsigned long& ms, String& name) {
    if (!slowMs) return false;
    ms = slowMs;
    name = slowName;
    slowMs = 0;
    slowName = String();
    return true;
}

uint32_t heapStatMinValue() { return heapMin; }

String heapStatMin() {
    String text = prettyBytes(heapMin);
    text += F(" (");
    if (heapMinName.length()) {
        text += heapMinName;
        text += F(", ");
    }
    text += F("через ");
    text += prettyMillis(heapMinAt);
    text += F(" после запуска)");
    return text;
}
