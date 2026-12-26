#pragma once
#include <Arduino.h>
#include <IPAddress.h>

// Адрес сервера по имени. Если DNS не ответил, берётся прошлый удачный адрес: он у MQTT и у моста Telegram общий,
// когда сервер один. Без этого тревога не уходила, хотя сервер был доступен.
// Пока есть прошлый адрес, DNS после неудачи спрашиваем не чаще SERVER_DNS_PAUSE_MS: ожидание останавливает цикл.
// note - что произошло: для журнала. false - адрес неизвестен
#define SERVER_DNS_PAUSE_MS (5UL * 60 * 1000)

bool findServer(const String& host, IPAddress& ip, uint32_t timeoutMs, String& note);
