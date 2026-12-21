// Отправка данных страницам по WebSocket.
//
// Плата не ждёт клиента. Всё, что не помещается в буфер его соединения прямо сейчас, встаёт в очередь этого клиента и
// уходит частями, по одному кадру за проход loop() (wsSendLoop). Если связь плохая, страница просто получит данные позже,
// а реле, датчики, сценарии и остальные страницы продолжают работать.
//
// Изменения значений для медленного клиента не копятся: запоминаем только, какие элементы изменились, и отправляем
// их последние значения, когда в буфере соединения появится место.

#include "WsServer.h"
#ifdef STANDARD_WEB_SOCKETS
#include <new>
#ifdef ESP8266
#include <lwip/opt.h>
#endif

#define WS_HEADER_RESERVE 14  // столько места перед данными библиотека просит под заголовок кадра
#define WS_FRAME_HEADER 4     // сам заголовок кадра
#define WS_PREFIX 12          // "params|0012|" перед данными
#ifdef ESP8266
#define WS_ROOM_MAX (TCP_SND_BUF - WS_FRAME_HEADER)
#else
#define WS_ROOM_MAX WEB_SOCKETS_FRAME_SIZE  // здесь о свободном месте в буфере соединения узнать нельзя
#endif
#define WS_ROOM_MIN 256          // меньшими частями не отправляем, ждём, пока клиент подтвердит полученное
#define WS_PENDING_MAX 4         // столько кадров может быть в пути: очередь lwIP ограничена не только байтами
#define WS_PARAMS_SIZE 1000      // значения элементов собираются в сообщения такого размера
#define WS_QUEUE_MAX 12          // заданий в очереди одного клиента
#define WS_MEMORY_RESERVE 8000U  // если памяти меньше, очередь не растим, а ждём её отправки
#define WS_STUCK_MS 2000UL       // сколько ждём клиента, когда без ожидания не обойтись
// Сколько всего плата может ждать страницы за WS_DRAIN_WINDOW_MS, все ожидания вместе. Всё это время плата стоит:
// не работают MQTT, сценарии и опрос датчиков. Раньше было 10 с на каждое ожидание, и три сообщения сводки подряд
// к медленной странице останавливали плату почти на 30 с, а брокер за это время разрывал MQTT.
// Страница, которая не успевает, отключается и подключится заново сама
#define WS_DRAIN_MS 3000UL
#define WS_DRAIN_WINDOW_MS 20000UL

struct WsJob {
    enum Kind : uint8_t {
        TEXT_MSG,    // короткий текстовый ответ
        FILE_MSG,    // файл
        SHARED_MSG,  // общая строка (настройки, ошибки...), копия делается в момент отправки
        DATA_MSG,    // готовые данные
        PARAMS_MSG   // значения всех элементов
    };
    Kind kind;
    char header[7];
    String text;  // TEXT_MSG и DATA_MSG - само сообщение, FILE_MSG - json перед содержимым файла
    String path;
};

struct WsQueue {
    std::list<WsJob> jobs;
    bool started = false;  // часть первого задания уже отправлена
    File file;
    String data;
    size_t pos = 0;   // сколько байт data отправлено
    size_t item = 0;  // с какого элемента продолжать PARAMS_MSG
};

static WsQueue* wsQueue[WEBSOCKETS_CLIENT_MAX] = {nullptr};
static uint8_t wsPending[WEBSOCKETS_CLIENT_MAX] = {0};  // кадров отправлено с тех пор, как буфер соединения был пуст
static std::vector<uint32_t> wsChanged[WEBSOCKETS_CLIENT_MAX];  // хэши ID элементов, новые значения которых клиенту ещё не ушли

extern void wsClientAlive(uint8_t num);

static bool wsReady(uint8_t num) {
    if (num >= WEBSOCKETS_CLIENT_MAX) return false;
#ifdef LIBRETINY
    return standWebSocket.clientIsConnected(num);
#else
    return standWebSocket.clientIsReady(num);
#endif
}

void disconnectWSClient(uint8_t num) {
#ifdef LIBRETINY
    standWebSocket.disconnect(num);
#else
    standWebSocket.dropClient(num);
#endif
    Serial.printf_P(PSTR("[WS] Client %u -disconnected\n"), num);
}

// Сколько байт можно отдать клиенту, не останавливая плату
static size_t wsRoom(uint8_t num) {
#ifdef ESP8266
    size_t room = standWebSocket.availableForWrite(num);
    if (room >= TCP_SND_BUF) {
        if (wsPending[num]) wsClientAlive(num);  // подтвердил всё, что ему отправили, значит, он на связи
        wsPending[num] = 0;
    }
    if (wsPending[num] >= WS_PENDING_MAX || room <= WS_FRAME_HEADER) return 0;
    return room - WS_FRAME_HEADER;
#else
    return WS_ROOM_MAX;
#endif
}

static void wsCount(uint8_t num) {
#ifdef ESP8266
    if (wsPending[num] < 255)
#endif
        wsPending[num]++;  // на других платах это просто счётчик, по нему видно, что кадр ушёл
}

// Клиент подключился или отключился: всё, что предназначалось прежнему, забываем
void wsSenderReset(uint8_t num) {
    if (num >= WEBSOCKETS_CLIENT_MAX) return;
    delete wsQueue[num];
    wsQueue[num] = nullptr;
    wsPending[num] = 0;
    std::vector<uint32_t>().swap(wsChanged[num]);
}

void wsSendPing(uint8_t num) {
    if (!wsReady(num) || !wsRoom(num)) return;
    standWebSocket.sendPing(num);
    wsCount(num);
}

static String* sharedString(const char* header) {
    if (!strcmp(header, "errors")) return &errorsHeapJson;
    if (!strcmp(header, "settin")) return &settingsFlashJson;
    if (!strcmp(header, "ssidli")) return &ssidListHeapJson;
    if (!strcmp(header, "devlis")) return &devListHeapJson;
    return nullptr;
}

// ---------------------------------------------------------------------------
// Выполнение заданий. Каждая функция отправляет не больше одного кадра
// и возвращает true, когда задание закончено
// ---------------------------------------------------------------------------

static bool stepText(uint8_t num, WsQueue& q, size_t room) {
    WsJob& job = q.jobs.front();
    if (job.text.length() > room && room < WS_ROOM_MAX) return false;
    standWebSocket.sendTXT(num, job.text);
    wsCount(num);
    return true;
}

// Файл или строка: "заголовок|длина|json" и данные, разбитые на кадры
static bool stepData(uint8_t num, WsQueue& q, size_t room) {
    if (room < WS_ROOM_MIN) return false;
    WsJob& job = q.jobs.front();
    bool isFile = job.kind == WsJob::FILE_MSG;
    size_t prefix = 0;
    if (!q.started) {
        prefix = WS_PREFIX + (isFile ? job.text.length() : 0);
        if (prefix >= room) return prefix >= WS_ROOM_MAX;
        if (isFile) {
            q.file = FileFS.open(job.path, FILE_READ);
            if (!q.file) Serial.println(String(F("[WS] no file ")) + job.path);
            // пустой сценарий - тоже ответ: без него страница не знает, что он пуст, а не потерялся
            if ((!q.file || !q.file.size()) && strcmp(job.header, "scenar")) return true;
        } else if (job.kind == WsJob::SHARED_MSG) {
            const String* source = sharedString(job.header);
            q.data = *source;
            if (q.data.length() != source->length()) return false;  // на копию не хватило памяти
        } else if (job.text.length()) {  // иначе данные уже забраны, а памяти не хватило на кадр
            q.data = std::move(job.text);
        }
    }
    if (room > WEB_SOCKETS_FRAME_SIZE) room = WEB_SOCKETS_FRAME_SIZE;

    uint8_t* buf = (uint8_t*)malloc(WS_HEADER_RESERVE + room + 1);
    if (!buf) {
        if (!q.started && isFile) q.file.close();
        return false;
    }
    char* out = (char*)buf + WS_HEADER_RESERVE;
    if (prefix) {
        snprintf(out, room + 1, "%s|%04u|", job.header, (unsigned)prefix);
        if (isFile) memcpy(out + WS_PREFIX, job.text.c_str(), job.text.length());
    }
    size_t part = room - prefix;
    bool last;
    if (isFile) {
        int got = q.file ? q.file.read((uint8_t*)out + prefix, part) : 0;
        part = got > 0 ? got : 0;
        last = !part || !q.file.available();
    } else {
        if (part > q.data.length() - q.pos) part = q.data.length() - q.pos;
        memcpy(out + prefix, q.data.c_str() + q.pos, part);
        q.pos += part;
        last = q.pos >= q.data.length();
    }
    heapStat();
    standWebSocket.sendBIN(num, buf, prefix + part, last, q.started, true);
    wsCount(num);
    q.started = true;
    free(buf);
    return last;
}

// JSON-экранирование строки в буфер dst (ёмкость cap). Возвращает длину результата без завершающего нуля;
// длина считается полностью, даже если места не хватило (dst == nullptr - только подсчёт)
static size_t jsonEscapeInto(char* dst, size_t cap, const char* src) {
    size_t n = 0;
    for (; *src; src++) {
        char c = *src;
        char tmp[8];
        const char* rep = nullptr;
        if (c == '"') rep = "\\\"";
        else if (c == '\\') rep = "\\\\";
        else if (c == '\n') rep = "\\n";
        else if (c == '\r') rep = "\\r";
        else if (c == '\t') rep = "\\t";
        else if ((uint8_t)c < 0x20) {
            snprintf(tmp, sizeof(tmp), "\\u%04x", (unsigned)(uint8_t)c);
            rep = tmp;
        }
        size_t l = rep ? strlen(rep) : 1;
        if (dst && n + l <= cap) {
            if (rep) memcpy(dst + n, rep, l);
            else dst[n] = c;
        }
        n += l;
    }
    return n;
}

// Очередная часть значений всех элементов: {"id":"значение",...}
static bool stepParams(uint8_t num, WsQueue& q, size_t room) {
    if (room < WS_PARAMS_SIZE) return false;
    String msg;
    if (!msg.reserve(WS_PARAMS_SIZE)) return false;
    if (!q.item) wsChanged[num].clear();  // сейчас уйдут все значения
    msg = F("params|0012|");
    size_t index = 0;
    for (std::list<IoTItem*>::iterator it = IoTItems.begin(); it != IoTItems.end(); ++it, index++) {
        if (index < q.item) continue;
        q.item = index + 1;
        if (!(*it)->iAmLocal) continue;
        if ((*it)->getSubtype() == "Loging" || (*it)->getSubtype() == "LogingDaily") continue;
        String id = (*it)->getID();
        String value = (*it)->getValue();
        size_t need = jsonEscapeInto(nullptr, 0, id.c_str()) + jsonEscapeInto(nullptr, 0, value.c_str()) + 6;  // ,"id":"value"
        bool empty = msg.length() == WS_PREFIX;
        if (msg.length() + need + 1 > WS_PARAMS_SIZE) {
            if (!empty) {  // остальное - следующим сообщением
                q.item = index;
                break;
            }
            // одно очень длинное значение уходит отдельным сообщением по частям, потом продолжим со следующего элемента
            WsJob job;
            job.kind = WsJob::DATA_MSG;
            strcpy(job.header, "params");
            job.text = "{";
            jsonAppendString(job.text, id);
            job.text += ':';
            jsonAppendString(job.text, value);
            job.text += '}';
            q.jobs.push_front(std::move(job));
            return false;
        }
        msg += empty ? '{' : ',';
        jsonAppendString(msg, id);
        msg += ':';
        jsonAppendString(msg, value);
    }
    if (msg.length() > WS_PREFIX) {
        msg += '}';
        standWebSocket.sendBIN(num, (uint8_t*)msg.c_str(), msg.length());
        wsCount(num);
    }
    return q.item >= IoTItems.size();
}

// Один кадр одному клиенту. Возвращает false, если сейчас отправить ничего нельзя
static bool wsPump(uint8_t num) {
    if (!wsReady(num)) {
        wsSenderReset(num);
        return false;
    }
    size_t room = wsRoom(num);
    if (!room) return false;
    uint8_t pending = wsPending[num];
    // клиент мог отключиться прямо во время отправки, тогда его очередь удаляет wsSenderReset()
    WsQueue* q = wsQueue[num];
    if (!q->jobs.empty()) {
        wsQueue[num] = nullptr;
        bool done;
        switch (q->jobs.front().kind) {
            case WsJob::TEXT_MSG: done = stepText(num, *q, room); break;
            case WsJob::PARAMS_MSG: done = stepParams(num, *q, room); break;
            default: done = stepData(num, *q, room); break;
        }
        if (done) {
            if (q->file) q->file.close();
            if (q->jobs.front().kind == WsJob::PARAMS_MSG) q->item = 0;
            q->jobs.pop_front();
            q->data = String();
            q->pos = 0;
            q->started = false;
        }
        if (!wsReady(num)) {
            delete q;
            wsSenderReset(num);
            return false;
        }
        if (wsQueue[num]) {  // пока собирали значения, кто-то добавил задание
            q->jobs.splice(q->jobs.end(), wsQueue[num]->jobs);
            delete wsQueue[num];
        }
        wsQueue[num] = q;
    }
    if (q->jobs.empty()) {
        delete q;
        wsQueue[num] = nullptr;
    }
    return wsPending[num] != pending;
}

// Отправить сейчас, с ожиданием. Нужно, когда файл path вот-вот изменится (пустой путь - любой) или, без path,
// когда памяти мало: тогда очередь укорачивается до keep заданий
static void wsDrain(uint8_t num, const String* path, size_t keep = 0) {
    static unsigned long windowAt = 0, spent = 0;  // сколько уже ждали в текущем окне WS_DRAIN_WINDOW_MS
    unsigned long start = millis(), moved = start;
    if (start - windowAt > WS_DRAIN_WINDOW_MS) {
        windowAt = start;
        spent = 0;
    }
    unsigned long budget = spent < WS_DRAIN_MS ? WS_DRAIN_MS - spent : 0;
    while (wsQueue[num]) {
        WsQueue& q = *wsQueue[num];
        if (path ? (!q.file || (path->length() && q.jobs.front().path != *path)) : q.jobs.size() <= keep) break;
        if (wsPump(num)) moved = millis();
        if (!wsQueue[num]) break;
        if (millis() - moved > WS_STUCK_MS || millis() - start >= budget) {
            Serial.printf_P(PSTR("[WS] Client %u is too slow, waited %lu ms\n"), num, millis() - start);
            disconnectWSClient(num);
            wsSenderReset(num);
            break;
        }
        delay(1);
    }
    spent += millis() - start;
}

// Вызывается перед записью, заменой или удалением файла. Если он как раз отправляется, остаток уходит сразу, иначе
// страница получила бы начало старого файла и конец нового. Пустой путь - вся файловая система
void wsFileChanging(const String& path) {
    for (uint8_t i = 0; i < WEBSOCKETS_CLIENT_MAX; i++) wsDrain(i, &path);
}

static void wsSendChanged(uint8_t num);

void wsSendLoop() {
    for (uint8_t i = 0; i < WEBSOCKETS_CLIENT_MAX; i++) {
        if (wsQueue[i]) wsPump(i);
        else if (!wsChanged[i].empty()) wsSendChanged(i);
    }
}

// ---------------------------------------------------------------------------
// Постановка в очередь
// ---------------------------------------------------------------------------

static void setHeader(WsJob& job, const char* header) {
    strncpy(job.header, header, sizeof(job.header) - 1);
    job.header[sizeof(job.header) - 1] = 0;
}

// canDrop - сообщение всем страницам (сводка раз в минуту), отставшей странице его можно не отправлять
static void wsPush(uint8_t num, WsJob& job, bool canDrop = false) {
    bool shared = job.kind == WsJob::SHARED_MSG;
    if (shared && wsQueue[num]) {
        WsQueue& q = *wsQueue[num];
        // такое же сообщение ещё ждёт отправки, второе ничего не добавит
        for (std::list<WsJob>::iterator it = q.jobs.begin(); it != q.jobs.end(); ++it) {
            if (it->kind == job.kind && !strcmp(it->header, job.header) && (!q.started || it != q.jobs.begin())) return;
        }
        // Очередь полна - страница отстала, свежая сводка придёт ей в следующий раз
        if (canDrop && q.jobs.size() >= WS_QUEUE_MAX) return;
    }
    // Общая строка (сводка, настройки) копируется только в момент отправки, в очереди она памяти не занимает,
    // поэтому из-за нехватки памяти ради неё не ждём
    bool full = wsQueue[num] && wsQueue[num]->jobs.size() >= WS_QUEUE_MAX;
    if (wsQueue[num] && (full || (!shared && ESP.getFreeHeap() < WS_MEMORY_RESERVE))) {
        wsDrain(num, nullptr, ESP.getFreeHeap() < WS_MEMORY_RESERVE ? 0 : WS_QUEUE_MAX / 2);
        if (!wsReady(num)) return;
    }
    if (!wsQueue[num]) wsQueue[num] = new (std::nothrow) WsQueue();
    if (!wsQueue[num]) {
        Serial.println(F("[WS] no memory for queue"));
        return;
    }
    wsQueue[num]->jobs.push_back(std::move(job));
}

// Отправить сообщение "заголовок|0012|данные" сразу, если клиент свободен и оно помещается в буфер соединения целиком
static bool wsSendNow(uint8_t num, const char* header, const char* data, size_t len) {
    size_t size = WS_PREFIX + len;
    if (wsQueue[num] || wsRoom(num) < size) return false;
    uint8_t small[WS_HEADER_RESERVE + 160];
    uint8_t* buf = WS_HEADER_RESERVE + size <= sizeof(small) ? small : (uint8_t*)malloc(WS_HEADER_RESERVE + size);
    if (!buf) return false;
    memcpy(buf + WS_HEADER_RESERVE, header, 6);
    memcpy(buf + WS_HEADER_RESERVE + 6, "|0012|", 6);
    memcpy(buf + WS_HEADER_RESERVE + WS_PREFIX, data, len);
    heapStat();
    standWebSocket.sendBIN(num, buf, size, true, false, true);
    wsCount(num);
    if (buf != small) free(buf);
    return true;
}

static void wsDeliver(uint8_t num, const char* header, const char* data, size_t len, const String* source, bool broadcast) {
    if (!wsReady(num) || wsSendNow(num, header, data, len)) return;
    if (broadcast && !strcmp(header, "corelg")) return;  // строка журнала, в очередь её не ставим
    WsJob job;
    setHeader(job, header);
    if (source && source == sharedString(header)) {
        job.kind = WsJob::SHARED_MSG;
    } else {
        job.kind = WsJob::DATA_MSG;
        if (ESP.getFreeHeap() < WS_MEMORY_RESERVE + len || !job.text.reserve(len)) {
            wsDrain(num, nullptr);
            if (!job.text.reserve(len)) {
                Serial.println(F("[WS] no memory for message"));
                return;
            }
        }
        job.text.concat(data, len);
    }
    wsPush(num, job, broadcast);
}

static void wsDeliverTo(int client_id, const char* header, const char* data, size_t len, const String* source) {
#ifndef LIBRETINY
    if (!getNumAPClients() && !isNetworkActive()) return;
#endif
    if (strlen(header) != WS_PREFIX - 6) {
        Serial.println(F("[WS] wrong header size"));
        return;
    }
    if (client_id >= 0) {
        wsDeliver(client_id, header, data, len, source, false);
        return;
    }
    for (uint8_t i = 0; i < WEBSOCKETS_CLIENT_MAX; i++) wsDeliver(i, header, data, len, source, true);
}

void sendStringToWs(const String& header, String& payload, int client_id) {
    wsDeliverTo(client_id, header.c_str(), payload.c_str(), payload.length(), &payload);
}

void sendCharsToWs(const char* header, const char* payload, size_t plen, int client_id) {
    wsDeliverTo(client_id, header, payload, plen, nullptr);
}

static String statusJson(const String& topic, const String& value) {
    String json;
    json.reserve(value.length() + mqttRootDevice.length() + topic.length() + 32);
    json += F("{\"status\":");
    jsonAppendString(json, value);
    json += F(",\"topic\":");
    jsonAppendString(json, mqttRootDevice + "/" + topic);
    json += '}';
    return json;
}

// Новое значение элемента - всем открытым страницам
void publishStatusWs(const String& topic, const String& data) {
    String json;
    for (uint8_t i = 0; i < WEBSOCKETS_CLIENT_MAX; i++) {
        if (!wsReady(i)) continue;
        if (!wsQueue[i] && wsChanged[i].empty()) {
            if (!json.length()) json = statusJson(topic, data);
            if (json.length() && wsSendNow(i, "status", json.c_str(), json.length())) continue;
        }
        uint32_t hash = hashFNV1a(topic);
        bool known = false;
        for (size_t k = 0; k < wsChanged[i].size() && !known; k++) known = wsChanged[i][k] == hash;
        if (!known) wsChanged[i].push_back(hash);
    }
}

// Клиент освободился: последнее значение одного из элементов, которые за это время изменились
static void wsSendChanged(uint8_t num) {
    if (!wsReady(num)) {
        wsSenderReset(num);
        return;
    }
    if (!wsRoom(num)) return;
    IoTItem* item = findIoTItem(wsChanged[num].front());
    if (item) {
        String json = statusJson(item->getID(), item->getValue());
        if (!json.length()) return;  // нет памяти, попробуем позже
        if (!wsSendNow(num, "status", json.c_str(), json.length())) {
            if (json.length() + WS_PREFIX <= WS_ROOM_MAX) return;
            WsJob job;  // очень длинное значение, уйдёт частями
            job.kind = WsJob::DATA_MSG;
            setHeader(job, "status");
            job.text = std::move(json);
            wsPush(num, job);
        }
    }
    if (!wsChanged[num].empty()) wsChanged[num].erase(wsChanged[num].begin());
    if (wsChanged[num].empty()) std::vector<uint32_t>().swap(wsChanged[num]);
}

// короткий текстовый ответ. Обгонять данные, которые уже отправляются, ему нельзя
void sendTextToWs(uint8_t num, const __FlashStringHelper* text) {
    if (!wsReady(num)) return;
    String msg = text;
    if (!wsQueue[num] && wsRoom(num) >= msg.length()) {
        standWebSocket.sendTXT(num, msg);
        wsCount(num);
        return;
    }
    WsJob job;
    job.kind = WsJob::TEXT_MSG;
    setHeader(job, "");
    job.text = msg;
    wsPush(num, job);
}

// Значения всех элементов
void sendAllParams(uint8_t num) {
    if (!wsReady(num)) return;
    WsJob job;
    job.kind = WsJob::PARAMS_MSG;
    setHeader(job, "params");
    wsPush(num, job);
}

void sendFileToWsByFrames(const String& filename, const String& header, const String& json, int client_id, size_t frameSize) {
    if (header.length() != WS_PREFIX - 6) {
        Serial.println(F("[WS] wrong header size"));
        return;
    }
    for (uint8_t i = 0; i < WEBSOCKETS_CLIENT_MAX; i++) {
        if ((client_id >= 0 && client_id != i) || !wsReady(i)) continue;
        WsJob job;
        job.kind = WsJob::FILE_MSG;
        setHeader(job, header.c_str());
        job.text = json;
        job.path = filepath(filename);
        wsPush(i, job);
    }
}

#endif
