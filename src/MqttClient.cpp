#include "MqttClient.h"
#include "utils/ServerAddr.h"
#include "classes/IoTDiscovery.h"
#include "utils/LoopStat.h"
#include "utils/SysLog.h"
#include "utils/WiFiLog.h"

// Попытка подключения к недоступному брокеру останавливает плату на несколько секунд,
// поэтому после каждой неудачи ждём дольше: 20, 40, 80, 160 с и далее 5 минут
static uint8_t mqttPauseTicks = 0;  // длина текущей паузы в интервалах MQTT_RECONNECT_INTERVAL, 0 - неудач не было
static uint8_t mqttWaitTicks = 0;   // через сколько интервалов пробовать снова

static void mqttResetPause() {
    mqttPauseTicks = 0;
    mqttWaitTicks = 0;
}

// Почему не удалось подключиться, словами: для журнала. Коды - mqtt.state() библиотеки PubSubClient
static String mqttStateText(int state) {
    switch (state) {
        case -4: return F("соединение открылось, но сервер не ответил на запрос подключения");
        case -3: return F("соединение разорвано");
        case -2: return F("соединение не открылось: сервер не ответил или порт закрыт");
        case -1: return F("клиент отключён");
        case 1: return F("сервер не принял версию протокола");
        case 2: return F("сервер отклонил ID клиента");
        case 3: return F("сервер недоступен");
        case 4: return F("неверный логин или пароль");
        case 5: return F("нет прав на подключение");
    }
    return "код " + String(state);
}

static bool mqttWasConnected = false;    // связь была, её пропажу ещё не записали
static unsigned long mqttConnectedAt = 0;  // когда подключились
static bool mqttClosedByUs = false;        // соединение закрыла сама плата
static String mqttBrokenWhat;              // почему
static uint16_t mqttLateCount = 0;         // сколько сообщений пришлось отложить за это соединение
static bool mqttLateAny = false;           // у какого-то элемента есть отложенное
static bool mqttQueueFull = false;         // место в буфере есть, а сообщение сеть не приняла
static unsigned long mqttQueueFullAt = 0;
static unsigned long mqttStuckSince = 0;   // с какого времени данные не уходят
static void sendLate();
static bool mqttStuck(size_t room);
static size_t mqttRoom();
#define MQTT_ROOM_MIN 256   // меньше свободного места в буфере соединения - отложенное не отправляем
#define MQTT_ROOM_FULL 512  // то же для полного обновления: сообщения с виджетами длиннее
#define MQTT_NOWAIT_MS 20   // место есть, но сеть не приняла сообщение сразу
#define MQTT_FULL_RETRY_MS 500  // после этого пробуем не чаще
#define MQTT_WRITE_MS 3500  // сколько ждать места остальным сообщениям: виджеты, графики, отправка из сценария
static size_t mqttRxPeak = 0;              // сколько байт от брокера больше всего ждало прочтения, с запуска

// Пока цикл стоит, входящие сообщения копятся в памяти сетевого стека. Сколько их бывало: для записи «Мало памяти»
size_t mqttRxBacklogPeak() { return mqttRxPeak; }

// Полное обновление по команде HELLO: по одному сообщению за проход loop(), см. MQTT_KEEPALIVE_S в Const.h
enum FullUpdateStage : uint8_t { FU_IDLE, FU_WIDGETS, FU_STATUS, FU_CHARTS };
static FullUpdateStage fuStage = FU_IDLE;
static size_t fuPos = 0;    // FU_WIDGETS: с какого места layout.json продолжать, 0 - с начала
static size_t fuIndex = 0;  // FU_STATUS, FU_CHARTS: с какого элемента продолжать
static void fullUpdateStep();

// Связь пропала: почему, сколько продержалась и не останавливался ли перед этим цикл. В журнал на странице всегда,
// в системный журнал - как временная диагностика (DIAG_SYSLOG)
static void mqttLostReport() {
    if (!mqttWasConnected) return;
    mqttWasConnected = false;
    bool wifi = isNetworkActive();
    if (wifi) mqtt.connected();  // заодно обновляет mqtt.state()
    int state = mqtt.state();
    String s = F("MQTT: связь пропала: ");
    if (wifi) {
        s += mqttStateText(state);
        s += F(" (код ");
        s += String(state);
        s += ')';
    } else {
        s += F("пропал Wi-Fi");
    }
    if (mqttClosedByUs) {
        s += F(", ");
        s += mqttBrokenWhat;
        s += F(", соединение закрыла плата");
    }
    s += F("; была на связи ");
    s += prettyMillis(millis() - mqttConnectedAt);
    s += F("; самая долгая остановка цикла за это время ");
    s += loopStatSince();
    s += F("; от брокера ждало прочтения до ");
    s += String(mqttRxPeak);
    s += F(" байт");
    if (mqttLateCount) {
        s += F("; отложено сообщений ");
        s += String(mqttLateCount);
    }
    if (wifi) {
        s += F("; Wi-Fi ");
        s += rssiText();
    }
    SerialPrint("E", F("MQTT"), s);
    sysLogDiag(s);
}

static void mqttIncreasePause() {
    mqttPauseTicks = mqttPauseTicks ? min(mqttPauseTicks * 2, MQTT_RECONNECT_MAX_TICKS) : 1;
    mqttWaitTicks = mqttPauseTicks;
}

void mqttInit() {
    mqttResetPause();  // сеть появилась заново, пробуем сразу
    mqtt.setCallback(mqttCallback);
    // Пока плата ждёт ответа брокера, остальное стоит. По умолчанию это до 5 секунд на соединение и ещё 15 на ответ.
    // Меньше 3 секунд нельзя: через столько повторяется потерянный запрос соединения
#if defined(ESP32) && ESP_ARDUINO_VERSION_MAJOR >= 3
    espClient.setConnectionTimeout(3500);
#elif defined(ESP32) || defined(LIBRETINY)
    espClient.setTimeout(4);  // здесь это секунды
#else
    espClient.setTimeout(MQTT_WRITE_MS);
#endif
    mqtt.setSocketTimeout(5);
    mqtt.setKeepAlive(MQTT_KEEPALIVE_S);
    ts.add(
        WIFI_MQTT_CONNECTION_CHECK, MQTT_RECONNECT_INTERVAL,
        [&](void*) {
            LoopStatScope mark(F("проверка MQTT"));
            if (isNetworkActive()) {
                SerialPrint("i", F("WIFI"), "http://" + jsonReadStr(settingsFlashJson, F("ip")));
                wifiUptimeCalc();
                if (mqtt.connected()) {
                    SerialPrint("i", F("MQTT"), "OK");
                    mqttUptimeCalc();
                    handleMqttStatus(false);

                    // setLedStatus(LED_OFF);
                } else {
                    SerialPrint("E", F("MQTT"), F("✖ Connection lost"));
                    mqttLostReport();
                    handleMqttStatus(false);
                    mqttUptime = 0;
                    if (mqttWaitTicks) mqttWaitTicks--;
                    if (!mqttWaitTicks) {
                        mqttConnect();
                        loopStatPart(F("подключение MQTT"));
                    }
                }
            } else {
#if !defined(WIFI_BACKGROUND) && !defined(WIFI_ASYNC)  // иначе за связью следит wifiLoop() или wifiEventsLoop()
                SerialPrint("E", F("WIFI"), F("✖ Lost WiFi connection"));
                ts.remove(WIFI_MQTT_CONNECTION_CHECK);
                wifiUptime = 0;
                startAPMode();
#endif
            }
        },
        nullptr, true);
}

void mqttLoop() {
    if (!isNetworkActive() || !mqtt.connected()) {
        mqttLostReport();
        return;
    }
    size_t waiting = espClient.available();
    if (waiting > mqttRxPeak) mqttRxPeak = waiting;
    size_t room = mqttRoom();
    if (mqttStuck(room)) return;
    if (waiting || room >= MQTT_ROOM_MIN) mqtt.loop();  // иначе проверка связи (ping) ждала бы места в буфере
    if (!mqtt.connected()) return;
    if (fuStage == FU_IDLE) sendLate();
    else if (room >= MQTT_ROOM_FULL) fullUpdateStep();
}

// Память по шагам подключения: на каком шаге её становится мало. В журнал на странице - всегда, в системный журнал -
// если на каком-то шаге было меньше DIAG_MQTT_HEAP_LOW (временная диагностика, DIAG_SYSLOG в Const.h)
struct MqttHeapTrace {
    uint32_t lowest = 0xFFFFFFFF;
    String text;
    MqttHeapTrace() {
        heapStat();  // минимум до подключения - отдельно, дальше считаем по шагам
        text = F("MQTT память: было ");
        text += prettyBytes(ESP.getFreeHeap());
    }
    void step(const __FlashStringHelper* name) {
        uint32_t low = heapStatStep();
        if (low < lowest) lowest = low;
        text += F(", ");
        text += name;
        text += F(" - меньше всего ");
        text += prettyBytes(low);
    }
    ~MqttHeapTrace() {
        step(F("в конце"));
        text += F(", стало ");
        text += prettyBytes(ESP.getFreeHeap());
        SerialPrint("i", F("MQTT"), text);
        if (lowest < DIAG_MQTT_HEAP_LOW) sysLogDiag(text);
    }
};

boolean mqttConnect() {
    getMqttData();
    bool res = false;
    if (mqttServer == "") {
        SerialPrint("E", "MQTT", F("mqttServer empty"));

        handleMqttStatus(true, 6);

        return res;
    }
    SerialPrint("i", "MQTT", F("connection started"));
    MqttHeapTrace trace;

    SerialPrint("i", "MQTT", "broker " + hideServer(mqttServer) + ":" + String(mqttPort, DEC));
    SerialPrint("i", "MQTT", "topic " + mqttRootDevice);

    // setLedStatus(LED_FAST);

#if defined(ESP8266) || defined(ESP32)
    // Адрес сервера ищем сами, а не внутри библиотеки: так в журнале видно, нашлось ли имя и сколько это заняло
    SerialPrint("i", F("MQTT"), "Wi-Fi " + String(WiFi.RSSI()) + " dBm, DNS " + WiFi.dnsIP().toString());
    IPAddress brokerIP;
    String note;
    bool found = findServer(mqttServer, brokerIP, 3500, note);  // столько же ждала библиотека
    if (note != "") SerialPrint(found ? "i" : "E", F("MQTT"), note);
    if (!found) {
        mqttIncreasePause();
        handleMqttStatus(true, -2);
        return res;
    }
    trace.step(F("DNS"));
    mqtt.setServer(brokerIP, mqttPort);
#else
    mqtt.setServer(mqttServer.c_str(), mqttPort);
#endif
    // Библиотека молча выбрасывает входящие сообщения длиннее буфера (по умолчанию 256 байт вместе с топиком).
    // Длинные JSON приходят во внешних подписках, им буфер побольше
    bool external = false;
    for (auto item : IoTItems) external = external || item->getSubtype() == F("ExternalMQTT");
    mqtt.setBufferSize(external ? 1024 : 512);

    if (!mqtt.connected()) {
        unsigned long started = millis();
        bool connected = false;
        if (mqttUser != "" && mqttPass != "") {
            if (HOMEdDiscovery)
            {
                connected = mqtt.connect(chipId.c_str(), mqttUser.c_str(), mqttPass.c_str(), (HOMEdDiscovery->HOMEdTopic + F("/device/custom/") + nameId).c_str(), 1, true, "{\"status\":\"offline\"}");
            }
            else
            {
                connected = mqtt.connect(chipId.c_str(), mqttUser.c_str(), mqttPass.c_str(), (mqttRootDevice + "/state").c_str(), 1, true, "{\"status\":\"offline\"}");
            }
            SerialPrint("i", F("MQTT"), F("Go to connection with login and password"));
        } else if (mqttUser == "" && mqttPass == "") {
            if (HOMEdDiscovery)
            {
                connected = mqtt.connect(chipId.c_str(), (HOMEdDiscovery->HOMEdTopic + F("/device/custom/") + nameId).c_str(), 1, true, "{\"status\":\"offline\"}");
            }
            else
            {
                connected = mqtt.connect(chipId.c_str(), (mqttRootDevice + "/state").c_str(), 1, true, "{\"status\":\"offline\"}");
            }
            SerialPrint("i", F("MQTT"), F("Go to connection without login and password"));
        } else {
            SerialPrint("E", F("MQTT"), F("✖ Login or password missed"));
            handleMqttStatus(true, 7);
            return res;
        }

        trace.step(F("соединение"));
        if (mqtt.state() == 0) {
            SerialPrint("i", F("MQTT"), "✔ connected, " + String(millis() - started) + " мс");
            mqttResetPause();
            mqttWasConnected = true;
            mqttConnectedAt = millis();
            mqttClosedByUs = false;
            mqttLateCount = 0;
            mqttQueueFull = false;
            mqttStuckSince = 0;
            // события прошлого соединения устарели: другая плата приняла бы их за новые. Значения отправим
            for (auto item : IoTItems) item->mqttLate &= ~IoTItem::LATE_EVENT;
            loopStatSinceReset();
            handleMqttStatus(true);
            //   setLedStatus(LED_OFF);
            mqttSubscribe();
            // Брокер хранит в /state сообщение offline, которое сам отправил при обрыве. Без ответного online сервер и
            // приложение считали бы плату пропавшей и после её возвращения. У HOMEd для этого свой топик
            if (!HOMEdDiscovery) {
                String state = F("{\"status\":\"online\",\"name\":");
                jsonAppendString(state, jsonReadStr(settingsFlashJson, F("name")));
                state += '}';
                publish(mqttRootDevice + F("/state"), state, true);
            }
            trace.step(F("подписки"));
            res = true;
        } else {
            mqttIncreasePause();
            SerialPrint("E", F("MQTT"), "✖ " + mqttStateText(mqtt.state()) + ", " + String(millis() - started) + " мс");
            SerialPrint("E", F("MQTT"), String(F("🡆 Could't connect, retry in ")) + String(mqttWaitTicks * (MQTT_RECONNECT_INTERVAL / 1000)) + "s");
            handleMqttStatus(true);
            //  setLedStatus(LED_FAST);
        }
    }
    return res;
}

void mqttDisconnect() {
    SerialPrint("i", F("MQTT"), F("disconnected"));
    mqttWasConnected = false;  // отключились сами, это не обрыв
    mqtt.disconnect();
}

void mqttReconnect() {
    mqttResetPause();  // переподключение по команде пользователя
    mqttDisconnect();
    mqttConnect();
}

bool mqttIsConnect(){
    return mqtt.connected();
}

void getMqttData() {
    mqttServer = jsonReadStr(settingsFlashJson, F("mqttServer"));
    mqttPort = jsonReadInt(settingsFlashJson, F("mqttPort"));
    mqttUser = jsonReadStr(settingsFlashJson, F("mqttUser"));
    mqttPass = jsonReadStr(settingsFlashJson, F("mqttPass"));
    mqttPrefix = jsonReadStr(settingsFlashJson, F("mqttPrefix"));
    if (jsonReadInt(settingsFlashJson, F("HOMEd_names"))){
    nameId = jsonReadStr(settingsFlashJson, F("name"));}
    else{nameId = getChipId();}
    mqttRootDevice = mqttPrefix + "/" + chipId;
}

void mqttSubscribe() {
    SerialPrint("i", F("MQTT"), F("subscribed"));
    SerialPrint("i", F("MQTT"), mqttRootDevice);
    if (mqttPrefix != "") mqtt.subscribe(mqttPrefix.c_str());  // за подписку на пустой топик брокер может разорвать соединение
    mqtt.subscribe((mqttRootDevice + F("/+/control")).c_str());
    mqtt.subscribe((mqttRootDevice + "/update").c_str());

    if (sysConfig.mqttin) {
        mqtt.subscribe((mqttPrefix + F("/+/+/event/#")).c_str());
        mqtt.subscribe((mqttPrefix + F("/+/+/order/#")).c_str());
        mqtt.subscribe((mqttPrefix + "/+/+/info").c_str());
    }
    for (std::list<IoTItem*>::iterator it = IoTItems.begin(); it != IoTItems.end(); ++it) {
        if ((*it)->getSubtype() == "ExternalMQTT") {
            String tmps = (*it)->getMqttExterSub();
            if (tmps != ""){
                mqtt.subscribe(tmps.c_str());
                SerialPrint("i", F("MQTT"), (String(F("subscribed external ")) + tmps).c_str());
            }
        }
    }
    // пока связи не было, значения до брокера не доходили: при следующем обновлении отправляем их заново
    for (std::list<IoTItem*>::iterator it = IoTItems.begin(); it != IoTItems.end(); ++it) (*it)->forgetSentStatus();

    if(HOMEdDiscovery)
        HOMEdDiscovery->mqttSubscribeDiscovery();
    if(HADiscovery)
        HADiscovery->mqttSubscribeDiscovery();
        // оттправляем все статусы
    if(HOMEdDiscovery || HADiscovery)
    {
        for (std::list<IoTItem *>::iterator it = IoTItems.begin(); it != IoTItems.end(); ++it)
        {
            if ((*it)->iAmLocal)
            {
                publishStatusMqtt((*it)->getID(), (*it)->getValue());
                (*it)->onMqttWsAppConnectEvent();
            }
        }
    }
}

void mqttSubscribeExternal(String topic, bool usePrefix) {

    // SerialPrint("i", F("MQTT"), mqttRootDevice);
    String _sb_topic = topic;
    if (usePrefix)
    {
        _sb_topic = mqttPrefix + "/" + topic;
    }
    mqtt.subscribe(_sb_topic.c_str());

    SerialPrint("i", F("MQTT"), (String(F("subscribed external ")) + _sb_topic).c_str());
}

// Часть топика после префикса: <mqttPrefix>/<chipId>/<id>/..., index 0 - chipId, 1 - id элемента.
// Считаем от префикса, т.к. он может быть пустым, без ведущего "/" или из нескольких уровней
static String topicPart(const String& topic, int index) {
    String prefix = mqttPrefix + "/";
    if (topic.startsWith(prefix)) return selectFromMarkerToMarker(topic.substring(prefix.length()), "/", index);
    return selectFromMarkerToMarker(topic, "/", index + 2);
}

// Свой элемент без признака global закрыт для сети: одинаковые ID на разных устройствах не мешают друг другу.
// Элемента нет или он global - сетевые данные с таким ID принимаются
static bool isPrivateItem(const String& id) {
    IoTItem* item = findIoTItem(id);
    return item && item->iAmLocal && !item->isGlobal();
}

void mqttCallback(char* topic, uint8_t* payload, size_t length) {
    String topicStr = String(topic);
    // SerialPrint("i", "=>MQTT", topicStr);
    String payloadStr;
    payloadStr.reserve(length + 1);
    for (size_t i = 0; i < length; i++) {
        payloadStr += (char)payload[i];
    }

    // генерация события прихода mqtt сообщения в модуле
    for (std::list<IoTItem*>::iterator it = IoTItems.begin(); it != IoTItems.end(); ++it) {
        (*it)->onMqttRecive(topicStr, payloadStr);
    }

    // Тему сверяем целиком: раньше слово control, event или order искалось в любом месте темы, и внешняя тема
    // home/boiler_control принималась как команда, а HELLO в начале любого значения заставлял заново отправить всё
    String prefix = mqttPrefix + "/";
    bool ours = topicStr.startsWith(prefix);
    String kind = ours ? topicPart(topicStr, 2) : String();

    if (topicStr == mqttPrefix && payloadStr.startsWith("HELLO")) {
        // Виджеты, значения и графики уходят по одному за проход loop() (fullUpdateStep). Раньше всё уходило здесь
        // одним проходом: плата стояла, пока каждое сообщение не подтвердит брокер. Новый HELLO начинает заново
        SerialPrint("i", F("MQTT"), F("Full update"));
        fuStage = FU_WIDGETS;
        fuPos = 0;
        fuIndex = 0;
    }

    else if (topicStr.startsWith(mqttRootDevice + "/") && topicStr.endsWith(F("/control"))) {
        String key = topicPart(topicStr, 1);

        String valueIfJson = "";  // проверяем формат, если json то берем статус, иначе - как есть
        if (!jsonRead(payloadStr, F("status"), valueIfJson, false))
            generateOrder(key, payloadStr);
        else
            generateOrder(key, valueIfJson);

        SerialPrint("i", F("=>MQTT"), String(F("Msg from iotmanager app: ")) + key + " " + payloadStr);
    }

    // здесь мы получаем события с других устройств, которые потом проверяются в сценариях этого устройства
    else if (kind == F("event")) {
        if (!sysConfig.mqttin) {
            return;
        }
        if (topicStr.indexOf(chipId) == -1) {
            String devId = topicPart(topicStr, 0);
            String id = topicPart(topicStr, 1);
            if (isPrivateItem(id)) return;
            analyzeMsgFromNet(payloadStr, id);
            // SerialPrint("i", F("=>MQTT"), "Received event from other device: '" + devId + "' " + id + " " + valAsStr);
        }
    }

    // здесь мы получаем прямые команды которые сразу выполнятся на этом устройстве
    // необходимо для тех кто хочет управлять своим устройством из mqtt
    else if (kind == F("order")) {
        if (!sysConfig.mqttin) {
            return;
        }
        String devId = topicPart(topicStr, 0);
        String id = topicPart(topicStr, 1);
        // команда для другого устройства не должна включить наш элемент с таким же именем
        if (devId != chipId && isPrivateItem(id)) return;
        generateOrder(id, payloadStr);
        SerialPrint("i", F("=>MQTT"), String(F("Received direct order ")) + id + " " + payloadStr);
    }
}

// Заголовок сообщения, данные которого отправляются частями. Топик библиотека копирует в свой буфер без проверки,
// а длину сообщения хранит в 16 битах, поэтому проверяем сами
static bool publishBegin(const String& topic, size_t length, bool retained) {
    if (!mqtt.connected()) return false;
    if (topic.length() + MQTT_MAX_HEADER_SIZE + 2 > mqtt.getBufferSize() || topic.length() + length + 2 > 65535) {
        SerialPrint("E", F("MQTT"), String(F("message too long: ")) + topic + " " + String(length));
        return false;
    }
    return mqtt.beginPublish(topic.c_str(), length, retained);
}

// Сообщение ушло не целиком: брокер примет следующие пакеты за его продолжение, соединение нужно начать заново.
// Обычно это слабый Wi-Fi: сеть не принимала данные дольше времени ожидания espClient (3,5 с)
static void publishBroken(const String& topic, size_t length) {
    String prefix = mqttRootDevice + "/";
    mqttBrokenWhat = F("сообщение ");
    mqttBrokenWhat += topic.startsWith(prefix) ? topic.substring(prefix.length()) : topic;
    mqttBrokenWhat += F(" (");
    mqttBrokenWhat += String(length);
    mqttBrokenWhat += F(" байт) ушло не целиком");
    SerialPrint("E", F("MQTT"), mqttBrokenWhat);
    mqttClosedByUs = true;
    espClient.stop();
}

// Короткое сообщение уходит одним пакетом, длинное (не помещается в буфер библиотеки) - потоком
boolean publish(const String& topic, const String& data, bool retained) {
    if (MQTT_MAX_HEADER_SIZE + 2 + topic.length() + data.length() <= mqtt.getBufferSize()) {
        if (!mqtt.connected()) return false;
        if (mqtt.publish(topic.c_str(), (const uint8_t*)data.c_str(), data.length(), retained)) return true;
        publishBroken(topic, data.length());  // в буфер сообщение помещалось, значит, оборвалось при отправке
        return false;
    }
    if (!publishBegin(topic, data.length(), retained)) return false;
    if (mqtt.write((const uint8_t*)data.c_str(), data.length()) != data.length()) {
        publishBroken(topic, data.length());
        return false;
    }
    return mqtt.endPublish();
}

// ---------------------------------------------------------------------------
// Отправка без ожидания: значения и события элементов
// ---------------------------------------------------------------------------

// Сколько байт сеть примет сразу
static size_t mqttRoom() {
#if defined(ESP8266)
    return espClient.availableForWrite();
#elif defined(ESP32)
    // сколько именно, здесь не узнать, только есть ли место
    int fd = espClient.fd();
    if (fd < 0) return 0;
    fd_set set;
    FD_ZERO(&set);
    FD_SET(fd, &set);
    timeval none = {0, 0};
    return select(fd + 1, nullptr, &set, nullptr, &none) > 0 ? 1024 : 0;
#else
    return 1024;
#endif
}

// false - сообщение не ушло, соединение при этом цело: часть сообщения уйти не могла, места хватало на всё
static bool publishNow(const String& topic, const String& data) {
    size_t size = MQTT_MAX_HEADER_SIZE + 2 + topic.length() + data.length();
    if (!mqtt.connected()) return false;
    if (size > mqtt.getBufferSize()) return mqttRoom() >= MQTT_ROOM_FULL && publish(topic, data);  // длинное уходит по частям
    if (mqttRoom() < size) return false;
    if (mqttQueueFull && millis() - mqttQueueFullAt < MQTT_FULL_RETRY_MS) return false;
#ifdef ESP8266
    espClient.setTimeout(MQTT_NOWAIT_MS);
#endif
    bool ok = mqtt.publish(topic.c_str(), (const uint8_t*)data.c_str(), data.length());
#ifdef ESP8266
    espClient.setTimeout(MQTT_WRITE_MS);
#else
    if (!ok) publishBroken(topic, data.length());
#endif
    mqttQueueFull = !ok;
    if (!ok) mqttQueueFullAt = millis();
    return ok;
}

static bool sendStatus(const String& id, const String& value) {
    if (!mqtt.connected()) return false;  // не тратим память на сообщение, которое некуда отправить
    String json;
    json.reserve(value.length() + 16);
    json += F("{\"status\":");
    jsonAppendString(json, value);
    json += '}';
    return publishNow(mqttRootDevice + "/" + id + "/status", json);
}

static void markLate(const String& id, uint8_t what) {
    IoTItem* item = findIoTItem(id);
    if (!item) return;
    item->mqttLate |= what;
    mqttLateAny = true;
    if (mqtt.connected() && mqttLateCount < 0xFFFF) mqttLateCount++;
}

// Одно отложенное сообщение за проход loop(). Элементы по очереди, чтобы частые не оттесняли остальных
static void sendLate() {
    static size_t last = 0;
    if (!mqttLateAny || mqttRoom() < MQTT_ROOM_MIN) return;
    IoTItem* item = nullptr;
    size_t i = 0, at = 0;
    for (auto one : IoTItems) {
        if (one->mqttLate && (!item || (at <= last && i > last))) {
            item = one;
            at = i;
        }
        i++;
    }
    if (!item) {
        mqttLateAny = false;
        return;
    }
    last = at;
    if (item->mqttLate & IoTItem::LATE_STATUS) {
        if (sendStatus(item->getID(), item->getValue())) item->mqttLate &= ~IoTItem::LATE_STATUS;
        return;
    }
    String json;
    item->getNetEvent(json);
    if (publishNow(mqttRootDevice + "/" + item->getID() + "/event", json)) item->mqttLate &= ~IoTItem::LATE_EVENT;
}

// Данные не уходят дольше MQTT_STUCK_MS: закрываем соединение, проверка MQTT откроет новое
static bool mqttStuck(size_t room) {
    static size_t lastRoom = 0;
    if (room >= MQTT_ROOM_MIN && !mqttQueueFull) {
        mqttStuckSince = 0;
    } else if (!mqttStuckSince || room > lastRoom) {  // места прибавилось: сеть хоть медленно, но принимает
        mqttStuckSince = timeMark();
    } else if (millis() - mqttStuckSince >= MQTT_STUCK_MS) {
        mqttStuckSince = 0;
        mqttQueueFull = false;
        mqttBrokenWhat = F("данные не уходили ");
        mqttBrokenWhat += String(MQTT_STUCK_MS / 1000);
        mqttBrokenWhat += F(" с");
        mqttClosedByUs = true;
        espClient.stop();
        return true;
    }
    lastRoom = room;
    return false;
}

boolean publishData(const String& topic, const String& data) {
    String path = mqttRootDevice + "/" + topic;
    if (!publish(path, data)) {
        SerialPrint("E", F("MQTT"), F("on publish data"));
        return false;
    }
    return true;
}

boolean publishChartMqtt(const String& topic, const String& data) {
    String path = mqttRootDevice + "/" + topic + "/status";
    if (!publish(path, data)) {
        SerialPrint("E", F("MQTT"), F("on publish chart"));
        return false;
    }
    return true;
}

boolean publishStatusMqtt(const String& topic, const String& data) {
    if (HOMEdDiscovery)
    {
        HOMEdDiscovery->publishStatusHOMEd(topic, data);
    }
    if (sendStatus(topic, data)) return true;
    markLate(topic, IoTItem::LATE_STATUS);
    return false;
}

boolean publishJsonMqtt(const String& topic, const String& json) {
    String path = mqttRootDevice + "/" + topic + "/status";
    return publish(path, json);
}

boolean publishEvent(const String& topic, const String& data) {
    if (!mqtt.connected()) return false;
    if (publishNow(mqttRootDevice + "/" + topic + "/event", data)) return true;
    if (mqtt.connected()) markLate(topic, IoTItem::LATE_EVENT);
    return false;
}

void publishWidgets() {
    auto file = seekFile(F("layout.json"));
    if (!file) {
        SerialPrint("E", F("MQTT"), F("no file layout.json"));
        return;
    }
    // Виджеты читаем по одному: весь файл в памяти занимал бы вдвое больше своего размера
    file.setTimeout(0);  // данные файла доступны сразу, ждать их не нужно
    DynamicJsonDocument doc(2048);
    if (file.find("[")) {
        do {
            while (file.available() && isspace(file.peek())) file.read();
            if (file.peek() != '{') break;  // список пуст или закончился
            DeserializationError error = deserializeJson(doc, file);
            if (error) {
                SerialPrint("E", F("MQTT"), error.f_str());
                jsonWriteInt(errorsHeapJson, F("jse3"), 1);  // Ошибка чтения json файла с виджетами при отправки в mqtt
                break;
            }
            publishData("config", doc.as<String>());
            yield();
        } while (file.findUntil(",", "]"));
    }
    file.close();
}

// Следующий виджет из layout.json. Файл открываем на каждом шаге и продолжаем с запомненного места: держать его
// открытым между проходами loop() нельзя, конфигурацию в это время могут сохранить. false - виджетов больше нет
static bool publishNextWidget() {
    auto file = seekFile(F("layout.json"));
    if (!file) {
        SerialPrint("E", F("MQTT"), F("no file layout.json"));
        return false;
    }
    file.setTimeout(0);  // данные файла доступны сразу, ждать их не нужно
    if (fuPos ? file.seek(fuPos) : file.find("[")) {
        while (file.available() && (isspace(file.peek()) || file.peek() == ',')) file.read();
        if (file.peek() == '{') {  // иначе список пуст или закончился
            DynamicJsonDocument doc(2048);
            DeserializationError error = deserializeJson(doc, file);  // читает ровно до конца объекта
            if (error) {
                SerialPrint("E", F("MQTT"), error.f_str());
                jsonWriteInt(errorsHeapJson, F("jse3"), 1);  // Ошибка чтения json файла с виджетами при отправки в mqtt
            } else {
                fuPos = file.position();
                file.close();
                publishData("config", doc.as<String>());
                return true;
            }
        }
    }
    file.close();
    return false;
}

static IoTItem* itemAt(size_t index) {
    for (std::list<IoTItem*>::iterator it = IoTItems.begin(); it != IoTItems.end(); ++it, index--)
        if (!index) return *it;
    return nullptr;
}

// Один шаг полного обновления: одно сообщение
static void fullUpdateStep() {
    if (fuStage == FU_WIDGETS) {
        if (publishNextWidget()) return;
        fuStage = FU_STATUS;
        fuIndex = 0;
    }
    if (fuStage == FU_STATUS) {
        // значения элементов и событие подключения приложения в модулях
        while (IoTItem* item = itemAt(fuIndex++)) {
            if (!item->iAmLocal) continue;
            publishStatusMqtt(item->getID(), item->getValue());
            item->onMqttWsAppConnectEvent();
            return;
        }
        fuStage = FU_CHARTS;
        fuIndex = 0;
    }
    if (fuStage == FU_CHARTS) {
        // Данные графиков. У обычных элементов publishValue() ничего не делает, а графики Loging, Loging2, Loging3,
        // LogingHourly отправляют свои файлы, поэтому вызываем у всех, как и раньше
        if (IoTItem* item = itemAt(fuIndex++)) {
            item->setPublishDestination(TO_MQTT);
            item->publishValue();
            return;
        }
#ifdef GATE_MODE
        publishTimes();
#endif
#ifdef EnableLogging
        choose_log_date_and_send();
#endif
        fuStage = FU_IDLE;
    }
}

bool publishChartFileToMqtt(String path, String id, int maxCount) {
    File configFile = FileFS.open(path, FILE_READ);
    if (!configFile) {
        SerialPrint("E", F("Loging"), path + F(" file reading error, json not created, return"));
        return false;
    }
    size_t size = configFile.size();
    // точки в файле записаны через запятую, последняя запятая лишняя
    if (size && configFile.seek(size - 1) && configFile.peek() == ',') size--;
    configFile.seek(0);

    String head = String(F("{\"maxCount\":")) + String(maxCount) + F(",\"topic\":\"") + mqttRootDevice + "/" + id + F("\",\"status\":[");
    static const char tail[] = "]}";
    size_t total = head.length() + size + strlen(tail);
    SerialPrint("i", "Loging", String(F("json size: ")) + String(total));

    // отправляем частями, чтобы не держать весь график в памяти
    if (!publishBegin(mqttRootDevice + "/" + id + "/status", total, false)) {
        configFile.close();
        SerialPrint("E", F("MQTT"), F("on publish chart"));
        return false;
    }
    bool ok = mqtt.write((const uint8_t*)head.c_str(), head.length()) == head.length();
    uint8_t buf[256];
    while (ok && size) {
        size_t part = configFile.read(buf, size < sizeof(buf) ? size : sizeof(buf));
        ok = part > 0 && part <= size && mqtt.write(buf, part) == part;
        size -= ok ? part : 0;
    }
    configFile.close();
    ok = ok && mqtt.write((const uint8_t*)tail, strlen(tail)) == strlen(tail);
    if (!ok) {
        publishBroken(mqttRootDevice + "/" + id + "/status", total);
        return false;
    }
    return mqtt.endPublish();
}

// void handleMqttStatus(bool send) {
//     String stateStr = getStateStr(mqtt.state());
//     // Serial.println(stateStr);
//     jsonWriteStr_(errorsHeapJson, F("mqtt"), stateStr);
//     if (!send) sendStringToWs("errors", errorsHeapJson, -1);
// }

void handleMqttStatus(bool send, int state) {
    if (state == -1) {
            state = mqtt.state();
    }
    String stateStr = getStateStr(state);
    // Serial.println(stateStr);
    // проверка идёт каждые 20 с: разбирать и собирать заново весь errorsHeapJson ради того же значения незачем
    if (jsonReadStr(errorsHeapJson, F("mqtt"), false) != stateStr) jsonWriteStr_(errorsHeapJson, F("mqtt"), stateStr);
    if (!send) sendStringToWs("errors", errorsHeapJson, -1);
}

const String getStateStr(int e) {
    switch (e) {
        case -4:  // Нет ответа от сервера
        return F("e1");
        break;
        case -3:  // Соединение было разорвано
        return F("e2");
        break;
        case -2:  // Ошибка соединения. Обычно возникает когда неверно указано название сервера MQTT
        return F("e3");
        break;
        case -1:  // Клиент был отключен
        return F("e4");
        break;
        case 0:  // подключено
        return F("e5");
        break;
        case 1:  // Ошибка версии
        return F("e6");
        break;
        case 2:  // Отклонен идентификатор
        return F("e7");
        break;
        case 3:  // Не могу установить соединение
        return F("e8");
        break;
        case 4:  // Неправильное имя пользователя/пароль
        return F("e9");
        break;
        case 5:  // Не авторизован для подключения
        return F("e10");
        break;
        case 6:  // Название сервера пустое
        return F("e11");
        break;
        case 7:  // Имя пользователя или пароль пустые
        return F("e12");
        break;
        case 8:  // Подключение в процессе
        return F("e13");
        break;
    default:
        return F("unk");
        break;
    }
}

// Время с последнего подключения. Когда связь пропадает, счётчик обнуляется, и отсчёт начинается заново
static void uptimeCalc(unsigned long& uptime, unsigned long& since) {
    if (!uptime) since = millis();
    uptime = millis() - since;
    if (!uptime) uptime = 1;
}

void mqttUptimeCalc() {
    static unsigned long since;
    uptimeCalc(mqttUptime, since);
}

void wifiUptimeCalc() {
    static unsigned long since;
    uptimeCalc(wifiUptime, since);
}
