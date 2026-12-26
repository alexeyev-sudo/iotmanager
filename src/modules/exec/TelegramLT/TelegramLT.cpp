#include "Global.h"
#include "classes/IoTItem.h"
#include "utils/ServerAddr.h"
#include "utils/SysLog.h"
#include "utils/TimeUtils.h"

// Адрес собственного моста уведомлений (служба tgrelay на сервере).
// Поле «token» модуля теперь содержит КЛЮЧ клиента, выданный ботом-администратором,
// а не токен Telegram-бота. Настоящий токен хранится только на сервере.
// Впишите сюда адрес своего сервера, без него сообщения не отправляются.
#define TGLT_RELAY_URL "http://your-server.invalid:8085/telegram"

// Кодирует текст для передачи в теле запроса (UTF-8 -> %XX).
static String tgltUrlEncode(const String &s) {
    static const char hex[] = "0123456789ABCDEF";
    String out;
    out.reserve(s.length() * 3);
    for (size_t i = 0; i < s.length(); i++) {
        uint8_t c = (uint8_t)s[i];
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out += (char)c;
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

// Заменяет в TGLT_RELAY_URL имя сервера на адрес. Имя ищем сами с коротким ожиданием: если интернета нет, DNS ждал бы
// до 10 с, и всё это время плата ничего бы не делала. Если DNS не ответил, годится прошлый адрес, см. ServerAddr.h.
// Пустая строка - адрес неизвестен
static String tgltUrl(String &note) {
    String url(F(TGLT_RELAY_URL));
#if defined(ESP8266) || defined(ESP32)
    int from = url.indexOf(F("://"));
    from = from < 0 ? 0 : from + 3;
    int to = from;
    while (to < (int)url.length() && url[to] != ':' && url[to] != '/') to++;
    IPAddress ip;
    if (!findServer(url.substring(from, to), ip, 2000, note)) return "";
    return url.substring(0, from) + ip.toString() + url.substring(to);
#else
    return url;
#endif
}

class TelegramLT : public IoTItem {
   public:
    String _prevMsg = "";
    String _token;   // ключ клиента для моста
    String _chatID;  // не используется мостом, оставлен для совместимости
    unsigned long _minInterval = 3000;  // минимальный интервал между отправками, мс

    // Сообщения ждут отправки в очереди. Тревога должна приходить, пока её не выключат, поэтому, кроме паузы _minInterval, ограничений здесь нет.
    // Одинаковые сообщения в очередь второй раз не попадают, поэтому сценарий, который шлёт одно и то же часто,
    // очередь не забьёт
    static const uint8_t QUEUE_MAX = 5;
    static const unsigned long PAUSE_RETRY = 10000UL;       // первая пауза после неудачи
    static const unsigned long PAUSE_REFUSED = 180000UL;    // мост отказал (ключ, нет чатов): частые повторы не помогут
    static const unsigned long PAUSE_NO_SERVER = 60000UL;   // сервер недоступен: каждая попытка останавливает цикл до 3 с, пауза растёт до минуты
    static const unsigned long LOG_PAUSE = 3600000UL;       // в системный журнал не чаще раза в час
    std::vector<String> _queue;
    uint8_t _tries = 0;            // сколько раз пробовали отправить первое сообщение очереди
    unsigned long _lastTry = 0;
    unsigned long _wait = 0;       // сколько ждать после _lastTry до следующей попытки
    bool _fullLogged = false;
    bool _failing = false;         // сообщения сейчас не уходят
    bool _failLogged = false;      // об этом есть запись в системном журнале
    unsigned long _failAt = 0, _logAt = 0;
    String _reason;                // почему не ушло последнее

    TelegramLT(String parameters) : IoTItem(parameters) {
        jsonRead(parameters, "token", _token);
        jsonRead(parameters, "chatID", _chatID);
        int sec = 3;
        jsonRead(parameters, "interval", sec);
        if (sec < 0) sec = 0;
        _minInterval = (unsigned long)sec * 1000UL;
    }

    void sendTelegramMsg(bool often, String msg) {
        if (!often && _prevMsg == msg) return;  // уже доставлено
        for (auto &m : _queue)
            if (m == msg) return;  // уже ждёт отправки
        if (_queue.size() >= QUEUE_MAX) {
            // свежая тревога важнее старой
            if (!_fullLogged) SerialPrint("E", F("Telegram"), String(F("очередь заполнена, не отправлено: ")) + _queue[0]);
            _fullLogged = true;
            _queue.erase(_queue.begin());
            _tries = 0;
        }
        _queue.push_back(msg);
        trySend();
    }

    // 1 - мост принял сообщение и доставит его сам, 0 - отказал, -1 - сервер недоступен или временно не принимает,
    // -2 - отказал именно этому сообщению
    int postMsg(const String &msg) {
        String url = tgltUrl(_reason);
        if (url == "") {
            SerialPrint("E", F("Telegram"), _reason);
            return -1;
        }
        if (_reason != "") SerialPrint("i", F("Telegram"), _reason);
        WiFiClient client;
        HTTPClient http;
        http.setTimeout(3000);  // соединение и ожидание ответа: дольше плата стоять не должна
        http.begin(client, url);
        http.addHeader(F("Content-Type"), F("application/x-www-form-urlencoded"));
        String httpRequestData = String(F("url=https://api.telegram.org/bot")) + _token + F("/sendmessage?chat_id=") + _chatID + "&text=" + tgltUrlEncode(msg);
        int httpResponseCode = http.POST(httpRequestData);
        String payload = httpResponseCode > 0 ? http.getString() : String();
        http.end();
        SerialPrint("<-", F("Telegram"), "chat ID: " + _chatID + ", msg: " + msg);
        SerialPrint("->", F("Telegram"), "chat ID: " + _chatID + F(", server: ") + httpResponseCode);

        bool ok = httpResponseCode == 200 && strstr(payload.c_str(), "{\"ok\":true") != nullptr;
        if (ok)
            _prevMsg = msg;  // запоминаем только доставленное, иначе повтор после сбоя блокируется
        else
            Serial.printf_P(PSTR("Telegram error, msg from server: %s\n"), payload.c_str());
        value.valD = ok ? 1 : 0;
        regEvent(value.valD, payload);
        if (ok) return 1;
        _reason = String(F("ответ сервера ")) + httpResponseCode;
        if (httpResponseCode > 0) {
            _reason += ' ';
            _reason += payload.substring(0, 80);
        }
        if (httpResponseCode == 400 || httpResponseCode == 413) return -2;
        return httpResponseCode > 400 && httpResponseCode < 500 && httpResponseCode != 429 ? 0 : -1;
    }

    void trySend() {
        if (_queue.empty()) return;
        if (_lastTry && millis() - _lastTry < max(_wait, _minInterval)) return;
        if (!isNetworkActive()) return;  // отправим, когда появится сеть
        _lastTry = millis();
        if (!_lastTry) _lastTry = 1;
        int res = postMsg(_queue[0]);
        note(res);
        if (res == 1) {
            _tries = 0;
            _wait = 0;
            _fullLogged = false;
        } else {
            // Недоставленное сообщение ждёт в очереди, сколько понадобится
            if (_tries < 255) _tries++;
            if (res >= 0) _wait = PAUSE_REFUSED;
            else _wait = _tries > 3 ? PAUSE_NO_SERVER : PAUSE_RETRY << (_tries - 1);
            if (res != -2) return;
            SerialPrint("E", F("Telegram"), String(F("мост не принял это сообщение: ")) + _queue[0]);
            _tries = 0;
            _wait = PAUSE_REFUSED;
        }
        _queue.erase(_queue.begin());
    }

    // В системном журнале видно, что тревоги не доходили, почему и как долго. Одна неудача связи ещё не повод для записи,
    // а отказ моста пишем сразу
    void note(int res) {
        unsigned long now = millis();
        if (res == 1) {
            if (_failLogged) sysLog(String(F("Telegram: сообщения снова уходят. Не уходили ")) + prettyMillis(now - _failAt));
            _failing = _failLogged = false;
            return;
        }
        if (!_failing) {
            _failing = true;
            _failAt = now;
            if (res == -1) return;
        }
        if (_failLogged || (_logAt && now - _logAt < LOG_PAUSE)) return;
        _failLogged = true;
        _logAt = now ? now : 1;
        sysLog(String(F("Telegram: сообщения не уходят, ")) + _reason);
    }

    void loop() {
        IoTItem::loop();
        trySend();
    }

    IoTValue execute(String command, std::vector<IoTValue> &param) {
        if (param.size() == 1) {
            String strTmp;
            if (param[0].isDecimal && param[0].valS == "")
                strTmp = String(param[0].valD);
            else
                strTmp = param[0].valS;

            if (command == "sendMsg") {
                if (param.size()) {
                    sendTelegramMsg(false, strTmp);
                }
            } else if (command == "sendOftenMsg") {
                if (param.size()) {
                    sendTelegramMsg(true, strTmp);
                }
            }
        }
        return {};
    }

    IoTItem *getTlgrmDriver()
    {
        return this;
    }

    ~TelegramLT() {
        tlgrmItem = nullptr;
    };
};

void *getAPI_TelegramLT(String subtype, String param) {
    if (subtype == F("TelegramLT")) {
        return new TelegramLT(param);
    } else {
        return nullptr;
    }
}
