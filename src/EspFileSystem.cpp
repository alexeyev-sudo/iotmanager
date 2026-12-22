#include "EspFileSystem.h"
#include "Global.h"
#include "ESPConfiguration.h"
#if defined(esp32c6_4mb) || defined(esp32c6_8mb)
#include "esp_mac.h"
#endif

bool fileSystemInit()
{
    if (!FileFS.begin()) {
        SerialPrint(F("E"), F("FS"), F("Init ERROR, may be FS was not flashed"));
        return false;
    }
    SerialPrint(F("i"), F("FS"), F("Init completed"));
    return true;
}

static unsigned long valuesSavedAt = 0;
static uint32_t valuesSavedHash = 0;  // хэш значений, которые уже лежат в values.json

static bool readJsonFile(const String& name, size_t maxSize, String& text)
{
    text = readFile(name, maxSize);
    text.replace("\r\n", "");
    // Блокнот сохраняет файл с меткой BOM, а перед скобкой бывают пробел или перевод строки
    if (text.startsWith("\xEF\xBB\xBF")) text.remove(0, 3);
    text.trim();
    if (text.startsWith("{")) return true;
    if (FileFS.exists(filepath(name))) SerialPrint("E", F("FS"), name + F(" not loaded"));
    return false;
}

// Значения, которые ещё не перенесены в valuesFlashJson. Раньше каждое показание датчика с needSave разбирало и
// собирало весь файл значений заново, теперь это делается одним проходом перед записью
static std::vector<std::pair<String, String>> unsavedValues;

// Файл настроек есть, но при включении не прочитался (испорчен, слишком большой, сохранён с ошибкой). Тогда в памяти
// почти пустые настройки, и записать их поверх файла значит потерять сеть и всё остальное. Файл же ещё можно исправить
static bool settingsLoaded = false;

void settingsAccepted() { settingsLoaded = true; }

// Если файл не прочитался, остаются прежние значения: настройки в памяти - единственная верная копия
static bool loadSettings()
{
    String text;
    bool ok = readJsonFile(F("settings.json"), SETTINGS_MAX_SIZE, text);
    if (ok) settingsFlashJson = std::move(text);
    settingsLoaded = ok || !FileFS.exists(filepath(F("settings.json")));
    sysConfigRefresh();

    mqttPrefix = jsonReadStr(settingsFlashJson, F("mqttPrefix"));
    jsonWriteStr_(settingsFlashJson, "id", chipId);

    mqttRootDevice = mqttPrefix + "/" + chipId;
#ifdef LIBRETINY
    jsonWriteStr_(settingsFlashJson, "ip", ipToString(WiFi.localIP()));
#elif defined(WIFI_BACKGROUND)
    jsonWriteStr_(settingsFlashJson, "ip", wifiCurrentIp().toString());
#else
    jsonWriteStr_(settingsFlashJson, "ip", WiFi.localIP().toString());
#endif
    // это не используется - удалить в последствии
    jsonWriteStr_(settingsFlashJson, "root", mqttRootDevice);
    return ok;
}

bool reloadSettings()
{
    return loadSettings();
}

String valuesFilePath()
{
    return FileFS.exists(F(VALUES_OLD_FILE)) ? String(F(VALUES_OLD_FILE)) : String(F(VALUES_FILE));
}

// Файл на прежнем месте главнее: это значения со старой прошивки или файл, который только что загрузили.
// Он переносится в папку (Const.h, VALUES_FILE), а удаляется, только когда новый записан и прочитан обратно.
// Если питание пропадёт на любом шаге, при следующем включении прочитается одна из двух целых копий.
// Перезаписывать файл на месте без ~tmp нельзя: обвязка LittleFS обрезает его сразу при открытии
static bool loadValuesFile(String& text)
{
    if (FileFS.exists(F(VALUES_OLD_FILE)) && readJsonFile(F(VALUES_OLD_FILE), SETTINGS_MAX_SIZE, text)) {
        if (writeFile(F(VALUES_FILE), text) == "success" && readFile(F(VALUES_FILE), SETTINGS_MAX_SIZE) == text) {
            FileFS.remove(F(VALUES_OLD_FILE));
            SerialPrint("i", F("FS"), F("values.json перенесён в папку /values"));
        } else {
            SerialPrint("E", F("FS"), F("values.json не удалось перенести в папку /values, остался на прежнем месте"));
        }
        return true;
    }
    return readJsonFile(F(VALUES_FILE), SETTINGS_MAX_SIZE, text);
}

void globalVarsSync()
{
    loadSettings();

    String text;
    unsavedValues.clear();  // перед чтением файла несохранённых значений нет: их записывает saveValuesNow()
    if (loadValuesFile(text)) valuesFlashJson = std::move(text);
    if (!valuesFlashJson.startsWith("{")) valuesFlashJson = "{}";
    valuesSavedHash = hashFNV1a(valuesFlashJson);
}

void syncSettingsFlashJson()
{
    if (!settingsLoaded) {
        SerialPrint("E", F("FS"), F("settings.json не прочитался при включении, поэтому не перезаписан. Исправьте файл или сохраните настройки на странице"));
        return;
    }
    writeFile(F("settings.json"), settingsFlashJson);
}


void storeValue(const String& key, const String& value)
{
    needSaveValues = true;
    for (auto& v : unsavedValues) {
        if (v.first == key) {
            v.second = value;
            return;
        }
    }
    unsavedValues.emplace_back(key, value);
}

// values.json только рос: значения удалённых и переименованных элементов оставались навсегда, а при 4 КБ сохранение
// останавливалось совсем. Чистим, только когда файл подходит к пределу: если какой-то элемент конфигурации временно
// не создался, его значение без нужды не теряется
void pruneValues()
{
    if (valuesFlashJson.length() < SETTINGS_MAX_SIZE * 3 / 4) return;
    std::vector<String> ids;
    for (auto item : IoTItems)
        if (item->iAmLocal) ids.push_back(item->getID());
    if (ids.empty()) return;  // конфигурация не загрузилась: чистить не по чему
    size_t removed = 0;
    bool ok = jsonUpdate(valuesFlashJson, [&](JsonDocument& doc) {
        if (!doc.is<JsonObject>()) return;
        std::vector<String> gone;
        for (JsonPair kv : doc.as<JsonObject>()) {
            String key = kv.key().c_str();
            bool used = false;
            for (auto& id : ids) used = used || key == id || key == String(F("rt_")) + id;  // rt_ - моточасы Runtime
            if (!used) gone.push_back(key);
        }
        for (auto& key : gone) doc.remove(key);
        removed = gone.size();
    }, 0);
    if (ok && removed) {
        needSaveValues = true;
        SerialPrint("i", F("FS"), String(F("values.json: убраны значения удалённых элементов: ")) + String(removed));
    }
}

static bool valuesFailLogged = false;

// если памяти не хватило, значения остаются в списке, и попытка повторится при следующем сохранении
static bool applyUnsavedValues()
{
    if (unsavedValues.empty()) return true;
    size_t extra = 0;
    for (auto& v : unsavedValues) extra += v.first.length() + v.second.length() + 16;
    bool ok = jsonUpdate(valuesFlashJson, [](JsonDocument& doc) {
        if (!doc.is<JsonObject>()) doc.to<JsonObject>();
        for (auto& v : unsavedValues) doc[v.first] = v.second;
    }, extra);
    if (ok) {
        unsavedValues.clear();
        valuesFailLogged = false;
    } else if (!valuesFailLogged) {
        valuesFailLogged = true;
        SerialPrint("E", F("FS"), String(F("values.json: значения не сохраняются, файл слишком велик или мало памяти. Размер ")) + valuesFlashJson.length());
    }
    return ok;
}

void syncValuesFlashJson()
{
    if (!applyUnsavedValues()) {
        valuesSavedAt = millis();  // следующая попытка через интервал, а не каждую секунду
        return;
    }
    // Элемент мог получить прежнее значение, или оно успело измениться и вернуться: записывать то же самое незачем
    uint32_t hash = hashFNV1a(valuesFlashJson);
    if (hash == valuesSavedHash) {
        needSaveValues = false;
        return;
    }
    valuesSavedAt = millis();
    // если записать не удалось, признак остаётся и попытка повторится
    if (writeFile(F(VALUES_FILE), valuesFlashJson) != "success") return;
    valuesSavedHash = hash;
    needSaveValues = false;
}

void saveValuesNow()
{
    for (std::list<IoTItem*>::iterator it = IoTItems.begin(); it != IoTItems.end(); ++it) (*it)->onSaveValues();
    if (needSaveValues) syncValuesFlashJson();
}

// Редкие изменения сохраняются сразу, а частые - одной записью за интервал, чтобы не изнашивать flash
void saveValuesByTimer()
{
    if (needSaveValues && millis() - valuesSavedAt >= VALUES_SAVE_INTERVAL_MS) syncValuesFlashJson();
}

const String getChipId()
{
    return String(ESP_getChipId()) + "-" + String(getFlashChipIdNew()); // + "v" + String(FIRMWARE_VERSION);
}

void setChipId()
{
    chipId = getChipId();
    SerialPrint("i", "System", "id: " + chipId);
}

const String getUniqueId(const char* name)
{
    return String(name) + getMacAddress();
}

const String getWebVersion()
{
    // Читаем только начало: <title> стоит в самом верху, а весь index.html нового интерфейса больше 4 КБ,
    // и readFile() с пределом его не отдал бы
    auto file = FileFS.open(filepath(F("/index.html")), FILE_READ);
    if (!file) return F("not found");
    char head[513];
    size_t got = file.readBytes(head, sizeof(head) - 1);
    file.close();
    head[got] = 0;
    String text = head;
    int start = text.indexOf(F("<title>"));
    int end = text.indexOf(F("</title>"));
    if (start < 0 || end < start) return F("not found");
    text = text.substring(start + 7, end);  // например "Manager 4.6.2", версия - последнее слово
    text.trim();
    text = text.substring(text.lastIndexOf(' ') + 1);
    return text;
}

uint32_t ESP_getChipId(void)
{
#ifdef ESP32
    uint32_t id = 0;
    for (uint32_t i = 0; i < 17; i = i + 8) {
        id |= ((ESP.getEfuseMac() >> (40 - i)) & 0xff) << i;
    }
    return id;
#else
    return ESP.getChipId();
#endif
}

/*// устарела используем новую функцию ниже
#if !defined(esp32s2_4mb) && !defined(esp32c3m_4mb) && !defined(esp32s3_16mb)
//#ifndef esp32s2_4mb
uint32_t ESP_getFlashChipId(void)
{
#ifdef ESP32
    // Нет аналогичной (без доп.кода) функций в 32
    // надо использовать другой id - варианты есть
    return ESP_getChipId();
#else
    return ESP.getFlashChipId();
#endif
}
#endif
*/

// https://github.com/espressif/arduino-esp32/issues/6945#issuecomment-1199900892
// получение flash ch id из проекта esp easy

uint32_t getFlashChipIdNew()
{
    // Cache since size does not change
    static uint32_t flashChipId = 0;

    if (flashChipId == 0) {
#ifdef ESP32
        uint32_t tmp = g_rom_flashchip.device_id;

        for (int i = 0; i < 3; ++i) {
            flashChipId = flashChipId << 8;
            flashChipId |= (tmp & 0xFF);
            tmp = tmp >> 8;
        }

        //    esp_flash_read_id(nullptr, &flashChipId);
#elif defined(ESP8266) || defined(LIBRETINY)  
        flashChipId = ESP.getFlashChipId();
#endif // ifdef ESP32
    }
    return flashChipId;
}

const String getMacAddress()
{
    uint8_t mac[6];
    char buf[18] = { 0 };  // MACSTR в SDK с двоеточиями: 17 символов и завершающий ноль
#if defined(ESP8266)
    WiFi.macAddress(mac);
    sprintf(buf, MACSTR, MAC2STR(mac));  
#elif defined(ESP32)
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    sprintf(buf, MACSTR, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
#elif defined(LIBRETINY)
   uint32_t macid = lt_cpu_get_mac_id ();
   memcpy(buf, &macid, sizeof(macid));
#endif
    return String(buf);
}