#include "UpgradeFirm.h"
#include "WsServer.h"
#include "classes/IoTScenario.h"
#ifdef ESP8266
#include <eboot_command.h>
#endif

updateFirm update;

static void remountFS();
static void rebuildFS();
static bool fsImageSkipped = false;  // образа ФС на сервере нет или он больше раздела: на плате ничего не изменилось

// Копия файлов пользователя занимает десятки килобайт: если обновление не состоялось, память надо вернуть
static void freeUserData() {
    update = updateFirm();
}

extern IoTScenario iotScen;

// Во время обновления сценарий всё равно не выполняется, а занимает он больше всего. Без этой памяти копия файлов
// пользователя и приём образа могут не поместиться
static void freeMemory() {
    wsFileChanging("");  // файлы, которые сейчас отправляются страницам, нужно закрыть
    iotScen.clear();
}

// обновление не состоялось, плата работает дальше
static void resumeWork() {
    freeUserData();
    if (!safeStartActive()) iotScen.loadScenario(F("/scenario.txt"));
}

static void onUpdateProgress(int done, int total) { longWork(); }

// ответ на страницу /localota. При обновлении командой по WebSocket отвечать по HTTP некому
static void replyHtml(const String& page) {
#ifdef STANDARD_WEB_SERVER
    if (HTTP.client() && HTTP.client().connected()) HTTP.send(200, F("text/html; charset=UTF-8"), page);
#endif
}

void upgrade_firmware(int type, String path) {
    if (path == ""){
        path = getBinPath();   
    }
    if (path != "error" && !path.endsWith("/")) path += "/";
    // адрес проверяем до того, как займём память копией файлов
    if (path == "error" || path == "/") {
        SerialPrint("E", F("Update"), F("no server address"));
        saveUpdeteStatus("build", PATH_ERROR);
        replyHtml(F("<html><body>Не указан адрес сервера обновлений.<br>No update server address.<br><a href='/'>Home</a></body></html>"));
        return;
    }
    freeMemory();
    bool userDataReady = putUserDataToRam();
#if defined(ESP8266)
    ESPhttpUpdate.onProgress(onUpdateProgress);
    // без свободного блока такого размера запись во flash не начнётся
    if (type != 1 && ESP.getMaxFreeBlockSize() < 6000) userDataReady = false;
#elif defined(ESP32)
    httpUpdate.onProgress(onUpdateProgress);
#endif
    // сбросим файл статуса последнего обновления
    writeFile("ota.json", "{}");

    // обновление FS стирает файлы пользователя, без их полной копии в памяти начинать нельзя
    if (type != 1 && !userDataReady) {
        SerialPrint("E", F("Update"), F("FS update canceled: user files do not fit in RAM"));
        saveUpdeteStatus("fs", UPDATE_FAILED);
        replyHtml(F("<html><body>Обновление отменено: не хватает памяти для сохранения конфигурации.<br>Update canceled: not enough memory to keep configuration.<br><a href='/'>Home</a></body></html>"));
        resumeWork();
        return;
    }

    // only build
    if (type == 1) {
        if (upgradeBuild(path)) {
            saveUserDataToFlash();
            restartEsp();
        }
    }

    // only littlefs
    else if (type == 2) {
        if (upgradeFS(path)) {
            saveUserDataToFlash();
            restartEsp();
        }
    }

    // littlefs and build
    else if (type == 3) {
        bool fsDone = upgradeFS(path);
        if (fsDone) saveUserDataToFlash();
        // без образа файловой системы обновляем только программу: файлы остаются как были
        if (fsDone || fsImageSkipped) {
            if (upgradeBuild(path)) {
                restartEsp();
            }
        }
    }
    resumeWork();  // сюда попадаем, только если обновление не состоялось
}

// Монтирует файловую систему заново. Если она повреждена, раздел форматируется: на ESP8266 это делает сам begin()
static void remountFS() {
    FileFS.end();
#ifdef ESP32
    FileFS.begin(true);
#else
    FileFS.begin();
#endif
}

// Образ записался не весь, в разделе смесь старых и новых блоков. Такая файловая система может смонтироваться, но записать
// в неё уже ничего нельзя. Форматируем её и возвращаем файлы пользователя, иначе после перезагрузки потеряется сеть.
// Файлы веб-интерфейса после этого нужно загрузить ещё раз, страница /update работает и без них
static void rebuildFS() {
    FileFS.end();
    FileFS.format();
    FileFS.begin();
    saveUserDataToFlash();
}

// ---------------------------------------------------------------------------
// Проверка, что прошивка собрана для этой же платы: название платы (FIRMWARE_NAME) есть внутри файла.
// У esp8266_4mb и esp8266_16mb файловая система лежит в разных местах. Чужая прошивка запустится, не найдёт её,
// отформатирует раздел, и устройство останется без настроек Wi-Fi
// ---------------------------------------------------------------------------
class BoardFinder {
   public:
    void scan(const uint8_t* data, size_t size) {
        while (size--) {
            char c = (char)*data++;
            if (_len < 3) {  // ищем начало слова "esp"
                if (c == "esp"[_len]) _word[_len++] = c;
                else _len = c == 'e';
            } else if (_len < sizeof(_word) - 1 && (islower((uint8_t)c) || isdigit((uint8_t)c) || c == '_')) {
                _word[_len++] = c;
            } else {
                _word[_len] = 0;
                if (c == 0) {
                    if (strcmp(_word, FIRMWARE_NAME) == 0) _same = true;
                    else if (strchr(_word, '_') && strstr(_word, "mb")) _other = _word;
                }
                _len = c == 'e';
            }
        }
    }
    bool fits() {
#ifdef LIBRETINY
        return true;  // названия этих плат не начинаются с esp
#else
        return _same && _other == "";
#endif
    }
    String error() {
        if (_other != "") return String(F("Прошивка собрана для платы ")) + _other + F(", а здесь ") + F(FIRMWARE_NAME);
        return F("Это не прошивка IoTManager: в файле нет названия платы");
    }

   private:
    char _word[20] = "e";
    uint8_t _len = 0;
    bool _same = false;
    String _other;
};

// ---------------------------------------------------------------------------
// Целость firmware.bin: сборщик записывает в файл его длину и контрольную сумму (tools/elf2bin.py). Если md5 вместе с
// файлом не прислали, это единственный способ узнать, что файл обрезан или испорчен. Сама плата сумму проверит только
// при запуске, когда вернуть старую прошивку уже нельзя
// ---------------------------------------------------------------------------
class ImageCheck {
   public:
    void scan(const uint8_t* data, size_t size) {
#ifdef ESP8266
        for (; size; size--, data++, _pos++) {
            uint8_t b = *data;
            if (_pos >= LENGTH_AT && _pos < LENGTH_AT + 8) {  // сами эти 8 байт при подсчёте считаются нулями
                uint32_t i = _pos - LENGTH_AT;
                _stored[i / 4] |= (uint32_t)b << (8 * (i % 4));
                b = 0;
            }
            // то, что лежит после прошивки, к ней не относится. До конца этих 8 байт длина прочитана не вся
            if (_pos >= LENGTH_AT + 8 && _stored[0] && _pos >= _stored[0]) continue;
            _crc ^= (uint32_t)b << 24;
            _crc = (_crc << 4) ^ table(_crc >> 28);
            _crc = (_crc << 4) ^ table(_crc >> 28);
        }
#endif
    }
    bool ok() {
#ifdef ESP8266
        // длины в файле нет: прошивка собрана старым ядром, проверить её нечем
        if (_pos > LENGTH_AT + 8 && (_stored[0] == 0 || _stored[0] == 0xFFFFFFFF)) return true;
        return _pos >= _stored[0] && _pos > LENGTH_AT + 8 && _crc == _stored[1];
#else
        return true;
#endif
    }

#ifdef ESP8266
   private:
    static const uint32_t LENGTH_AT = 4096 + 16;
    static uint32_t table(uint32_t index) {
        static const uint32_t values[16] PROGMEM = {
            0x00000000, 0x04c11db7, 0x09823b6e, 0x0d4326d9, 0x130476dc, 0x17c56b6b, 0x1a864db2, 0x1e475005,
            0x2608edb8, 0x22c9f00f, 0x2f8ad6d6, 0x2b4bcb61, 0x350c9b64, 0x31cd86d3, 0x3c8ea00a, 0x384fbdbd};
        return pgm_read_dword(&values[index]);
    }
    uint32_t _pos = 0;
    uint32_t _crc = 0xFFFFFFFF;
    uint32_t _stored[2] = {0, 0};  // длина и контрольная сумма из файла
#endif
};

#ifdef ESP8266
// Длина и контрольная сумма записанной прошивки. При записи в ней меняется один байт, режим работы flash (третий с начала).
// Какой он был в файле, неизвестно, поэтому подходит любой из четырёх возможных
static bool stagedImageIntact(uint32_t start, uint32_t size) {
    uint32_t buf[64];
    for (int mode = -1; mode < 4; mode++) {
        ImageCheck check;
        for (uint32_t pos = 0; pos < size; pos += sizeof(buf)) {
            if (!ESP.flashRead(start + pos, buf, sizeof(buf))) return true;
            if (pos == 0 && mode >= 0) ((uint8_t*)buf)[2] = mode;
            check.scan((uint8_t*)buf, std::min((uint32_t)sizeof(buf), size - pos));
            if (pos % 0x10000 == 0) yield();
        }
        if (check.ok()) return true;
    }
    return false;
}

// Новая прошивка уже лежит в свободной части flash и заменит старую при перезагрузке. Если она для другой платы или
// повреждена, отменяем
static bool stagedFirmwareFits() {
    eboot_command cmd;
    if (eboot_command_read(&cmd) != 0 || cmd.action != ACTION_COPY_RAW) return true;
    BoardFinder board;
    {
        uint32_t buf[64];
        for (uint32_t pos = 0; pos < cmd.args[2]; pos += sizeof(buf)) {
            if (!ESP.flashRead(cmd.args[0] + pos, buf, sizeof(buf))) return true;
            if (pos == 0 && (uint8_t)buf[0] == 0x1F) return true;  // прошивка сжата, заглянуть внутрь нельзя
            board.scan((uint8_t*)buf, sizeof(buf));
            if (pos % 0x10000 == 0) yield();
        }
    }
    bool fits = board.fits();
    if (fits && stagedImageIntact(cmd.args[0], cmd.args[2])) return true;
    eboot_command_clear();
    SerialPrint("E", F("Update"), fits ? String(F("firmware file is damaged, update canceled")) : board.error());
    return false;
}
#endif

// ---------------------------------------------------------------------------
// Приём firmware.bin или littlefs.bin файлом: страница /update и карточка "Обновление прошивки" в интерфейсе.
// Что прислали, видно по содержимому, поэтому имя файла может быть любым
// ---------------------------------------------------------------------------
struct FileUpdate {
    size_t size = 0;       // размер всего запроса, сам файл немного меньше
    String md5;
    String error;
    bool started = false;  // запись во flash началась
    bool fs = false;       // это образ файловой системы, а не программа
    bool packed = false;   // программа сжата, проверить плату нельзя
    bool freed = false;    // сценарий выгружен, если обновление не состоится, его нужно вернуть
    size_t left = 0;       // сколько байт образа ещё помещается в раздел
    BoardFinder board;
    ImageCheck check;
};
static FileUpdate* job = nullptr;
#define UPDATE_HEAP_MIN 6000  // меньше свободной памяти - прошивку не принимаем

static String updateError() {
    uint8_t code = Update.getError();
    if (code == UPDATE_ERROR_SPACE) return F("Файл не помещается в память платы");
    if (code == UPDATE_ERROR_MD5) return F("Файл повреждён при передаче");
#ifdef ESP8266
    if (code == UPDATE_ERROR_BOOTSTRAP) return F("После прошивки по проводу плату нужно один раз перезагрузить кнопкой Reset");
#endif
    return String(F("Ошибка записи, код ")) + String(code);
}

// Вызывается, когда пришло начало файла. Возвращает текст ошибки
static String startFileUpdate(const uint8_t* data, size_t size) {
    if (size < 32) return F("Файл слишком маленький");
    job->fs = memcmp(data + 8, "littlefs", 8) == 0;
    if (!job->fs) {
#ifndef LIBRETINY
        if (data[0] != 0xE9 && data[0] != 0x1F) return F("Это не прошивка и не образ файловой системы");
#endif
        job->packed = data[0] == 0x1F;
#ifdef ESP8266
        // Приём занимает около 6 КБ, а при слабом сигнале ещё и пакеты, пришедшие не по порядку: на загруженной плате
        // память кончалась, и она аварийно перезагружалась. Сценарий, пока файл принимается, всё равно не выполняется
        freeMemory();
        job->freed = true;
        if (ESP.getFreeHeap() < UPDATE_HEAP_MIN) return F("Не хватает памяти для приёма прошивки. Перезагрузите плату, закройте её страницы и повторите");
#endif
        if (!Update.begin(job->size, U_FLASH)) return updateError();
    } else {
        uint32_t blockSize, blockCount;
        memcpy(&blockSize, data + 24, sizeof(blockSize));
        memcpy(&blockCount, data + 28, sizeof(blockCount));
        size_t total = getFSInfo().totalBytes;
        size_t imageSize = blockSize * blockCount;
        // Для платы 16 МБ PlatformIO делает образ на 24 КБ больше раздела. Этот хвост пустой, его не записываем
        if (total && (imageSize < total || imageSize > total + 0x10000)) return F("Образ файловой системы собран для другой платы");
        job->left = total ? total : imageSize;
        if (imageSize != total) job->md5 = "";
        // новый образ стирает все файлы, поэтому файлы пользователя держим в памяти, пока он записывается
        freeMemory();
        bool enough = putUserDataToRam();
#ifdef ESP8266
        enough = enough && ESP.getMaxFreeBlockSize() > 6000;  // столько нужно, чтобы писать во flash
#endif
        if (!enough) {
            resumeWork();
            return F("Не хватает памяти, чтобы сохранить конфигурацию. Файлы можно загрузить по одному на странице /edit");
        }
        FileFS.end();
#ifdef ESP8266
        bool ok = Update.begin(job->left, U_FS);
#else
        bool ok = Update.begin(UPDATE_SIZE_UNKNOWN, U_SPIFFS);
#endif
        if (!ok) {
            String error = updateError();
            remountFS();
            resumeWork();
            return error;
        }
    }
    if (job->md5 != "") Update.setMD5(job->md5.c_str());
    job->started = true;
    return "";
}

void fileUpdateBegin(size_t size, const String& md5) {
    if (job) fileUpdateEnd(true);
    SerialPrint("i", F("Update"), F("file upload started"));
    job = new FileUpdate();
    job->size = size;
    job->md5 = md5;
}

void fileUpdateWrite(uint8_t* data, size_t size) {
    longWork();
    if (!job || size == 0 || job->error != "") return;
    if (!job->started) job->error = startFileUpdate(data, size);
    if (job->error != "") return;
    if (job->fs) {
        if (size > job->left) size = job->left;
        job->left -= size;
        if (size == 0) return;
    } else {
        job->board.scan(data, size);
        if (!job->packed) job->check.scan(data, size);
    }
    if (Update.write(data, size) != size) job->error = updateError();
}

String fileUpdateEnd(bool aborted) {
    if (!job) return F("Файл не получен");
    String error = job->error;
    if (error == "" && aborted) error = F("Загрузка прервалась");
    if (error == "" && !job->started) error = F("Файл пустой");
    if (error == "" && !job->fs && !job->packed && !job->board.fits()) error = job->board.error();
    if (error == "" && !job->fs && !job->packed && !job->check.ok()) error = F("Файл прошивки неполный или повреждён, на плате осталась прежняя прошивка");
    if (error == "" && job->fs && job->left) error = F("Файл образа неполный");
    if (error == "" && !Update.end(true)) error = updateError();
    if (job->started && error != "") {
#ifdef ESP32
        Update.abort();
#else
        bool ready = Update.end();  // недописанное отбрасывается
#ifdef ESP8266
        if (ready) eboot_command_clear();
#endif
#endif
    }
    if (job->started && job->fs) {
        if (error == "") {
            remountFS();
            saveUserDataToFlash();
            freeUserData();
        } else {
            rebuildFS();
            resumeWork();
        }
    }
    bool resume = job->freed && error != "";
    delete job;
    job = nullptr;
    if (resume) resumeWork();
    if (error == "") SerialPrint("i", F("Update"), F("file upload done"));
    else SerialPrint("E", F("Update"), error);
    return error;
}

#ifndef LIBRETINY
// Размер файла на сервере, -1 - узнать не удалось
static long remoteSize(const String& url) {
    WiFiClient client;
    HTTPClient http;
    http.setTimeout(5000);
    if (!http.begin(client, url)) return -1;
    int code = http.sendRequest("HEAD");
    long size = code == 200 ? http.getSize() : -1;
    http.end();
    return size;
}
#endif

bool upgradeFS(String path) {
    bool ret = false;
    fsImageSkipped = false;
#ifndef LIBRETINY   
    WiFiClient wifiClient;
    SerialPrint("!!!", F("Update"), String(F("Start upgrade FS... ")) + path);

    if (path == "" || path == "error") {
        SerialPrint("E", F("Update"), F("FS Path error"));
        saveUpdeteStatus("fs", PATH_ERROR);
        return ret;
    } 

    // Образ меньше раздела записался бы, но файловая система не смонтируется и будет отформатирована: интерфейса
    // не станет. Поэтому размер сверяем до записи, как при загрузке файлом
    long imageSize = remoteSize(path + F("littlefs.bin"));
    size_t total = getFSInfo().totalBytes;
    if (imageSize > 0 && total && (imageSize < (long)total || imageSize > (long)total + 0x10000)) {
        SerialPrint("E", F("Update"), String(F("littlefs.bin на сервере собран для другой платы: ")) + imageSize + F(" байт, раздел ") + total + F(". Обновление отменено"));
        saveUpdeteStatus("fs", UPDATE_FAILED);
        return ret;
    }
#ifdef ESP8266
    ESPhttpUpdate.rebootOnUpdate(false);
    t_httpUpdate_return retFS = ESPhttpUpdate.updateFS(wifiClient, path + F("littlefs.bin"));
    int lastError = ESPhttpUpdate.getLastError();
#endif
#ifdef ESP32
    httpUpdate.rebootOnUpdate(false);
    // обновляем little fs с помощью метода обновления spiffs!!!!
    HTTPUpdateResult retFS = httpUpdate.updateSpiffs(wifiClient, path + "littlefs.bin");
    int lastError = httpUpdate.getLastError();
#endif

    // если FS обновилась успешно
    if (retFS == HTTP_UPDATE_OK) {
        SerialPrint("!!!", F("Update"), F("FS upgrade done!"));
        // образ FS на флеше заменён, поэтому перемонтируем: запись по старым данным о блоках повредит новую FS
        remountFS();
        //HTTP.send(200, "text/plain", "FS upgrade done!");
        saveUpdeteStatus("fs", UPDATE_COMPLETED);
        ret = true;
    } else {
        // при остальных ошибках (сервер не ответил, файла нет, образ велик) до записи дело не дошло
        if (lastError == UPDATE_ERROR_STREAM || lastError == UPDATE_ERROR_WRITE || lastError == UPDATE_ERROR_ERASE || lastError == UPDATE_ERROR_MD5) rebuildFS();
        fsImageSkipped = lastError == HTTP_UE_SERVER_FILE_NOT_FOUND || lastError == HTTP_UE_TOO_LESS_SPACE;
        saveUpdeteStatus("fs", UPDATE_FAILED);
        if (retFS == HTTP_UPDATE_FAILED && fsImageSkipped) {
            SerialPrint("i", F("Update"), F("no littlefs.bin on server or it is too big, only firmware will be updated"));
        } else if (retFS == HTTP_UPDATE_FAILED) {
            SerialPrint("E", F("Update"), String(F("HTTP_UPDATE_FAILED ")) + String(lastError));
            replyHtml(F("<html><body>Ошибка обновления FS!<br>FS Update failed!<br><a href='/'>Home</a></body></html>"));
        } else if (retFS == HTTP_UPDATE_NO_UPDATES) {
            SerialPrint("E", F("Update"), F("HTTP_UPDATE_NO_UPDATES! DELETE /localota !!!"));
            //HTTP.send(200, "text/plain", "NO_UPDATES");
        }
    }
#endif    
    return ret;
}

bool upgradeBuild(String path) {
    bool ret = false;
#ifndef LIBRETINY     
    WiFiClient wifiClient;
    SerialPrint("!!!", F("Update"), String(F("Start upgrade BUILD... ")) + path);

    if (path == "" || path == "error") {
        SerialPrint("E", F("Update"), F("Build Path error"));
        saveUpdeteStatus("build", PATH_ERROR);
        return ret;
    } 
#if defined(esp8266_4mb) || defined(esp8266_16mb) || defined(esp8266_1mb) || defined(esp8266_1mb_ota) || defined(esp8266_2mb) || defined(esp8266_2mb_ota)
    ESPhttpUpdate.rebootOnUpdate(false);
    t_httpUpdate_return retBuild = ESPhttpUpdate.update(wifiClient, path + F("firmware.bin"));
    if (retBuild == HTTP_UPDATE_OK && !stagedFirmwareFits()) retBuild = HTTP_UPDATE_FAILED;
#endif
#ifdef ESP32
    httpUpdate.rebootOnUpdate(false);
    HTTPUpdateResult retBuild = httpUpdate.update(wifiClient, path + "firmware.bin");
#endif

    // если BUILD обновился успешно
    if (retBuild == HTTP_UPDATE_OK) {
        SerialPrint("!!!", F("Update"), F("BUILD upgrade done!"));
        replyHtml(F("<html><body>Обновление BUILD выполнено!<br>Build upgrade done!<br><a href='/'>Home</a></body></html>"));
        saveUpdeteStatus("build", UPDATE_COMPLETED);
        ret = true;
    } else {
        saveUpdeteStatus("build", UPDATE_FAILED);
        if (retBuild == HTTP_UPDATE_FAILED) {
            SerialPrint("E", F("Update"), F("HTTP_UPDATE_FAILED"));
            replyHtml(F("<html><body>Ошибка обновления прошивки!<br>Firmware update failed!<br><a href='/'>Home</a></body></html>"));
        } else if (retBuild == HTTP_UPDATE_NO_UPDATES) {
            SerialPrint("E", F("Update"), F("HTTP_UPDATE_NO_UPDATES"));
            replyHtml(F("<html><body>Нет обновлений!<br>No updates!<br><a href='/'>Home</a></body></html>"));
        }
    }
#endif    
    return ret;
}

void restartEsp() {
    Serial.println(F("Restart ESP...."));
    delay(1000);
    plannedRestart();
}

//теперь путь к обнавленю прошивки мы получаем из веб интерфейса
const String getBinPath() {
    String path = "error";
    int targetVersion = 400; //HACKFUCK local OTA version in PrepareServer.py
    String serverip;
    if (jsonRead(errorsHeapJson, F("chver"), targetVersion)) {
          if (targetVersion >= 400)
        {
            if (jsonRead(settingsFlashJson, F("serverip"), serverip))
            {
                if (serverip != "")
                {
                    path = jsonReadStr(settingsFlashJson, F("serverip")) + "/iotm/" + String(FIRMWARE_NAME) + "/" + String(targetVersion) + "/" ;
                }
            }
        }
    }
    else if (targetVersion >= 400) 
        {
            if (jsonRead(settingsFlashJson, F("serverlocal"), serverip)) {
                if (serverip != "") 
                {
                    path = jsonReadStr(settingsFlashJson, F("serverlocal")) + "/iotm/" + String(FIRMWARE_NAME) + "/" + String(targetVersion) + "/";
                }
            }
        }


    SerialPrint("i", F("Update"), String(F("server local: ")) + path);
    return path;
}

// Читает файл целиком. loaded = true только если содержимое в памяти полностью совпадает по размеру с файлом.
// Возвращает false, если файл есть, но прочитать его целиком не удалось (не хватило памяти)
static bool loadUserFile(const String& filename, String& content, bool& loaded) {
    content = "";
    loaded = false;
    String path = filepath(filename);
    if (!FileFS.exists(path)) return true;  // сохранять нечего
    auto file = FileFS.open(path, FILE_READ);
    if (!file) return false;
    size_t size = file.size();
    file.setTimeout(0);  // на ESP32 иначе в конце файла ожидание на секунду
    content = file.readString();
    file.close();
    loaded = content.length() == size;
    if (!loaded) {
        SerialPrint("E", F("Update"), String(F("file not loaded to RAM: ")) + path);
        content = "";
    }
    return loaded;
}

// https://t.me/IoTmanager/128814/164752 - убрал ограничение
bool putUserDataToRam() {
    saveValuesNow();  // в файле должны быть последние значения элементов
    bool ok = loadUserFile(F("config.json"), update.configJson, update.configLoaded);
    ok = loadUserFile(F("settings.json"), update.settingsFlashJson, update.settingsLoaded) && ok;
    ok = loadUserFile(F("layout.json"), update.layoutJson, update.layoutLoaded) && ok;
    ok = loadUserFile(F("scenario.txt"), update.scenarioTxt, update.scenarioLoaded) && ok;
    ok = loadUserFile(valuesFilePath(), update.valuesJson, update.valuesLoaded) && ok;
    ok = loadUserFile("dash.json", update.dashJson, update.dashLoaded) && ok;
    // update.chartsData = createDataBaseSting();
    return ok;
}

// записываем только то, что было полностью прочитано
void saveUserDataToFlash() {
    if (update.configLoaded) writeFile(F("/config.json"), update.configJson);
    if (update.settingsLoaded) writeFile(F("/settings.json"), update.settingsFlashJson);
    if (update.layoutLoaded) writeFile(F("/layout.json"), update.layoutJson);
    if (update.scenarioLoaded) writeFile(F("/scenario.txt"), update.scenarioTxt);
    if (update.valuesLoaded) writeFile(F(VALUES_FILE), update.valuesJson);
    if (update.dashLoaded) writeFile(F("/dash.json"), update.dashJson);
    // writeDataBaseSting(update.chartsData);
}

void saveUpdeteStatus(String key, int val) {
    const String path = "ota.json";
    String json = readFile(path, 1024);
    if (json == "failed") json = "{}";
    jsonWriteInt_(json, key, val);
    writeFile(path, json);
}