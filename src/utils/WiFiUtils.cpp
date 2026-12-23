#include "utils/WiFiUtils.h"
#include "utils/WiFiLog.h"
#include <vector>
#if defined(ESP32)
#include <esp_task_wdt.h>
#include <esp_wifi.h>
#endif
#include "DebugTrace.h"
#define TRIESONE 20 // количество секунд ожидания подключения к одной сети из несколких
#define WRONG_PASS_RETRY_MS 120000UL   // пауза перед повторным подключением после ошибки пароля, мс
#define WRONG_PASS_CLIENT_MS 900000UL  // то же, если к точке доступа кто-то подключен (возможно, исправляет настройки), мс
#define WRONG_PASS_TRIES 3             // сколько отказов подряд считать ошибкой пароля
#define TRIES 30    // количество секунд ожидания подключения сети если она одна
#define WIFI_LAST_FILE "wifi_last.json"  // последняя сеть, к которой плата подключилась

#if defined(esp32_wifirep)
#include "lwip/lwip_napt.h"
// #include "lwip/ip_route.h"
#define PROTO_TCP 6
#define PROTO_UDP 17

IPAddress stringToIp(String strIp)
{
  IPAddress ip;
  ip.fromString(strIp);
  return ip;
}
#endif
void addPortMap(String TCP_UDP, String maddr, u16_t mport, String daddr, u16_t dport)
{
#if defined(esp32_wifirep)
  uint8_t tcp_udp;
  if (TCP_UDP == "TCP")
    tcp_udp = PROTO_TCP;
  else if (TCP_UDP == "UDP")
    tcp_udp = PROTO_UDP;
  else
    SerialPrint("E", "WIFI", "Add port map: ERROR, Must be 'TCP' or 'UDP'");

  ip_portmap_add(tcp_udp, stringToIp(maddr), mport, stringToIp(daddr), dport);
  SerialPrint("i", "WIFI", "Add port map: " + String(tcp_udp) + ", " + maddr + ":" + String(mport) + " -> " + daddr + ":" + String(dport));
#else
  SerialPrint("E", "WIFI", F("Add port map: ERROR, change board to esp32_wifirep"));
#endif
}



// Читает сети из настроек. Паролей всегда не меньше, чем сетей: недостающий пароль считаем пустым (открытая сеть)
void readNetworks(std::vector<String> &ssids, std::vector<String> &passwords)
{
  jsonReadArray(settingsFlashJson, F("routerssid"), ssids);
  jsonReadArray(settingsFlashJson, F("routerpass"), passwords);
  if (passwords.size() < ssids.size())
  {
    SerialPrint("i", "WIFI", String(F("networks: ")) + String(ssids.size()) + F(", passwords: ") + String(passwords.size()) + F(", missing ones are empty"));
    passwords.resize(ssids.size());
  }
}

bool readLastNetwork(String &ssid, String &password)
{
  String text = FileFS.exists(filepath(F(WIFI_LAST_FILE))) ? readFile(F(WIFI_LAST_FILE), 300) : String();
  if (!text.startsWith("{") || !jsonRead(text, F("ssid"), ssid, false) || ssid == "") return false;
  jsonRead(text, F("pass"), password, false);
  return true;
}

void writeLastNetwork(const String &ssid, const String &password)
{
  String json = F("{\"ssid\":");
  jsonAppendString(json, ssid);
  json += F(",\"pass\":");
  jsonAppendString(json, password);
  json += '}';
  if (readFile(F(WIFI_LAST_FILE), 300) == json) return;  // flash не изнашиваем
  writeFile(F(WIFI_LAST_FILE), json);
}

#ifdef WIFI_ASYNC
std::vector<String> _ssidList;
std::vector<String> _passwordList;
// номер сети, для перебирания в момент подключения к сетям из массива
volatile uint8_t currentNetwork = 0;
volatile bool wifiConnecting = false;
volatile uint8_t connectionAttempts = 0;
//------------------------------------------
// Обработчики событий Wi-Fi
//------------------------------------------
// Обработчик событий Wi-Fi на ESP32 работает в отдельной задаче, а элементы, MQTT, задачи ts, настройки и страницы -
// в loop(). Раньше он сам создавал элементы и запускал MQTT, и при переподключении в любой момент могла испортиться
// память. Теперь он только отмечает событие, а обрабатывает его wifiEventsLoop() из loop()
#define WIFI_EV_GOT_IP 1
#define WIFI_EV_LOST 2
#define WIFI_EV_SCAN 4
#define WIFI_LOST_GRACE_MS 10000UL  // связь моргнула: столько ждём, пока она вернётся сама, и лишь потом включаем точку доступа
static volatile uint32_t wifiEvents = 0;
static unsigned long wifiLostAt = 0;

// Возврат из точки доступа. Каждый поиск роутера обязан чем-то закончиться: подключением или searchFailed().
// Неудачи считает failedRounds, и после нескольких подряд радио перезапускается целиком, без перезагрузки платы.
// На ESP8266 то же самое делает WiFiBackground.cpp
#define WIFI_REFUSAL_S 3                 // не чаще: после отказа ядро пробует ещё раз само
#define WIFI_PROVEN_REFUSED_ROUNDS 3
#define WIFI_RETRY_CLIENT_MS 60000UL     // пауза между поисками, если к точке доступа кто-то подключен
#define WIFI_SETTINGS_DELAY_MS 1500UL    // после сохранения настроек даём уйти ответу браузеру
#define WIFI_REASON_REFUSED 202
#define WIFI_BLIND_EVERY 4               // каждый N-й неудачный поиск пробуем подключиться, даже если сети не видно
#define WIFI_RESTART_ROUNDS 5            // после скольких неудачных кругов подряд перезапускать радио
#define WIFI_RESTART_ROUNDS_MAX 20       // роутера долго нет: перезапускаем всё реже, чтобы точка доступа не пропадала часто
#define WIFI_RESTART_CLIENT_MS 900000UL  // если к точке доступа кто-то подключен, откладываем перезапуск, но не дольше
#define WIFI_RADIO_OFF_MS 1000UL
#define WIFI_RARE_AFTER_MS 3600000UL     // сети не видно столько времени: роутер, похоже, сломан, и замена может занять дни
#define WIFI_RETRY_RARE_MS 300000UL      // тогда ищем её реже, а точка доступа почти не прерывается
#define TRIES_LONG 60                    // первая попытка после перезапуска радио, с
static bool wifiOnline = false;          // есть адрес от роутера
static bool retryScan = false;           // ищем роутер, результата ещё нет
static bool apWrongPass = false;         // круг закончился отказом с непроверенным паролем
static unsigned long apPauseAt = 0;
static bool roundRefused = false, provenRefused = false;  // в этом круге отказали: с новым паролем, с проверенным
static uint8_t provenRefusedRounds = 0;
static uint8_t refusals = 0, beginAt = 0;
static uint8_t emptySearches = 0, failedRounds = 0, restartRounds = WIFI_RESTART_ROUNDS;
static unsigned long restartDueAt = 0, radioOffAt = 0;
static bool longAttempt = false;
static bool attemptProven = false;       // к этой сети с этим паролем уже подключались
static volatile bool wifiRefused = false;  // роутер отказал. По WiFi.status() судить нельзя: отказ остаётся в нём и после WiFi.begin()
static unsigned long settingsChangedAt = 0;
static unsigned long seenAt = 0, searchAt = 0;  // когда сеть последний раз была видна и когда её искали

static bool networksConfigured()
{
  for (size_t i = 0; i < _ssidList.size(); i++)
    if (_ssidList[i] != "") return true;
  return false;
}

static void loadNetworks()
{
  _ssidList.clear();
  _passwordList.clear();
  readNetworks(_ssidList, _passwordList);
}

static void startRound()
{
  currentNetwork = 0;
  connectionAttempts = 0;
  roundRefused = provenRefused = false;
  connectToNextNetwork();
}

static void roundFailed()
{
  if (failedRounds < 255) failedRounds++;
}

static void searchFailed(int count)
{
  retryScan = false;
  wifiLogScan(count, false);
  loadNetworks();
  if (!networksConfigured()) return;
  // поиск не нашёл ничего совсем: скорее всего, он не работает, вслепую пробуем вдвое чаще
  emptySearches += count > 0 ? 1 : 2;
  if (emptySearches < WIFI_BLIND_EVERY)
  {
    roundFailed();
    return;
  }
  emptySearches = 0;
  startRound();
}

static void restartRadio()
{
  SerialPrint("i", "WIFI", "restarting radio");
  wifiLogRadio();
  failedRounds = 0;
  restartRounds = min(restartRounds * 2, WIFI_RESTART_ROUNDS_MAX);
  restartDueAt = 0;
  emptySearches = 0;
  retryScan = false;
  ts.remove(WIFI_SCAN);
  WiFi.scanDelete();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_OFF);
  radioOffAt = timeMark();  // дальше - в wifiEventsLoop()
}

// Каждые 30 секунд, пока включена точка доступа
static void apTick()
{
  if (wifiConnecting || radioOffAt || isNetworkActive()) return;
  bool client = getNumAPClients() > 0;
  // Ошибка пароля бывает ложной (например, роутер перезагружается), поэтому поиск сети не прекращаем.
  // Но пробуем реже, а если к точке доступа кто-то подключен, то ещё реже, чтобы не мешать исправить настройки.
  // Ждать бесконечно нельзя: телефон, который сам цепляется к точке доступа, не давал бы плате вернуться в сеть
  if (apWrongPass && millis() - apPauseAt < (client ? WRONG_PASS_CLIENT_MS : WRONG_PASS_RETRY_MS)) return;
  apWrongPass = false;
  // Сети давно не видно, или роутер раз за разом не принимает проверенный пароль (похоже, его сменили, и на точке
  // доступа вводят новый): не мешаем
  unsigned long pause = client ? WIFI_RETRY_CLIENT_MS : 0;
  if (millis() - seenAt >= WIFI_RARE_AFTER_MS || (client && provenRefusedRounds >= WIFI_PROVEN_REFUSED_ROUNDS)) pause = WIFI_RETRY_RARE_MS;
  if (searchAt && millis() - searchAt + 1000 < pause) return;  // задача приходит раз в 30 секунд, не точно
  if (retryScan)
  { // за 30 секунд прошлый поиск ничем не закончился
    searchFailed(-1);
    return;
  }
  if (failedRounds >= restartRounds)
  {
    if (client && !restartDueAt) restartDueAt = timeMark();
    if (!client || millis() - restartDueAt >= WIFI_RESTART_CLIENT_MS)
    {
      restartRadio();
      return;
    }
  }
  searchAt = timeMark();
  retryScan = true;
  ScanAsync();
}

void WiFiEvent(arduino_event_t *event)
{
  switch (event->event_id)
  {
#if defined(LIBRETINY) || defined(esp32c6_4mb) || defined(esp32c6_8mb)
  case ARDUINO_EVENT_WIFI_STA_GOT_IP:
#else
  case SYSTEM_EVENT_STA_GOT_IP:
#endif
    __atomic_or_fetch(&wifiEvents, WIFI_EV_GOT_IP, __ATOMIC_SEQ_CST);
    break;
#if defined(LIBRETINY) || defined(esp32c6_4mb) || defined(esp32c6_8mb)
  case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
#else
  case SYSTEM_EVENT_STA_DISCONNECTED:
#endif
    wifiLogReason(event->event_info.wifi_sta_disconnected.reason);
    if (event->event_info.wifi_sta_disconnected.reason == WIFI_REASON_REFUSED) wifiRefused = true;
    __atomic_or_fetch(&wifiEvents, WIFI_EV_LOST, __ATOMIC_SEQ_CST);
    break;
#if defined(LIBRETINY) || defined(esp32c6_4mb) || defined(esp32c6_8mb)
  case ARDUINO_EVENT_WIFI_SCAN_DONE:
#else
  case SYSTEM_EVENT_SCAN_DONE:
#endif
    __atomic_or_fetch(&wifiEvents, WIFI_EV_SCAN, __ATOMIC_SEQ_CST);
    break;
  case ARDUINO_EVENT_WIFI_STA_CONNECTED:
    wifiLogJoined();
    break;
  default:
    break;
  }
}

void wifiEventsLoop()
{
  wifiLogLoop();
  if (radioOffAt && millis() - radioOffAt >= WIFI_RADIO_OFF_MS)
  { // точку доступа пока не включаем: так подключиться проще, как при включении платы
    radioOffAt = 0;
    WiFi.mode(WIFI_STA);
    longAttempt = true;
    loadNetworks();
    startRound();
  }
  if (settingsChangedAt && millis() - settingsChangedAt >= WIFI_SETTINGS_DELAY_MS)
  {
    settingsChangedAt = 0;
    std::vector<String> ssids, passwords;
    readNetworks(ssids, passwords);
    if (!isNetworkActive() && (ssids != _ssidList || passwords != _passwordList)) WiFiUtilsItit();
  }
  uint32_t ev = __atomic_exchange_n(&wifiEvents, 0, __ATOMIC_SEQ_CST);
  if (ev & WIFI_EV_GOT_IP)
  {
    wifiLostAt = 0;
    SerialPrint("i", "WIFI", "Connected to AP: " + WiFi.SSID());
    // wifiReconnectTicker.detach();
    ts.remove(WIFI_SCAN);
    ts.remove(WIFI_CONN);
    wifiOnline = true;
    wifiConnecting = false;
    currentNetwork = 0;
    connectionAttempts = 0;
    retryScan = apWrongPass = longAttempt = false;
    emptySearches = failedRounds = provenRefusedRounds = 0;
    restartRounds = WIFI_RESTART_ROUNDS;
    restartDueAt = 0;
    seenAt = millis();
    wifiLogBack();
    if (WiFi.SSID() != "") writeLastNetwork(WiFi.SSID(), WiFi.psk());
#ifdef LIBRETINY
    SerialPrint("i", "WIFI", "http://" + ipToString(WiFi.localIP()));
    jsonWriteStr(settingsFlashJson, "ip", ipToString(WiFi.localIP()));
#else
    SerialPrint("i", "WIFI", "http://" + WiFi.localIP().toString());
    jsonWriteStr(settingsFlashJson, "ip", WiFi.localIP().toString());
#endif
    createItemFromNet("onWifi", "1", 1);
    jsonWriteInt(errorsHeapJson, "passer", 0);  // подключились, значит пароль верный
    // запускаем MQTT
    mqttInit();
    SerialPrint("i", F("WIFI"), F("Network Init"));

    bool postMsgTelegram;
    if (!jsonRead(settingsFlashJson, "debugTraceMsgTlgrm", postMsgTelegram, false)) postMsgTelegram = 1;
    sendDebugTraceAndFreeMemory(postMsgTelegram);

    // Отключаем AP при успешном подключении
    WiFi.softAPdisconnect(true);
  }
  if (ev & WIFI_EV_LOST)
  {
    // Отключились от STA. Во время подключения попытки считает checkConnection(), таймер здесь не трогаем
    SerialPrint("i", "WIFI", "Disconnected from STA");
#if defined(ESP32) && ESP_ARDUINO_VERSION_MAJOR < 3
    // После отключения с причиной 2 ядро 2.x оставляет состояние "подключено" и само уже не подключается
    wifi_ap_record_t ap;
    if (WiFi.status() == WL_CONNECTED && esp_wifi_sta_get_ap_info(&ap) != ESP_OK) WiFiSTAClass::_setStatus(WL_DISCONNECTED);
#endif
  }
  // Смотрим на состояние, а не на событие: если роутер отозвал адрес, события об отключении не бывает
  if (wifiOnline && WiFi.status() != WL_CONNECTED)
  {
    wifiOnline = false;
    wifiUptime = 0;
    seenAt = millis();
    if (!wifiConnecting) wifiLostAt = timeMark();  // иначе это мы сами подключаемся к сети из новых настроек
    wifiLogLost();
  }
  if (wifiLostAt && millis() - wifiLostAt >= WIFI_LOST_GRACE_MS)
  { // связь не вернулась сама: пробуем все сети, не вышло - точка доступа
    wifiLostAt = 0;
    sendDebugTraceAndFreeMemory(false);
    loadNetworks();
    startRound();
  }
  if (ev & WIFI_EV_SCAN)
  {
    if (WiFi.scanComplete() >= 0) {
      Serial.println("Valid Scan completed");
      handleScanResults();
      WiFi.scanDelete(); // Очищаем только при успешном сканировании
    } else {
      if (retryScan) searchFailed(-1);
      //Serial.println("Empty scan or error");
      //WiFi.scanDelete(); // Принудительная очистка буфера
    }
    // Завершилось сканирование сетей
    //Serial.println("Scan completed");
    //handleScanResults();
  }
}

//------------------------------------------
// Обработка результатов сканирования
//------------------------------------------
void handleScanResults()
{
  ssidListHeapJson = "{}";
  _ssidList.clear();
  _passwordList.clear();
  readNetworks(_ssidList, _passwordList);
  int16_t numNetworks = WiFi.scanComplete();
  if (numNetworks <= 0)
  {
    SerialPrint("i", "WIFI", "no networks found");
    if (retryScan) searchFailed(0);
    return;
  }

  // Ищем известные сети
  int connectNumNet = -1;
  // SerialPrint("i", "WIFI", "Count found: "+numNetworks);
  for (int n = 0; n < numNetworks; ++n)
  {
    String ssid = WiFi.SSID(n);
    jsonWriteStr_(ssidListHeapJson, String(n), ssid);
    for (size_t i = 0; i < _ssidList.size(); i++)
    {
      if (ssid == _ssidList[i])
      {
        Serial.printf("Found known network: %s\n", ssid.c_str());
        if (connectNumNet < 0)
          connectNumNet = i;
      }
    }
    // if
  }
  sendStringToWs("ssidli", ssidListHeapJson, -1);  
  SerialPrint("i", "WIFI", "Scan Found: " + ssidListHeapJson);
  bool retry = retryScan;
  retryScan = false;
  if (connectNumNet >= 0 && !isNetworkActive() && !wifiConnecting && !radioOffAt)
  {
    // ts.remove(WIFI_SCAN);
    if (retry) wifiLogScan(numNetworks, true);
    seenAt = millis();
    emptySearches = 0;
    startRound();
  }
  else if (retry)
    searchFailed(numNetworks);
  // checkConnection();
  // connectToSTA(_ssidList[connectNumNet], _passwordList[connectNumNet]);
  WiFi.scanDelete();
}

void wifiSettingsChanged()
{
  settingsChangedAt = timeMark();
}

void WiFiUtilsItit()
{
#if !defined LIBRETINY
#if defined(esp32c6_4mb) || defined(esp32c6_8mb)
  WiFi.setAutoReconnect(false);
#else
  WiFi.setAutoConnect(false);
#endif
  WiFi.persistent(true); // Сохраняет текущую сеть при сканировании
  WiFi.setSleep(true);
#endif
  WiFi.mode(WIFI_STA);
  static bool started = false;
  if (!started)
  { // функцию вызывают и после смены сети в настройках, обработчик нужен один
    started = true;
    WiFi.onEvent(WiFiEvent);
    wifiLogStart();
  }
  radioOffAt = wifiLostAt = restartDueAt = searchAt = settingsChangedAt = 0;
  restartRounds = WIFI_RESTART_ROUNDS;
  provenRefusedRounds = 0;
  seenAt = millis();
  retryScan = apWrongPass = longAttempt = false;
  emptySearches = failedRounds = 0;
  loadNetworks();

  if (!networksConfigured())
  {
    SerialPrint("E", "WIFI", "No networks configured");
    startAPMode();
    return;
  }
  startRound();
}

void connectToNextNetwork()
{
  // все сети перебрали
  if (currentNetwork >= _ssidList.size())
  {
    SerialPrint("i", "WIFI", "All networks tried");
    ts.remove(WIFI_CONN);
    longAttempt = false;
    apWrongPass = roundRefused;
    apPauseAt = millis();
    if (!provenRefused) provenRefusedRounds = 0;
    else if (provenRefusedRounds < 255) provenRefusedRounds++;
    // проверенный пароль на роутере могли сменить: подсказку показываем, но пробуем так же часто
    jsonWriteInt(errorsHeapJson, "passer", roundRefused || provenRefusedRounds >= WIFI_PROVEN_REFUSED_ROUNDS ? 1 : 0);
    roundFailed();
    startAPMode();
    return;
  }

  wifiConnecting = true;
  refusals = 0;
  beginAt = connectionAttempts;
  wifiLogAttempt();
  // connectionAttempts++;

  const char *ssid = _ssidList[currentNetwork].c_str();
  const char *pass = _passwordList[currentNetwork].c_str();
  // Пробуем подключиться к сети
  SerialPrint("i", "WIFI", "Connecting to: " + String(ssid));
  String lastSsid, lastPass;
  attemptProven = readLastNetwork(lastSsid, lastPass) && lastSsid == ssid && lastPass == pass;
  wifiRefused = false;
  WiFi.begin(ssid, pass);

#if defined(ESP32)
  WiFi.setTxPower(WIFI_POWER_19_5dBm);
#elif defined(ESP8266)
  WiFi.setOutputPower(20.5);
#endif
  // проверяем статус подключения и перебираем сети если таймаут не вышел
  checkConnection();

  // wifiReconnectTicker.once_ms(WIFI_CHECK_INTERVAL, checkConnection);
}

void checkConnection()
{
  ts.add(
      WIFI_CONN, 1000,
      [&](void *)
      {
        connectionAttempts++;
        if (WiFi.status() == WL_CONNECTED)
        {
          connectionAttempts = 0;
          wifiConnecting = false;
          return;
        }

        const String &ssid = _ssidList[currentNetwork], &pass = _passwordList[currentNetwork];
        bool next = connectionAttempts >= (longAttempt && (currentNetwork == 0 || attemptProven) ? TRIES_LONG : _ssidList.size() > 1 ? TRIESONE : TRIES);
        if (next)
          SerialPrint("i", "WIFI", "Max attempts reached");
        // Один отказ ещё не означает неверный пароль, пробуем эту же сеть ещё раз
        else if (wifiRefused && connectionAttempts - beginAt >= WIFI_REFUSAL_S)
        {
          if (refusals < WRONG_PASS_TRIES) refusals++;
          if (refusals < WRONG_PASS_TRIES || (longAttempt && attemptProven))
          {
            SerialPrint("i", "WIFI", "router refused connection, trying again");
            beginAt = connectionAttempts;
            wifiRefused = false;
            WiFi.begin(ssid.c_str(), pass.c_str());
          }
          else
          {
            next = true;
            if (attemptProven)
              provenRefused = true;
            else
            {
              roundRefused = true;
              SerialPrint("E", "WIFI", "Connection failed, wrong password?");
            }
          }
        }

        if (next)
        {
          wifiLogAttemptFailed();
          currentNetwork++;
          connectionAttempts = 0;
          wifiConnecting = false;
        }

        if (!wifiConnecting)
        {
          connectToNextNetwork();
        }
      },
      nullptr, true);
}

//------------------------------------------
// Неблокирующее подключение к STA
//------------------------------------------
void connectToSTA(const char *ssid, const char *pass)
{
  if (isNetworkActive())
    return;
  SerialPrint("i", "WIFI", "Connecting to ... " + String(ssid));
  // SerialPrint("i", "WIFI", "pass connect: " + _passwordList[i]);
  WiFi.begin(ssid, pass);
#if defined(ESP32)
  WiFi.setTxPower(WIFI_POWER_19_5dBm);
#elif defined(ESP8266)
  WiFi.setOutputPower(20.5);
#endif
}

void ScanAsync()
{
  // bool res = false;
  int n = WiFi.scanComplete();
  SerialPrint("i", "WIFI", "scan result: " + String(n, DEC));

  if (n == -1)
  { // Сканирование все еще выполняется
    SerialPrint("i", "WIFI", "scanning in progress");
  }
  else
  {
    SerialPrint("i", "WIFI", "start scanning");
    if (WiFi.scanNetworks(true, false) != WIFI_SCAN_RUNNING && retryScan)
      searchFailed(-1);  // поиск не начался, события о его конце не будет
  }
}
#elif !defined(WIFI_BACKGROUND) // подключение с ожиданием

// Сеть и пароль последнего удачного подключения с момента включения платы. Если роутер отказал с ними же,
// дело не в пароле: так бывает, пока роутер перезагружается или при слабом сигнале
static String provenNetwork = "";

static String networkKey(const String &ssid, const String &password)
{
  return ssid + "\n" + password;
}

void routerConnect()
{
  jsonWriteInt(errorsHeapJson, "passer", 0);  // прошлая ошибка пароля к новой попытке не относится
#if defined(esp32_wifirep)
//  Set custom dns server address for dhcp server
#define MY_DNS_IP_ADDR 0xC0A80401 // 192.168.4.1 // 0x08080808 // 8.8.8.8
  ip_addr_t dnsserver;

  String _ssidAP = jsonReadStr(settingsFlashJson, "apssid");
  String _passwordAP = jsonReadStr(settingsFlashJson, "appass");
  int _chanelAP = 0;
  jsonRead(settingsFlashJson, "wifirep_apchanel", _chanelAP);
  if (_chanelAP == 0)
    _chanelAP = 7;

  // WiFi.begin(ssid, password);
  WiFi.mode(WIFI_AP_STA);

  String s_apip = "";
  bool ap_ip = jsonRead(settingsFlashJson, "wifirep_apip", s_apip);
  if (ap_ip && s_apip != "")
  {
    WiFi.softAPConfig(stringToIp(s_apip), stringToIp(s_apip), stringToIp("255.255.255.0"));
    // bool softAPConfig(IPAddress local_ip, IPAddress gateway, IPAddress subnet, IPAddress dhcp_lease_start = (uint32_t) 0);
    dnsserver.u_addr.ip4.addr = stringToIp(s_apip);
  }
  else
    dnsserver.u_addr.ip4.addr = htonl(MY_DNS_IP_ADDR);

  dnsserver.type = IPADDR_TYPE_V4;
  dhcps_dns_setserver(&dnsserver);

  WiFi.softAP(_ssidAP.c_str(), _passwordAP.c_str(), _chanelAP, 0, 5);
  jsonWriteStr(settingsFlashJson, "ip", WiFi.softAPIP().toString());
  SerialPrint("i", "WIFI", "AP SSID: " + WiFi.softAPSSID());
  SerialPrint("i", "WIFI", "AP IP: " + WiFi.softAPIP().toString());
  SerialPrint("i", "WIFI", "AP pass: " + _passwordAP);

  String s_staip = "";
  bool static_ip = jsonRead(settingsFlashJson, "wifirep_staip", s_staip);
  String s_gateway = jsonReadStr(settingsFlashJson, "wifirep_gateway");
  String s_netmask = jsonReadStr(settingsFlashJson, "wifirep_netmask");
  String s_dns = jsonReadStr(settingsFlashJson, "wifirep_dns");

  if (static_ip == true && s_staip != "")
  {
    SerialPrint("i", "WIFI", "Use static IP");
    WiFi.config(stringToIp(s_staip), stringToIp(s_gateway), stringToIp(s_netmask), stringToIp(s_dns));
    // bool config(IPAddress local_ip, IPAddress gateway, IPAddress subnet, IPAddress dns1 = (uint32_t)0x00000000, IPAddress dns2 = (uint32_t)0x00000000);
    SerialPrint("i", "WIFI", "Static IP: " + s_staip);
    SerialPrint("i", "WIFI", "Gateway: " + s_gateway);
    SerialPrint("i", "WIFI", "Netmask: " + s_netmask);
    SerialPrint("i", "WIFI", "DNS: " + s_dns);
  }
#else
  WiFi.mode(WIFI_STA);
#endif

#if  !defined LIBRETINY  
#if defined(esp32c6_4mb) || defined(esp32c6_8mb)
  WiFi.setAutoReconnect(false);
#else
  WiFi.setAutoConnect(false);
#endif
  WiFi.persistent(false);
#endif
/*     String s_staip = "192.168.2.62";
    String s_gateway = "192.168.2.1";
    String s_netmask = "255.255.255.0";
    String s_dns = "192.168.2.1";
    SerialPrint("i", "WIFI", "Use static IP");
    WiFi.config(stringToIp(s_staip), stringToIp(s_gateway), stringToIp(s_netmask), stringToIp(s_dns));
    // bool config(IPAddress local_ip, IPAddress gateway, IPAddress subnet, IPAddress dns1 = (uint32_t)0x00000000, IPAddress dns2 = (uint32_t)0x00000000);
    SerialPrint("i", "WIFI", "Static IP: " + s_staip);
    SerialPrint("i", "WIFI", "Gateway: " + s_gateway);
    SerialPrint("i", "WIFI", "Netmask: " + s_netmask);
    SerialPrint("i", "WIFI", "DNS: " + s_dns); */
  //WiFi.mode(WIFI_STA);
  byte triesOne = TRIESONE;

  std::vector<String> _ssidList;
  std::vector<String> _passwordList;
  readNetworks(_ssidList, _passwordList);
  if (_ssidList.size() > 1)
    triesOne = TRIES;

  if (_ssidList.empty())
  {
    #ifndef LIBRETINY
    WiFi.begin();
    #endif
  }
  else
  {
    WiFi.begin(_ssidList[0].c_str(), _passwordList[0].c_str());
#if defined (ESP32)
    WiFi.setTxPower(WIFI_POWER_19_5dBm);
#elif defined (ESP8266)
    WiFi.setOutputPower(20.5);
#endif
    String _ssid;
    String _password;
    for (int8_t i = 0; i < _ssidList.size(); i++)
    {
      _ssid = _ssid + _ssidList[i] + "; ";
    }
    for (int8_t i = 0; i < _passwordList.size(); i++)
    {
      _password = _password + _passwordList[i] + "; ";
    }
    SerialPrint("i", "WIFI", "ssid list: " + _ssid);
    SerialPrint("i", "WIFI", "pass list: " + _password);
  }
  for (size_t i = 0; i < _ssidList.size(); i++)
  {
    triesOne = TRIESONE;
    if (WiFi.status() == WL_CONNECTED)
      break;
    WiFi.begin(_ssidList[i].c_str(), _passwordList[i].c_str());
    SerialPrint("i", "WIFI", "ssid connect: " + _ssidList[i]);
    SerialPrint("i", "WIFI", "pass connect: " + _passwordList[i]);
    const bool proven = provenNetwork != "" && provenNetwork == networkKey(_ssidList[i], _passwordList[i]);
    uint8_t refusals = 0;
    while (--triesOne && WiFi.status() != WL_CONNECTED)
    {
//            SerialPrint("i", "WIFI", ": " + String((int)WiFi.status()));
#ifdef ESP8266
      if (WiFi.status() == WL_CONNECT_FAILED || WiFi.status() == WL_WRONG_PASSWORD)
#else
      if (WiFi.status() == WL_CONNECT_FAILED)
#endif
      {
        // один отказ ещё не означает неверный пароль, пробуем эту же сеть ещё раз
        if (!proven && ++refusals >= WRONG_PASS_TRIES)
        {
          SerialPrint("E", "WIFI", "password is not correct");
          jsonWriteInt(errorsHeapJson, "passer", 1);
          break;
        }
        SerialPrint("i", "WIFI", "router refused connection, trying again");
        WiFi.begin(_ssidList[i].c_str(), _passwordList[i].c_str());
      }
#if defined(ESP32)
      //SerialPrint("i", "Task", "Resetting WDT...");
       #if !defined(esp32c6_4mb) && !defined(esp32c6_8mb) //TODO esp32-c6 переписать esp_task_wdt_init
      esp_task_wdt_reset();
      #endif
#endif
      Serial.print(".");
      delay(1000);
    }
    Serial.println("");
    if (WiFi.status() == WL_CONNECTED)
      provenNetwork = networkKey(_ssidList[i], _passwordList[i]);
  }

  if (WiFi.status() != WL_CONNECTED)
  {
    Serial.println("");
    startAPMode();
  }
  else
  {
    Serial.println("");
#ifdef LIBRETINY
    SerialPrint("i", "WIFI", "http://" + ipToString(WiFi.localIP()));
    jsonWriteStr(settingsFlashJson, "ip", ipToString(WiFi.localIP()));
#else
    SerialPrint("i", "WIFI", "http://" + WiFi.localIP().toString());
    jsonWriteStr(settingsFlashJson, "ip", WiFi.localIP().toString());
#endif
    createItemFromNet("onWifi", "1", 1);

#if defined(esp32_wifirep)
    // Enable DNS (offer) for dhcp server
    dhcps_offer_t dhcps_dns_value = OFFER_DNS;
    dhcps_set_option_info(6, &dhcps_dns_value, sizeof(dhcps_dns_value));
    u32_t napt_netif_ip;
    if (ap_ip && s_apip != "")
      napt_netif_ip = stringToIp(s_apip);
    else
    {
      napt_netif_ip = 0xC0A80401; // Set to ip address of softAP netif (Default is 192.168.4.1)
      napt_netif_ip = htonl(napt_netif_ip);
    }
    // get_esp_interface_netif(ESP_IF_WIFI_AP)
    ip_napt_enable(napt_netif_ip, 1);
    // ip_napt_enable_no(ESP_IF_WIFI_AP, 1);

#endif

    jsonWriteInt(errorsHeapJson, "passer", 0);  // подключились, значит пароль верный
    mqttInit();
  }
  SerialPrint("i", F("WIFI"), F("Network Init"));
}
#endif
#ifndef WIFI_BACKGROUND
bool startAPMode()
{
#ifdef WIFI_ASYNC
  wifiConnecting = false;
  currentNetwork = 0;
  connectionAttempts = 0;
#endif
  SerialPrint("i", "WIFI", "AP Mode");

  WiFi.disconnect();
  WiFi.mode(WIFI_AP);

  String _ssidAP = jsonReadStr(settingsFlashJson, "apssid");
  String _passwordAP = jsonReadStr(settingsFlashJson, "appass");
  if (_passwordAP == "")
    WiFi.softAP(_ssidAP.c_str(), NULL, 6);
  else
    WiFi.softAP(_ssidAP.c_str(), _passwordAP.c_str(), 6);
  IPAddress myIP = WiFi.softAPIP();
#ifdef LIBRETINY
  SerialPrint("i", "WIFI", "AP IP: " + ipToString(myIP));
  jsonWriteStr(settingsFlashJson, "ip", ipToString(myIP));
#else
  SerialPrint("i", "WIFI", "AP IP: " + myIP.toString());
  jsonWriteStr(settingsFlashJson, "ip", myIP.toString());
#endif
#ifdef WIFI_ASYNC
  wifiLogAp();
  retryScan = false;
  ts.add(WIFI_SCAN, 30 * 1000, [](void *) { apTick(); }, nullptr, true);
  return true;
}
#else
  // Ошибка пароля бывает ложной (например, роутер перезагружается), поэтому поиск сети не прекращаем.
  // Но пробуем реже, а если к точке доступа кто-то подключен, то ещё реже, чтобы не мешать исправить настройки.
  // Ждать бесконечно нельзя: телефон, который сам цепляется к точке доступа, не давал бы плате вернуться в сеть
  bool wrongPass = jsonReadInt(errorsHeapJson, "passer") == 1;
  unsigned long apStart = millis();
  {
    ts.add(
        WIFI_SCAN, 30 * 1000,
        [wrongPass, apStart](void *)
        {
          if (wrongPass && millis() - apStart < (getNumAPClients() > 0 ? WRONG_PASS_CLIENT_MS : WRONG_PASS_RETRY_MS))
            return;
          std::vector<String> jArray;
          jsonReadArray(settingsFlashJson, "routerssid", jArray);
          for (int8_t i = 0; i < jArray.size(); i++)
          {
            SerialPrint("i", "WIFI", "scanning for " + jArray[i]);
          }
          if (RouterFind(jArray))
          {
            ts.remove(WIFI_SCAN);
            WiFi.scanDelete();
            routerConnect();
          }
        },
        nullptr, true);
  }
  return true;
}
#endif // WIFI_ASYNC
#endif // WIFI_BACKGROUND

#if !defined(WIFI_ASYNC) && !defined(WIFI_BACKGROUND)
boolean RouterFind(std::vector<String> jArray)
{
  bool res = false;
  int n = WiFi.scanComplete();
  SerialPrint("i", "WIFI", "scan result: " + String(n, DEC));

  if (n == -2)
  { // Сканирование не было запущено, запускаем
    SerialPrint("i", "WIFI", "start scanning");
    WiFi.scanNetworks(true, false); // async, show_hidden
  }

  else if (n == -1)
  { // Сканирование все еще выполняется
    SerialPrint("i", "WIFI", "scanning in progress");
  }

  else if (n == 0)
  { // ни одна сеть не найдена
    SerialPrint("i", "WIFI", "no networks found");
    WiFi.scanNetworks(true, false);
  }
  else if (n > 0)
  {
    for (int8_t i = 0; i < n; i++)
    {
      for (int8_t k = 0; k < jArray.size(); k++)
      {
        if (WiFi.SSID(i) == jArray[k])
        {
          res = true;
        }
      }
      // SerialPrint("i", "WIFI", (res ? "*" : "") + String(i, DEC) + ") " + WiFi.SSID(i));
      jsonWriteStr_(ssidListHeapJson, String(i), WiFi.SSID(i));

      // String(WiFi.RSSI(i)
    }
  }
  SerialPrint("i", "WIFI", ssidListHeapJson);
  WiFi.scanDelete();
  return res;
}
#endif

boolean isNetworkActive()
{
  return WiFi.status() == WL_CONNECTED;
}

uint8_t getNumAPClients()
{
  return WiFi.softAPgetStationNum();
}

String rssiText()
{
  int rssi = isNetworkActive() ? WiFi.RSSI() : 0;  // когда связь только что пропала, ядро отвечает 31
  return rssi < 0 ? String(rssi) + F(" dBm") : String(F("нет"));
}

uint8_t RSSIquality()
{
  uint8_t res = 0;
  if (isNetworkActive())
  {
    int rssi = WiFi.RSSI();
    if (rssi >= -50)
    {
      res = 6; //"Excellent";
    }
    else if (rssi < -50 && rssi >= -60)
    {
      res = 5; //"Very good";
    }
    else if (rssi < -60 && rssi >= -70)
    {
      res = 4; //"Good";
    }
    else if (rssi < -70 && rssi >= -80)
    {
      res = 3; //"Low";
    }
    else if (rssi < -80 && rssi > -100)
    {
      res = 2; //"Very low";
    }
    else if (rssi <= -100)
    {
      res = 1; //"No signal";
    }
  }
  return res;
}

#ifdef LIBRETINY
String httpGetString(HTTPClient &http)
{
  String payload = "";
  int len = http.getSize();
  uint8_t buff[128] = {0};
  WiFiClient *stream = http.getStreamPtr();

  // read all data from server
  while (http.connected() && (len > 0 || len == -1))
  {
    // get available data size
    size_t size = stream->available();

    if (size)
    {
      // read up to 128 byte
      int c = stream->readBytes(buff, ((size > sizeof(buff)) ? sizeof(buff) : size));

      // write it to Serial
      //   Serial.write(buff,c);

      // payload += String((char*)buff);
      char charBuff[c + 1];        // Create a character array with space for null terminator
      memcpy(charBuff, buff, c);   // Copy the data to the character array
      charBuff[c] = '\0';          // Null-terminate the character array
      payload += String(charBuff); // Append the character array to the payload

      if (len > 0)
      {
        len -= c;
      }
    }
    delay(1);
  }
  return payload;
}
#endif