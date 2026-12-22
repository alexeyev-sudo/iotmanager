#pragma once
#include "Global.h"
#ifdef ESP32
#include <rom/spi_flash.h>
#if USE_LITTLEFS
#include <LittleFS.h>
#define FileFS LittleFS
#define FS_NAME "LittleFS_32"
#define CONFIG_LITTLEFS_SPIFFS_COMPAT 1
#else
#include <SPIFFS.h>
extern FS* filesystem;
#define FileFS SPIFFS
#define FS_NAME "SPIFFS_32"
#endif
#endif

#if defined(LIBRETINY)
#include <FS.h>

#include "LittleFS.h"

#define FileFS LittleFS
#define FS_NAME "LittleFS_LT"
#define FILE_READ "r"
#define FILE_WRITE "w"
#define FILE_APPEND "a"
#endif

#ifdef ESP8266
#if USE_LITTLEFS
#include "LittleFS.h"
extern FS LittleFS;
using littlefs_impl::LittleFSConfig;
extern FS* filesystem;
#define FileFS LittleFS
#define FS_NAME "LittleFS_8266"
#define FILE_READ "r"
#define FILE_WRITE "w"
#define FILE_APPEND "a"
#else
extern FS* filesystem;
#define FileFS SPIFFS
#define FS_NAME "SPIFFS_8266"
#endif
#endif

extern bool fileSystemInit();
extern void globalVarsSync();

// extern String getParamsJson();

extern void syncSettingsFlashJson();
extern bool reloadSettings();
extern void pruneValues();        // после configure(): убрать из values.json значения элементов, которых больше нет     // перечитать settings.json после замены файла, true - прочитан
extern void settingsAccepted();   // настройки в памяти получены целиком со страницы, их можно записывать
extern void syncValuesFlashJson();   // записать значения элементов, если они отличаются от уже записанных
extern void saveValuesNow();       // записать несохранённые значения сразу, вызывать перед перезагрузкой
extern void saveValuesByTimer();   // записать несохранённые значения, но не чаще VALUES_SAVE_INTERVAL_MS
extern String valuesFilePath();    // где сейчас лежат значения: VALUES_OLD_FILE, если он ещё не перенесён, иначе VALUES_FILE

extern const String getChipId();
extern void setChipId();
extern const String getUniqueId(const char* name);
extern uint32_t ESP_getChipId(void);
extern uint32_t ESP_getFlashChipId(void);
extern const String getMacAddress();
extern const String getWebVersion();
extern uint32_t getFlashChipIdNew();
