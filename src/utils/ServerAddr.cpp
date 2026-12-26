#include "utils/ServerAddr.h"
#include "Global.h"

#if defined(ESP8266) || defined(ESP32)

struct KnownServer {
    uint32_t hash = 0;
    uint32_t ip = 0;
    unsigned long failedAt = 0;
    bool failed = false;  // последний запрос к DNS не удался
};
static KnownServer known[3];
static uint8_t nextSlot = 0;

static KnownServer* findKnown(uint32_t hash) {
    for (auto& one : known)
        if (one.ip && one.hash == hash) return &one;
    return nullptr;
}

bool findServer(const String& host, IPAddress& ip, uint32_t timeoutMs, String& note) {
    note = "";
    if (host == "") return false;
    if (ip.fromString(host)) return true;

    uint32_t hash = hashFNV1a(host);
    KnownServer* old = findKnown(hash);
    if (old && old->failed && millis() - old->failedAt < SERVER_DNS_PAUSE_MS) {
        ip = IPAddress(old->ip);
        note = String(F("DNS недавно не ответил, взят прежний адрес ")) + ip.toString();
        return true;
    }

    unsigned long started = millis();
#ifdef ESP8266
    bool found = WiFi.hostByName(host.c_str(), ip, timeoutMs);
#else
    bool found = WiFi.hostByName(host.c_str(), ip);
#endif
    uint32_t raw = ip;
    unsigned long spent = millis() - started;
    if (found && raw != 0 && raw != 0xFFFFFFFF) {
        if (!old) {
            old = &known[nextSlot];
            nextSlot = (nextSlot + 1) % (sizeof(known) / sizeof(known[0]));
        }
        old->hash = hash;
        old->ip = raw;
        old->failed = false;
        note = String(F("DNS: ")) + ip.toString() + ", " + String(spent) + F(" мс");
        return true;
    }

    note = String(F("DNS ")) + WiFi.dnsIP().toString() + F(" не нашёл адрес сервера за ") + String(spent) + F(" мс");
    if (!old) return false;
    old->failed = true;
    old->failedAt = millis();
    ip = IPAddress(old->ip);
    note += F(", взят прежний адрес ");
    note += ip.toString();
    return true;
}

#else

bool findServer(const String& host, IPAddress& ip, uint32_t timeoutMs, String& note) {
    note = "";
    return ip.fromString(host);
}

#endif
