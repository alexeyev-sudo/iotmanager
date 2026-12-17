// Фоновое подключение к Wi-Fi для ESP8266 (WIFI_BACKGROUND в Const.h).
//
// Здесь нет ни одного ожидания: wifiLoop() вызывается из loop() и каждый раз делает один короткий шаг.
// Пока роутера нет, реле, датчики, сценарии и веб-интерфейс продолжают работать.
//
// Порядок работы:
//   CONNECTING - перебираем сети из настроек;
//   ONLINE     - сеть есть;
//   LOST       - связь пропала, несколько секунд ждём, пока она вернётся сама;
//   WAITING    - ни одна сеть не подошла: включена своя точка доступа, время от времени ищем роутер.

#include "utils/WiFiUtils.h"
#ifdef WIFI_BACKGROUND
#include "DeviceList.h"
#include "WsServer.h"

#define WIFI_ATTEMPT_MS 20000UL          // сколько ждём подключения к одной сети
#define WIFI_NO_SSID_MS 10000UL          // сети нет в эфире: дольше этого не ждём
#define WIFI_REFUSALS 3                  // сколько отказов подряд считать ошибкой пароля
#define WIFI_SELF_RECOVERY_MS 10000UL    // после потери связи ждём, пока она восстановится сама
#define WIFI_RETRY_MS 30000UL            // пауза между поисками роутера
#define WIFI_RETRY_CLIENT_MS 60000UL     // то же, если к точке доступа кто-то подключен
#define WIFI_WRONG_PASS_MS 120000UL      // пауза после ошибки пароля: она бывает ложной, поэтому пробуем и дальше
#define WIFI_WRONG_PASS_CLIENT_MS 900000UL  // то же, если к точке доступа кто-то подключен (возможно, исправляет настройки)
#define WIFI_BLIND_EVERY 4               // каждый N-й поиск пробуем и невидимые сети: роутер может скрывать своё имя
#define WIFI_AP_KEEP_MS 120000UL         // сколько держим точку доступа после подключения к роутеру
#define WIFI_AP_KEEP_CLIENT_MS 600000UL  // то же, если на ней кто-то сидит
#define WIFI_SCAN_MAX_MS 15000UL         // дольше сканирование не длится, значит, оно зависло
#define WIFI_SCAN_FRESH_MS 10000UL       // список сетей моложе этого по запросу не обновляем
#define WIFI_SETTINGS_DELAY_MS 1500UL    // после сохранения настроек даём уйти ответу браузеру
#define WIFI_MAX_LIST 30                 // больше сетей в список для веб-интерфейса не берём
#define WIFI_MQTT_STUCK_MS 900000UL      // MQTT не подключается столько при «подключённом» Wi-Fi - переподключаем Wi-Fi
#define WIFI_LAST_FILE "wifi_last.json"  // последняя сеть, к которой плата подключилась

enum WifiPhase : uint8_t { WIFI_NOT_STARTED, WIFI_CONNECTING, WIFI_ONLINE, WIFI_LOST, WIFI_WAITING };

static WifiPhase phase = WIFI_NOT_STARTED;
static bool apUp = false;           // включена своя точка доступа
static bool firstResult = false;    // первая попытка после включения чем-то закончилась
static unsigned long phaseAt = 0;   // когда началась текущая фаза

// сети из настроек, хранятся только пока идёт подключение
static std::vector<String> ssids;
static std::vector<String> passwords;
static std::vector<uint8_t> queue;  // какие сети и в каком порядке пробуем
static uint8_t queuePos = 0;
static unsigned long attemptAt = 0;
static uint8_t refusals = 0;
static bool refused = false;        // в этом круге какая-то сеть отказала из-за пароля
static bool wrongPass = false;      // прошлый круг закончился ошибкой пароля
static uint8_t emptySearches = 0;   // сколько поисков подряд не нашли знакомых сетей

// сеть и пароль последнего удачного подключения (хэш). Если роутер отказал с ними же, дело не в пароле:
// так бывает, пока роутер перезагружается, или при слабом сигнале
static uint32_t provenKey = 0;
static uint32_t settingsKey = 0;    // с какими настройками сетей подключаемся
static IPAddress lastIp;

static bool settingsChanged = false;
static unsigned long settingsChangedAt = 0;

static bool scanning = false;
static bool scanWanted = false;     // список сетей запросили из веб-интерфейса
static bool scanForRetry = false;   // по результату сканирования решаем, пробовать ли подключиться
static unsigned long scanAt = 0;
static unsigned long scanDoneAt = 0;

static uint32_t networkKey(uint8_t i) {
    uint32_t key = hashFNV1a(ssids[i] + "\n" + passwords[i]);
    return key ? key : 1;
}

static size_t settingsNets = 0;  // сколько сетей в ssids взято из настроек, остальная - последняя рабочая
static bool lastKnown = false;   // есть последняя рабочая сеть

// Последняя сеть, к которой плата подключилась, пробуется после сетей из настроек. Если в настройках сохранили
// неверный пароль или убрали сеть, иначе после отключения питания плата осталась бы только на своей точке доступа,
// а платы обновляются только по Wi-Fi
static void loadNetworks() {
    ssids.clear();
    passwords.clear();
    readNetworks(ssids, passwords);
    settingsNets = ssids.size();
    String text = FileFS.exists(filepath(F(WIFI_LAST_FILE))) ? readFile(F(WIFI_LAST_FILE), 300) : String();
    String ssid, pass;
    lastKnown = text.startsWith("{") && jsonRead(text, F("ssid"), ssid, false) && ssid != "";
    if (!lastKnown) return;
    jsonRead(text, F("pass"), pass, false);
    for (size_t i = 0; i < ssids.size(); i++)
        if (ssids[i] == ssid && passwords[i] == pass) return;
    ssids.push_back(ssid);
    passwords.push_back(pass);
}

static void rememberNetwork(uint8_t i) {
    if (i >= settingsNets) {
        SerialPrint("E", F("WIFI"), String(F("сети из настроек не подошли, подключились к последней рабочей: ")) + ssids[i] + F(". Проверьте настройки сети"));
        return;
    }
    String json = F("{\"ssid\":");
    jsonAppendString(json, ssids[i]);
    json += F(",\"pass\":");
    jsonAppendString(json, passwords[i]);
    json += '}';
    if (readFile(F(WIFI_LAST_FILE), 300) == json) return;  // flash не изнашиваем
    writeFile(F(WIFI_LAST_FILE), json);
    lastKnown = true;
}

static uint32_t readSettingsKey() {
    std::vector<String> names, words;
    readNetworks(names, words);
    uint32_t key = 0;
    for (size_t i = 0; i < names.size(); i++) key = key * 31 + hashFNV1a(names[i] + "\n" + words[i]);
    return key;
}

static void setPhase(WifiPhase newPhase) {
    bool online = newPhase == WIFI_ONLINE, wasOnline = phase == WIFI_ONLINE;
    phase = newPhase;
    phaseAt = millis();
    // Сила сигнала в сводке обновляется раз в минуту, первый раз - сразу после включения, когда сети ещё нет.
    // При подключении и потере связи обновляем сразу, иначе страница до минуты пишет «не подключена»
    if (online != wasOnline) {
        jsonWriteInt(errorsHeapJson, F("rssi"), RSSIquality());
        sendStringToWs("errors", errorsHeapJson, -1);
    }
}

static void setPasser(int state) {
    int current = -1;
    if (jsonRead(errorsHeapJson, F("passer"), current, false) && current == state) return;
    jsonWriteInt(errorsHeapJson, F("passer"), state);
}

// Адрес, по которому плата доступна сейчас
IPAddress wifiCurrentIp() {
    return isNetworkActive() || !apUp ? WiFi.localIP() : WiFi.softAPIP();
}

static void publishIp() {
    static IPAddress published;
    IPAddress ip = wifiCurrentIp();
    if (ip == published) return;
    published = ip;
    jsonWriteStr(settingsFlashJson, F("ip"), ip.toString());
    addThisDeviceToList();
}

//------------------------------------------
// Своя точка доступа
//------------------------------------------
bool startAPMode() {
    if (apUp) return true;
    String name = jsonReadStr(settingsFlashJson, F("apssid"), false);
    String password = jsonReadStr(settingsFlashJson, F("appass"), false);
    if (name == "" || name == "null" || name.length() > 32) name = F("IoTManager");

    // режим AP_STA, чтобы искать роутер, не выключая точку доступа
    WiFi.mode(WIFI_AP_STA);
    bool ok;
    if (password.length() < 8 || password.length() > 64) {
        // с таким паролем точка доступа не включится совсем, и до платы будет не добраться
        if (password.length()) SerialPrint("E", F("WIFI"), F("AP password must be 8..64 chars, access point is open"));
        ok = WiFi.softAP(name.c_str(), NULL, 6);
    } else {
        ok = WiFi.softAP(name.c_str(), password.c_str(), 6);
    }
    apUp = ok;
    if (ok)
        SerialPrint("i", F("WIFI"), "AP Mode: " + name + ", IP: " + WiFi.softAPIP().toString());
    else
        SerialPrint("E", F("WIFI"), F("AP start failed"));
    return ok;
}

static void stopAP() {
    SerialPrint("i", F("WIFI"), F("AP off"));
    WiFi.softAPdisconnect(true);
    apUp = false;
}

//------------------------------------------
// Сканирование
//------------------------------------------
static void startScan(bool forRetry) {
    scanForRetry = forRetry;
    scanAt = millis();
    scanning = WiFi.scanNetworks(true, true) == WIFI_SCAN_RUNNING;
    if (!scanning) scanDoneAt = scanAt;
}

// Список найденных сетей для веб-интерфейса, без скрытых и повторяющихся имён
static void publishScan(int count) {
    String json = "{";
    std::vector<String> names;
    for (int i = 0; i < count && names.size() < WIFI_MAX_LIST; i++) {
        String ssid = WiFi.SSID(i);
        if (ssid == "") continue;
        bool known = false;
        for (size_t k = 0; k < names.size() && !known; k++) known = names[k] == ssid;
        if (known) continue;
        if (names.size()) json += ',';
        json += '"';
        json += names.size();
        json += F("\":");
        jsonAppendString(json, ssid);
        names.push_back(ssid);
    }
    json += '}';
    ssidListHeapJson = json;
    SerialPrint("i", F("WIFI"), String(F("networks found: ")) + String(names.size()));
    sendStringToWs("ssidli", ssidListHeapJson, -1);
}

void wifiRequestScan() { scanWanted = true; }

//------------------------------------------
// Подключение
//------------------------------------------
static void beginNetwork() {
    uint8_t i = queue[queuePos];
    SerialPrint("i", F("WIFI"), String(F("ssid connect: ")) + ssids[i]);
    WiFi.begin(ssids[i].c_str(), passwords[i].c_str());
    WiFi.setOutputPower(20.5);
    attemptAt = millis();
}

// начать круг подключения к сетям из queue
static void startQueue() {
    queuePos = 0;
    refusals = 0;
    refused = false;
    setPhase(WIFI_CONNECTING);
    beginNetwork();
}

static void waitForRouter() {
    WiFi.disconnect();  // иначе SDK продолжит поиск сам и точка доступа будет недоступна
    startAPMode();
    ssids.clear();
    passwords.clear();
    queue.clear();
    setPhase(WIFI_WAITING);
    publishIp();
    if (!scanDoneAt) scanWanted = true;  // чтобы список сетей был готов, когда откроют настройки
    firstResult = true;
}

// Пробуем все сети из настроек. Первой - ту, к которой уже подключались
static void tryAll() {
    loadNetworks();
    settingsKey = readSettingsKey();
    queue.clear();
    for (size_t i = 0; i < ssids.size(); i++) {
        if (ssids[i] == "") continue;
        if (provenKey && networkKey(i) == provenKey)
            queue.insert(queue.begin(), i);
        else
            queue.push_back(i);
    }
    if (queue.empty()) {
        SerialPrint("E", F("WIFI"), F("No networks configured"));
        wrongPass = false;
        waitForRouter();
        return;
    }
    startQueue();
}

static void nextNetwork() {
    refusals = 0;
    if (++queuePos < queue.size()) {
        beginNetwork();
        return;
    }
    SerialPrint("E", F("WIFI"), F("All networks tried"));
    wrongPass = refused;
    setPasser(refused ? 1 : 0);
    waitForRouter();
}

static void onConnected() {
    // связь моргнула и вернулась сама: адрес прежний, для остальных модулей ничего не изменилось
    bool resumed = phase == WIFI_LOST && WiFi.localIP() == lastIp;
    if (phase == WIFI_CONNECTING) {
        provenKey = networkKey(queue[queuePos]);
        rememberNetwork(queue[queuePos]);
    }
    setPhase(WIFI_ONLINE);
    ssids.clear();
    passwords.clear();
    queue.clear();
    if (resumed) {
        SerialPrint("i", F("WIFI"), F("Connection restored"));
        return;
    }

    lastIp = WiFi.localIP();
    wrongPass = false;
    emptySearches = 0;
    SerialPrint("i", F("WIFI"), "http://" + lastIp.toString());
    setPasser(0);
    publishIp();

#ifdef UDP_ENABLED
    static bool udpStarted = false;
    if (!udpStarted) {
        udpStarted = true;
        udpListningInit();
        udpBroadcastInit();
    }
#endif
    createItemFromNet("onWifi", "1", 1);
    mqttInit();
    firstResult = true;
}

void wifiInit() {
    WiFi.persistent(false);  // настройки сети храним сами, во flash SDK не пишем
    WiFi.setAutoConnect(false);
    WiFi.setAutoReconnect(true);
    WiFi.mode(WIFI_STA);
    tryAll();
}

bool wifiFirstResult() { return firstResult; }

// Вызывать после сохранения настроек. Новая сеть пробуется сразу, без перезагрузки.
// Работающее подключение не рвём: новые настройки понадобятся при следующем подключении
void wifiSettingsChanged() {
    if (phase == WIFI_ONLINE || phase == WIFI_NOT_STARTED) return;
    if (readSettingsKey() == settingsKey) return;
    settingsChanged = true;
    settingsChangedAt = millis();
}

//------------------------------------------
// Один шаг
//------------------------------------------
static void stepScan(unsigned long now) {
    int count = WiFi.scanComplete();
    if (count == WIFI_SCAN_RUNNING && now - scanAt < WIFI_SCAN_MAX_MS) return;
    scanning = false;
    scanWanted = false;
    scanDoneAt = now;

    if (scanForRetry && phase == WIFI_WAITING) {
        loadNetworks();
        queue.clear();
        for (size_t i = 0; i < ssids.size(); i++) {
            bool visible = false;
            for (int k = 0; k < count && !visible; k++) visible = ssids[i] != "" && WiFi.SSID(k) == ssids[i];
            if (visible) queue.push_back(i);
        }
    }
    if (count >= 0) publishScan(count);  // при сбое сканирования оставляем прежний список
    WiFi.scanDelete();
    if (!scanForRetry || phase != WIFI_WAITING) return;
    scanForRetry = false;

    if (!queue.empty()) {
        emptySearches = 0;
        startQueue();
    } else if (++emptySearches >= WIFI_BLIND_EVERY) {
        emptySearches = 0;
        tryAll();
    } else {
        ssids.clear();
        passwords.clear();
        phaseAt = now;  // следующая пауза
    }
}

static void stepConnecting(unsigned long now) {
    unsigned long elapsed = now - attemptAt;
    if (elapsed < 1000) return;  // сразу после начала попытки виден результат прошлой
    wl_status_t status = WiFi.status();
    if (status == WL_CONNECT_FAILED || status == WL_WRONG_PASSWORD) {
        // один отказ ещё не означает неверный пароль, пробуем эту же сеть ещё раз
        if (++refusals < WIFI_REFUSALS) {
            SerialPrint("i", F("WIFI"), F("router refused connection, trying again"));
            beginNetwork();
            return;
        }
        if (networkKey(queue[queuePos]) != provenKey) {
            SerialPrint("E", F("WIFI"), F("password is not correct"));
            refused = true;
        }
        nextNetwork();
    } else if (elapsed >= WIFI_ATTEMPT_MS || (status == WL_NO_SSID_AVAIL && elapsed >= WIFI_NO_SSID_MS)) {
        nextNetwork();
    }
}

static void stepWaiting(unsigned long now) {
    bool client = getNumAPClients() > 0;
    unsigned long pause = wrongPass ? (client ? WIFI_WRONG_PASS_CLIENT_MS : WIFI_WRONG_PASS_MS)
                                    : (client ? WIFI_RETRY_CLIENT_MS : WIFI_RETRY_MS);
    if (now - phaseAt < pause) return;
    phaseAt = now;
    if (!apUp) startAPMode();  // в прошлый раз точка доступа не включилась
    // Если раньше сети из настроек прочитать не удалось (не хватило памяти), пробуем ещё раз,
    // иначе плата останется на своей точке доступа до перезагрузки
    if (!settingsKey) settingsKey = readSettingsKey();
    if (settingsKey || lastKnown) startScan(true);
}

void wifiLoop() {
    static unsigned long lastStep = 0;
    unsigned long now = millis();
    if (phase == WIFI_NOT_STARTED || now - lastStep < 100) return;
    lastStep = now;

    if (scanning) {
        stepScan(now);
        if (scanning) return;  // во время сканирования подключаться нельзя
        now = millis();
    }

    bool connected = WiFi.status() == WL_CONNECTED;

    if (phase == WIFI_ONLINE) {
        if (!connected) {
            SerialPrint("E", F("WIFI"), F("✖ Lost WiFi connection"));
            wifiUptime = 0;
            setPhase(WIFI_LOST);
            return;
        }
        // точка доступа больше не нужна; если на ней кто-то сидит, даём время увидеть новый адрес платы
        if (apUp && now - phaseAt >= (getNumAPClients() ? WIFI_AP_KEEP_CLIENT_MS : WIFI_AP_KEEP_MS)) stopAP();

        // Wi-Fi «подключён», а данные не идут: так бывает после сбоя роутера. Сам Wi-Fi тогда не переподключится никогда.
        // Признак - MQTT долго не может подключиться. Если сломан сам брокер, переподключение лишь ненадолго прервёт связь
        static unsigned long mqttOkAt = 0, mqttCheckAt = 0;
        if (now - mqttCheckAt >= 60000UL) {
            mqttCheckAt = now;
            if (mqttIsConnect() || jsonReadStr(settingsFlashJson, F("mqttServer"), false) == "" || now - phaseAt < WIFI_MQTT_STUCK_MS)
                mqttOkAt = now;
            else if (now - mqttOkAt >= WIFI_MQTT_STUCK_MS) {
                SerialPrint("E", F("WIFI"), F("MQTT не подключается 15 минут, переподключаю Wi-Fi"));
                mqttOkAt = now;
                WiFi.disconnect();
                setPhase(WIFI_LOST);
                return;
            }
        }
    } else if (connected) {
        onConnected();
        return;
    }

    if (settingsChanged && now - settingsChangedAt >= WIFI_SETTINGS_DELAY_MS) {
        settingsChanged = false;
        if (phase != WIFI_ONLINE) {
            SerialPrint("i", F("WIFI"), F("Network settings changed"));
            setPasser(0);
            tryAll();
            return;
        }
    }

    switch (phase) {
        case WIFI_CONNECTING:
            stepConnecting(now);
            break;
        case WIFI_LOST:
            if (now - phaseAt >= WIFI_SELF_RECOVERY_MS) tryAll();
            break;
        case WIFI_WAITING:
            stepWaiting(now);
            break;
        default:
            break;
    }

    // список сетей для веб-интерфейса. Во время подключения не сканируем, это его прервёт
    if (scanWanted && !scanning && (phase == WIFI_ONLINE || phase == WIFI_WAITING)) {
        scanWanted = false;
        if (!scanDoneAt || now - scanDoneAt >= WIFI_SCAN_FRESH_MS) startScan(false);
    }
}
#endif
