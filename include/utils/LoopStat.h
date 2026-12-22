#pragma once
#include <Arduino.h>

class IoTItem;

// Замер самой долгой остановки основного цикла и наименьшего остатка памяти

void loopStatBegin();                               // начало loop()
void loopStatPart(const __FlashStringHelper* name);  // закончился участок цикла с этим названием
void loopStatPart(IoTItem* item);
void loopStatEnd();                                 // конец loop()
void heapStat();                                    // запомнить остаток памяти, если он наименьший
void heapStat(const __FlashStringHelper* group, const String& name);  // то же и записать, чем плата была занята
uint32_t heapStatStep();  // то же, и вернуть наименьший остаток с прошлого вызова heapStat...(): память по шагам

String loopStatMinute();  // наибольшая задержка с прошлого вызова
String loopStatMax();     // наибольшая задержка за время работы, без первой минуты
String heapStatMin();     // наименьший остаток памяти, чем плата была занята и когда
uint32_t heapStatMinValue();  // то же числом, байт

void loopStatSinceReset();  // начать отдельный отсчёт самого долгого участка, например с подключения к MQTT
String loopStatSince();     // самый долгий участок с loopStatSinceReset()
bool loopStatSlowTake(unsigned long& ms, String& name);  // участок дольше DIAG_SLOW_MS, если был: сколько и какой, и забыть его
String loopStatText(unsigned long ms, const String& name);  // "1234 мс (name)"

// Отметка в конце задачи: участок от прошлой отметки до выхода из функции получает это название при любом return.
// LoopStatScope mark(F("часы")); в начале функции
struct LoopStatScope {
    const __FlashStringHelper* name;
    explicit LoopStatScope(const __FlashStringHelper* n) : name(n) {}
    ~LoopStatScope() { loopStatPart(name); }
};
