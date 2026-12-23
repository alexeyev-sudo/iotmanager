#pragma once

#include "Global.h"
#include "MqttClient.h"

void addPortMap(String TCP_UDP, String maddr, u16_t mport, String daddr, u16_t dport);

boolean isNetworkActive();
uint8_t getNumAPClients();
bool startAPMode();
// сети из настроек; недостающий пароль считается пустым (открытая сеть)
void readNetworks(std::vector<String> &ssids, std::vector<String> &passwords);
// последняя сеть, к которой плата подключилась. false - ещё не подключалась
bool readLastNetwork(String &ssid, String &password);
void writeLastNetwork(const String &ssid, const String &password);
#if defined(WIFI_BACKGROUND)
void wifiInit();
void wifiLoop();
void wifiRequestScan();       // обновить список сетей, результат уйдёт в веб-интерфейс сам
void wifiSettingsChanged();   // вызвать после изменения настроек
bool wifiFirstResult();       // после включения уже подключились или включили точку доступа
IPAddress wifiCurrentIp();    // адрес, по которому плата доступна сейчас
#elif !defined(WIFI_ASYNC)
void routerConnect();
boolean RouterFind(std::vector<String> jArray);
#else
void handleScanResults();
void WiFiUtilsItit();
void wifiSettingsChanged();  // вызвать после изменения настроек, если плата не в сети
void wifiEventsLoop();  // события Wi-Fi, отмеченные обработчиком, обрабатываются здесь, из loop()
void connectToNextNetwork();
void checkConnection();
void ScanAsync();

#endif
uint8_t RSSIquality();
String rssiText();  // "-73 dBm" или "нет"
//extern void wifiSignalInit();
#ifdef LIBRETINY
String httpGetString(HTTPClient &http);
#endif