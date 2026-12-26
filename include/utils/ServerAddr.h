#pragma once
#include <Arduino.h>
#include <IPAddress.h>

// Адрес сервера по имени. Если DNS не ответил, берётся прошлый удачный адрес: он у MQTT и у моста Telegram общий,
// когда сервер один. Без этого тревога не уходила, хотя сервер был доступен. Адреса лежат и во flash (/servers.txt),
// чтобы пережить перезагрузку; файл переписывается, только когда адрес сменился.
// Пока есть прошлый адрес, DNS после неудачи спрашиваем не чаще SERVER_DNS_PAUSE_MS: ожидание останавливает цикл.
// note - что произошло: для журнала. false - адрес неизвестен
#define SERVER_DNS_PAUSE_MS (5UL * 60 * 1000)
#define SERVER_DNS_LOG_MS (60UL * 60 * 1000)  // об отказе DNS в системный журнал не чаще раза в час

bool findServer(const String& host, IPAddress& ip, uint32_t timeoutMs, String& note);

// Имя или адрес сервера для журнала, не полностью: журналы пересылают и показывают на снимках
String hideServer(const String& host);
