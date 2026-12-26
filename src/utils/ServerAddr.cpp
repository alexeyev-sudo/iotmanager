#include "utils/ServerAddr.h"
#include "Global.h"
#include "utils/SysLog.h"

#define SERVERS_FILE "servers.txt"  // строки "хеш имени, пробел, адрес числом": самого имени в файле нет

String hideServer(const String& host) {
    IPAddress ip;
    if (ip.fromString(host)) return String((int)ip[0]) + F(".*.*.") + String((int)ip[3]);
    return host.substring(0, 3) + F("***");
}

#if defined(ESP8266) || defined(ESP32)

struct KnownServer {
    uint32_t hash = 0;
    uint32_t ip = 0;
    unsigned long failedAt = 0;
    bool failed = false;  // последний запрос к DNS не удался
};
#define SERVERS_MAX 3
static KnownServer known[SERVERS_MAX];
static uint8_t nextSlot = 0;

static void loadKnown() {
    static bool loaded = false;
    if (loaded) return;
    loaded = true;
    if (!FileFS.exists(filepath(F(SERVERS_FILE)))) return;
    String text = readFile(F(SERVERS_FILE), 200);
    const char* at = text.c_str();
    char* end;
    for (uint8_t i = 0; i < SERVERS_MAX; i++) {
        uint32_t hash = strtoul(at, &end, 10);
        if (end == at || *end != ' ') return;
        at = end + 1;
        uint32_t ip = strtoul(at, &end, 10);
        if (end == at || !ip) return;
        known[i].hash = hash;
        known[i].ip = ip;
        nextSlot = (i + 1) % SERVERS_MAX;
        at = end;
    }
}

static void saveKnown() {
    String text;
    for (auto& one : known) {
        if (!one.ip) continue;
        text += String((unsigned long)one.hash);
        text += ' ';
        text += String((unsigned long)one.ip);
        text += '\n';
    }
    writeFile(F(SERVERS_FILE), text);
}

static KnownServer* findKnown(uint32_t hash) {
    loadKnown();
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
        note = String(F("DNS недавно не ответил, взят прежний адрес ")) + hideServer(ip.toString());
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
            nextSlot = (nextSlot + 1) % SERVERS_MAX;
        }
        bool changed = old->hash != hash || old->ip != raw;
        old->hash = hash;
        old->ip = raw;
        old->failed = false;
        if (changed) saveKnown();
        note = String(F("DNS: ")) + hideServer(ip.toString()) + ", " + String(spent) + F(" мс");
        return true;
    }

    note = String(F("DNS ")) + WiFi.dnsIP().toString() + F(" не нашёл адрес сервера за ") + String(spent) + F(" мс");
    if (old) {
        old->failed = true;
        old->failedAt = millis();
        ip = IPAddress(old->ip);
        note += F(", взят прежний адрес ");
        note += hideServer(ip.toString());
    }
    static unsigned long loggedAt = 0;
    if (!loggedAt || millis() - loggedAt >= SERVER_DNS_LOG_MS) {
        loggedAt = millis();
        if (!loggedAt) loggedAt = 1;
        sysLog(note);
    }
    return old != nullptr;
}

#else

bool findServer(const String& host, IPAddress& ip, uint32_t timeoutMs, String& note) {
    note = "";
    return ip.fromString(host);
}

#endif
