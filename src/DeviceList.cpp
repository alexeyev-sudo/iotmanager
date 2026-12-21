#include "DeviceList.h"
#include "utils/LoopStat.h"

const String getThisDevice() {
    String thisDevice = "{}";
    // jsonWriteStr_(thisDevice, F("devicelist_"), "");                            // метка для парсинга - она не нужна теперь
    jsonWriteStr_(thisDevice, F("wg"), jsonReadStr(settingsFlashJson, F("wg")));  // рабочая группа
    jsonWriteStr_(thisDevice, F("ip"), jsonReadStr(settingsFlashJson, F("ip")));
    jsonWriteStr_(thisDevice, F("id"), jsonReadStr(settingsFlashJson, F("id")));
    jsonWriteStr_(thisDevice, F("name"), jsonReadStr(settingsFlashJson, F("name")));
    // приложение svelte хранит свой список и в нем поддерживает корректные статусы, а при получении этого списка
    // лишь изменяет в своем те элементы массива которые добавились новые, не трогая остальные
    jsonWriteBool_(thisDevice, F("status"), false);
    jsonWriteInt_(thisDevice, F("fv"), FIRMWARE_VERSION);
    thisDevice = "[" + thisDevice + "]";
    return thisDevice;
}

void addThisDeviceToList() {
    if (sysConfig.udps != 0) {
        // если включен автопоиск то записываем это устройство в оперативную память
        devListHeapJson = getThisDevice();
    } else {
        // если выключен автопоиск то записываем это устройство в флешь память
        // если файла не было никогда
        // "failed" бывает и при нехватке памяти, тогда существующий список затёрся бы одним этим устройством
        if (!FileFS.exists(filepath(F("/devlist.json")))) {
            writeFile(F("/devlist.json"), getThisDevice());
        } else {
            // если файл был то перепишем в нем первое устройство - to do
        }
    }

    SerialPrint("i", F("List"), F("This dev added to list"));
}

#ifdef UDP_ENABLED
AsyncUDP asyncUdp;

#define UDP_PACKET_MAX 600
#define UDP_LIST_MAX 3500  // больше список не растим
static volatile bool udpPacketReady = false;
static char* udpPacket = nullptr;

// Сведения об устройстве, которое прислало о себе пакет, попадают в список
void udpLoop() {
    if (!udpPacketReady) return;
    String data = udpPacket;
    free(udpPacket);
    udpPacket = nullptr;
    udpPacketReady = false;
    if (sysConfig.udps == 0) {
        devListHeapJson = "";
        return;
    }
    data.replace("[", "");
    data.replace("]", "");
    String remoteWorkgroup;
    if (!jsonRead(data, F("wg"), remoteWorkgroup)) {  // проверяем, что это json, и заодно узнаём рабочую группу
        SerialPrint("E", F("UDP"), F("Udp packet invalid"));
        return;
    }
    if (remoteWorkgroup == jsonReadStr(settingsFlashJson, F("wg"))) jsonMergeArrays(devListHeapJson, data);
}

void udpListningInit() {
#if defined(LIBRETINY)
    if (asyncUdp.listenMulticast(IPAddress(239, 255, 255, 255), 4210 , WiFi.localIP() ))  {
#else
    if (asyncUdp.listenMulticast(IPAddress(239, 255, 255, 255), 4210))  {
#endif
        // Здесь пакет только запоминаем. Этот код вызывает сама система, в том числе посреди ожидания в другом месте
        // программы, и разбирать json в нём нельзя: он читал бы и менял строки, с которыми та в этот момент работает
        asyncUdp.onPacket([](AsyncUDPPacket packet) {
            if (udpPacketReady || packet.length() > UDP_PACKET_MAX) return;  // прошлый ещё не разобран, устройство повторит
            char* data = (char*)malloc(packet.length() + 1);
            if (!data) return;
            memcpy(data, packet.data(), packet.length());
            data[packet.length()] = 0;
            udpPacket = data;
            udpPacketReady = true;
        });
    }

    SerialPrint("i", F("UDP"), F("Udp listning inited"));
}

void udpBroadcastInit() {
    // будем отправлять каждые 60 секунд презентацию данного устройства
    ts.add(
        UDPt, 60000, [&](void*) {  // UDPP
            LoopStatScope mark(F("рассылка UDP"));
            if (isNetworkActive()) {
                SerialPrint("i", F("UDP"), F("Broadcast device presentation"));
                asyncUdp.broadcastTo(getThisDevice().c_str(), 4210);
                // asyncUdp.broadcast("test");
                // asyncUdp.print("Hello Server!");
            }
        },
        nullptr, true);

    SerialPrint("i", F("UDP"), F("Udp broadcast inited"));
}

// Чтение строки по частям: deserializeJson() останавливается сразу после объекта, и мы узнаём, где он закончился
struct TextReader {
    const char* text;
    size_t pos;
    int read() {
        char c = text[pos];
        if (!c) return -1;
        pos++;
        return (uint8_t)c;
    }
    size_t readBytes(char* buffer, size_t length) {
        size_t n = 0;
        int c;
        while (n < length && (c = read()) >= 0) buffer[n++] = c;
        return n;
    }
};

// Добавить в список устройство или заменить в нём сведения о нём. Устройство узнаём по id: адрес роутер может поменять.
// При любой ошибке остаётся прежний список
void jsonMergeArrays(String& existJson, String& incJson) {
    String id = jsonReadStr(incJson, F("id"));
    String ip = jsonReadStr(incJson, F("ip"));
    if (id == "" || id == "null") return;

    StaticJsonDocument<48> filter;
    filter["id"] = true;
    filter["ip"] = true;

    String list;
    if (!list.reserve(existJson.length() + incJson.length() + 3)) return;
    list = "[";
    bool found = false;
    TextReader reader = {existJson.c_str(), 0};
    while (reader.text[reader.pos]) {
        if (reader.text[reader.pos] != '{') {
            reader.pos++;
            continue;
        }
        size_t start = reader.pos;
        StaticJsonDocument<256> doc;
        if (deserializeJson(doc, reader, DeserializationOption::Filter(filter))) return;
        bool same = doc["id"] == id || doc["ip"] == ip;
        if (same && found) continue;  // раньше одно устройство могло попасть в список дважды
        if (list.length() > 1) list += ',';
        if (same) list += incJson;
        else list += existJson.substring(start, reader.pos);
        found = found || same;
    }
    if (!found) {
        if (list.length() + incJson.length() > UDP_LIST_MAX) return;
        if (list.length() > 1) list += ',';
        list += incJson;
    }
    list += ']';
    existJson = std::move(list);
}
#endif
