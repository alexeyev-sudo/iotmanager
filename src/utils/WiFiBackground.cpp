// Фоновое подключение к Wi-Fi для ESP8266 (WIFI_BACKGROUND в Const.h).
//
// Здесь нет ни одного ожидания: wifiLoop() вызывается из loop() и каждый раз делает один короткий шаг.
// Пока роутера нет, реле, датчики, сценарии и веб-интерфейс продолжают работать.
//
// Порядок работы:
//   CONNECTING - перебираем сети из настроек;
//   ONLINE     - сеть есть;
//   LOST       - связь пропала, несколько секунд ждём, пока она вернётся сама;
//   WAITING    - ни одна сеть не подошла: включена своя точка доступа, время от времени ищем роутер;
//   RADIO_OFF  - несколько кругов подряд неудачны: Wi-Fi и точка доступа на секунду выключены полностью, потом
//                подключаемся без точки доступа и дольше обычного, как при включении платы. Не вышло - WAITING.
//
// Каждый круг ожидания обязан чем-то закончиться: подключением, неудачным поиском или неудачной попыткой. Неудачи
// считает failedRounds, по нему перезапускается радио. Тогда ни одна ошибка SDK не оставит плату в точке доступа навсегда.

#include "utils/WiFiUtils.h"
#include "utils/WiFiLog.h"
#ifdef WIFI_BACKGROUND
#include "DeviceList.h"
#include "WsServer.h"

#define WIFI_ATTEMPT_MS 20000UL          // сколько ждём подключения к одной сети
#define WIFI_NO_SSID_MS 10000UL          // сети нет в эфире: дольше этого не ждём
#define WIFI_REFUSALS 3                  // сколько отказов подряд считать ошибкой пароля
#define WIFI_SELF_RECOVERY_MS 10000UL    // после потери связи ждём, пока она восстановится сама
#define WIFI_RETRY_MS 30000UL            // пауза между поисками роутера
#define WIFI_RETRY_CLIENT_MS 60000UL     // то же, если к точке доступа кто-то подключен
#define WIFI_RARE_AFTER_MS 3600000UL     // сети не видно столько времени: роутер, похоже, сломан, и замена может занять дни
#define WIFI_RETRY_RARE_MS 300000UL      // тогда ищем её реже, а точка доступа почти не прерывается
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
#define WIFI_RESTART_ROUNDS 5            // после скольких неудачных кругов подряд перезапускать радио
#define WIFI_RESTART_ROUNDS_MAX 20       // роутера долго нет: перезапускаем всё реже, чтобы точка доступа не пропадала часто
#define WIFI_RESTART_CLIENT_MS 900000UL  // если к точке доступа кто-то подключен, откладываем перезапуск, но не дольше
#define WIFI_RADIO_OFF_MS 1000UL         // сколько радио выключено
#define WIFI_LONG_ATTEMPT_MS 60000UL     // первая попытка после перезапуска радио
#define WIFI_LONG_NO_SSID_MS 30000UL
#define WIFI_REFUSAL_PAUSE_MS 5000UL     // пауза после отказов в долгой попытке
#define WIFI_PROVEN_REFUSED_ROUNDS 3     // столько кругов отказа с проверенным паролем - показываем, что пароль мог смениться

enum WifiPhase : uint8_t { WIFI_NOT_STARTED, WIFI_CONNECTING, WIFI_ONLINE, WIFI_LOST, WIFI_WAITING, WIFI_RADIO_OFF };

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

static unsigned long seenAt = 0;    // когда сеть последний раз была видна
static uint8_t failedRounds = 0;    // неудачных кругов подряд
static uint8_t restartRounds = WIFI_RESTART_ROUNDS;  // при скольких перезапускать радио
static unsigned long restartDueAt = 0;  // с какого времени перезапуск ждёт, пока отключится клиент точки доступа
static bool longAttempt = false;    // первая попытка после перезапуска радио
static unsigned long networkAt = 0; // когда начали пробовать текущую сеть, вместе с повторами

// сеть и пароль последнего удачного подключения (хэш), после включения берётся из WIFI_LAST_FILE. Если роутер отказал
// с ними же, дело скорее не в пароле: так бывает, пока роутер перезагружается, или при слабом сигнале
static uint32_t provenKey = 0;
static bool provenRefused = false;        // в этом круге отказали и с ними
static uint8_t provenRefusedRounds = 0;
static uint32_t settingsKey = 0;    // с какими настройками сетей подключаемся
static IPAddress lastIp;

static bool settingsChanged = false;
static unsigned long settingsChangedAt = 0;

static bool scanning = false;
static bool scanWanted = false;     // список сетей запросили из веб-интерфейса
static bool scanForRetry = false;   // по результату сканирования решаем, пробовать ли подключиться
static unsigned long scanAt = 0;
static unsigned long scanDoneAt = 0;

static uint32_t networkKey(const String& ssid, const String& password) {
    uint32_t key = hashFNV1a(ssid + "\n" + password);
    return key ? key : 1;
}

static uint32_t networkKey(uint8_t i) { return networkKey(ssids[i], passwords[i]); }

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
    String ssid, pass;
    lastKnown = readLastNetwork(ssid, pass);
    if (!lastKnown) return;
    if (!provenKey) provenKey = networkKey(ssid, pass);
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
    writeLastNetwork(ssids[i], passwords[i]);
    lastKnown = true;
}

static uint32_t readSettingsKey() {
    std::vector<String> names, words;
    readNetworks(names, words);
    uint32_t key = 0;
    for (size_t i = 0; i < names.size(); i++)
        if (names[i] != "") key = key * 31 + hashFNV1a(names[i] + "\n" + words[i]);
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
    if (ok) {
        SerialPrint("i", F("WIFI"), "AP Mode: " + name + ", IP: " + WiFi.softAPIP().toString());
    } else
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
static void finishScan(int count, unsigned long now);

static void startScan(bool forRetry) {
    scanForRetry = forRetry;
    scanAt = millis();
    scanning = WiFi.scanNetworks(true, true) == WIFI_SCAN_RUNNING;
    // Поиск не начался. Это тоже неудачный поиск: раньше здесь круг обрывался, счётчик не рос, и если поиск не
    // начинался ни разу, плата оставалась в точке доступа до перезагрузки
    if (!scanning) finishScan(WIFI_SCAN_FAILED, scanAt);
}

// Если SDK не сообщил о конце поиска, ядро до перезагрузки считает, что тот ещё идёт, и новых не начинает.
// Сбрасываем эту отметку, когда радио выключено и сообщать уже некому
struct ScanState : public ESP8266WiFiScanClass {
    static void reset() { _scanStarted = false; }
};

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
static void beginNetwork(bool again = false) {
    uint8_t i = queue[queuePos];
    if (!again) {
        networkAt = millis();
        wifiLogAttempt();
    }
    SerialPrint("i", F("WIFI"), String(F("ssid connect: ")) + ssids[i]);
    WiFi.begin(ssids[i].c_str(), passwords[i].c_str());
    WiFi.setOutputPower(20.5);
    attemptAt = millis();
}

// начать круг подключения к сетям из queue
static void startQueue() {
    queuePos = 0;
    refusals = 0;
    refused = provenRefused = false;
    setPhase(WIFI_CONNECTING);
    beginNetwork();
}

static void waitForRouter() {
    longAttempt = false;
    WiFi.disconnect();  // иначе SDK продолжит поиск сам и точка доступа будет недоступна
    if (startAPMode()) wifiLogAp();  // точка доступа могла остаться включённой с прошлого обрыва
    ssids.clear();
    passwords.clear();
    queue.clear();
    setPhase(WIFI_WAITING);
    publishIp();
    if (!scanDoneAt) scanWanted = true;  // чтобы список сетей был готов, когда откроют настройки
    firstResult = true;
}

static void roundFailed() {
    if (failedRounds < 255) failedRounds++;
}

// Добавить сеть в очередь. Первой идёт та, к которой уже подключались, если она есть в настройках. Когда её там нет
// (сеть сменили), она остаётся последней: иначе плата вернулась бы в старую сеть вместо новой
static void enqueue(uint8_t i) {
    if (i < settingsNets && provenKey && networkKey(i) == provenKey)
        queue.insert(queue.begin(), i);
    else
        queue.push_back(i);
}

// Пробуем все сети из настроек
static void tryAll() {
    loadNetworks();
    settingsKey = readSettingsKey();
    queue.clear();
    for (size_t i = 0; i < ssids.size(); i++) {
        if (ssids[i] != "") enqueue(i);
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
    wifiLogAttemptFailed();
    refusals = 0;
    if (++queuePos < queue.size()) {
        beginNetwork();
        return;
    }
    SerialPrint("E", F("WIFI"), F("All networks tried"));
    wrongPass = refused;
    if (!provenRefused) provenRefusedRounds = 0;
    else if (provenRefusedRounds < 255) provenRefusedRounds++;
    // пароль на роутере могли сменить: подсказку показываем, но пробуем так же часто
    setPasser(refused || provenRefusedRounds >= WIFI_PROVEN_REFUSED_ROUNDS ? 1 : 0);
    roundFailed();
    waitForRouter();
}

// Полный перезапуск Wi-Fi без перезагрузки платы. Дальше - WIFI_RADIO_OFF в wifiLoop()
static void restartRadio() {
    SerialPrint("i", F("WIFI"), F("restarting radio"));
    wifiLogRadio();
    failedRounds = 0;
    restartRounds = min(restartRounds * 2, WIFI_RESTART_ROUNDS_MAX);
    restartDueAt = 0;
    emptySearches = 0;
    wrongPass = false;
    if (apUp) stopAP();
    WiFi.forceSleepBegin();  // так же радио выключено, пока плата загружается; WiFi.mode() его разбудит
    ScanState::reset();
    setPhase(WIFI_RADIO_OFF);
}

static void onConnected() {
    // связь моргнула и вернулась сама: адрес прежний, для остальных модулей ничего не изменилось
    bool resumed = phase == WIFI_LOST && WiFi.localIP() == lastIp;
    if (phase == WIFI_CONNECTING) {
        provenKey = networkKey(queue[queuePos]);
        rememberNetwork(queue[queuePos]);
    }
    setPhase(WIFI_ONLINE);
    wifiLogBack();
    seenAt = millis();
    failedRounds = 0;
    restartRounds = WIFI_RESTART_ROUNDS;
    restartDueAt = 0;
    longAttempt = false;
    provenRefusedRounds = 0;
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
    static WiFiEventHandler onJoined, onLeft;  // пока они живы, события приходят
    onJoined = WiFi.onStationModeConnected([](const WiFiEventStationModeConnected&) { wifiLogJoined(); });
    onLeft = WiFi.onStationModeDisconnected([](const WiFiEventStationModeDisconnected& e) { wifiLogReason(e.reason); });
    wifiLogStart();
    seenAt = millis();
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
// count - сколько сетей найдено, меньше 0 - поиск не начался, сорвался или завис
static void finishScan(int count, unsigned long now) {
    scanning = false;
    scanWanted = false;
    scanDoneAt = now;
    bool retry = scanForRetry && phase == WIFI_WAITING;
    scanForRetry = false;

    if (retry) {
        loadNetworks();
        queue.clear();
        for (size_t i = 0; i < ssids.size(); i++) {
            bool visible = false;
            for (int k = 0; k < count && !visible; k++) visible = ssids[i] != "" && WiFi.SSID(k) == ssids[i];
            if (visible) enqueue(i);
        }
        wifiLogScan(count, !queue.empty());
    }
    if (count >= 0) publishScan(count);  // при сбое сканирования оставляем прежний список
    else SerialPrint("E", F("WIFI"), F("scan failed"));
    WiFi.scanDelete();
    if (!retry) return;

    if (!queue.empty()) {
        seenAt = now;
        emptySearches = 0;
        startQueue();
        return;
    }
    // Не нашли ни одной сети - скорее всего, поиск не работает, на него не рассчитываем: вслепую пробуем вдвое чаще
    emptySearches += count > 0 ? 1 : 2;
    if (emptySearches >= WIFI_BLIND_EVERY) {
        emptySearches = 0;
        tryAll();
        return;
    }
    roundFailed();
    ssids.clear();
    passwords.clear();
    phaseAt = now;  // следующая пауза
}

static void stepScan(unsigned long now) {
    int count = WiFi.scanComplete();
    if (count == WIFI_SCAN_RUNNING && now - scanAt < WIFI_SCAN_MAX_MS) return;
    finishScan(count, now);
}

static void stepConnecting(unsigned long now) {
    unsigned long elapsed = now - attemptAt;
    if (elapsed < 1000) return;  // сразу после начала попытки виден результат прошлой
    wl_status_t status = WiFi.status();
    bool patient = longAttempt && queuePos == 0;
    if (status == WL_CONNECT_FAILED || status == WL_WRONG_PASSWORD) {
        bool proven = networkKey(queue[queuePos]) == provenKey;
        bool insist = patient && proven && now - networkAt < WIFI_LONG_ATTEMPT_MS;
        // один отказ ещё не означает неверный пароль, пробуем эту же сеть ещё раз
        if (refusals < WIFI_REFUSALS) refusals++;
        if (refusals < WIFI_REFUSALS || insist) {
            if (refusals >= WIFI_REFUSALS && elapsed < WIFI_REFUSAL_PAUSE_MS) return;
            SerialPrint("i", F("WIFI"), F("router refused connection, trying again"));
            beginNetwork(true);
            return;
        }
        if (proven) {
            provenRefused = true;
        } else {
            SerialPrint("E", F("WIFI"), F("password is not correct"));
            refused = true;
        }
        nextNetwork();
    } else if ((patient ? now - networkAt >= WIFI_LONG_ATTEMPT_MS : elapsed >= WIFI_ATTEMPT_MS) ||
               (status == WL_NO_SSID_AVAIL && elapsed >= (patient ? WIFI_LONG_NO_SSID_MS : WIFI_NO_SSID_MS))) {
        nextNetwork();
    }
}

static void stepWaiting(unsigned long now) {
    bool client = getNumAPClients() > 0;
    unsigned long pause = wrongPass ? (client ? WIFI_WRONG_PASS_CLIENT_MS : WIFI_WRONG_PASS_MS)
                                    : (client ? WIFI_RETRY_CLIENT_MS : WIFI_RETRY_MS);
    if (now - seenAt >= WIFI_RARE_AFTER_MS && pause < WIFI_RETRY_RARE_MS) pause = WIFI_RETRY_RARE_MS;
    // роутер раз за разом не принимает проверенный пароль: похоже, его сменили, и на точке доступа вводят новый
    if (client && provenRefusedRounds >= WIFI_PROVEN_REFUSED_ROUNDS && pause < WIFI_RETRY_RARE_MS) pause = WIFI_RETRY_RARE_MS;
    if (now - phaseAt < pause) return;
    phaseAt = now;
    wrongPass = false;  // эту паузу уже выдержали: если поиск сеть не найдёт, следующий будет через обычную
    if (!apUp && startAPMode()) wifiLogAp();  // в прошлый раз точка доступа не включилась
    // Если раньше сети из настроек прочитать не удалось (не хватило памяти), пробуем ещё раз,
    // иначе плата останется на своей точке доступа до перезагрузки
    if (!settingsKey) settingsKey = readSettingsKey();
    if (!settingsKey && !lastKnown) return;

    if (failedRounds >= restartRounds) {
        // клиент, возможно, исправляет настройки. Но ждать его бесконечно нельзя: телефон цепляется к точке доступа и сам
        if (client && !restartDueAt) restartDueAt = timeMark();
        if (!client || millis() - restartDueAt >= WIFI_RESTART_CLIENT_MS) {  // не now: отметка может быть новее
            restartRadio();
            return;
        }
    }
    startScan(true);
}

void wifiLoop() {
    static unsigned long lastStep = 0;
    unsigned long now = millis();
    if (phase == WIFI_NOT_STARTED || now - lastStep < 100) return;
    lastStep = now;
    wifiLogLoop();

    if (phase == WIFI_RADIO_OFF) {
        if (now - phaseAt < WIFI_RADIO_OFF_MS) return;
        WiFi.mode(WIFI_STA);
        WiFi.setAutoReconnect(true);
        longAttempt = true;
        tryAll();
        return;
    }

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
            seenAt = now;
            wifiLogLost();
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
                seenAt = now;
                wifiLogLost(WIFI_FAIL_MQTT);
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
            seenAt = now;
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
