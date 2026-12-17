# -*- coding: utf-8 -*-
"""
Фальшивая плата IoTManager (ESP8266, прошивка 500, сборка esp8266_16mb).

Ведёт себя по отношению к веб-интерфейсу как настоящая прошивка: HTTP-сервер (порт 80 на плате) и WebSocket-сервер
(порт 81 на плате) в одном процессе. Протокол взят из proto_fw.md и исходников прошивки (src/WsServer.cpp,
src/WsSender.cpp, src/StandWebServer.cpp, src/modules/virtual/Loging/Loging.cpp ...).

Только стандартная библиотека Python 3.12.

Запуск:
    py -3.12 fakeboard.py --http 8080 --ws 8081 --root <папка веб-файлов> [--data <папка файлов платы>]
                          [--auth admin:admin | --noauth] [--fast] [--nosync]
"""
import argparse
import asyncio
import base64
import calendar
import collections
import hashlib
import json
import math
import os
import random
import re
import shutil
import struct
import sys
import time
import urllib.parse

# ---------------------------------------------------------------------------
# Константы прошивки
# ---------------------------------------------------------------------------
FW_VERSION = 500
FW_NAME = "esp8266_16mb"
CHIP_ID = "1234567-7654321"          # выдуманный chipId
FLASH_CHIP = FLASH_BUILD = 16 << 20   # память flash: на микросхеме и на сколько рассчитана сборка (--flash)
START_DATETIME = 1661990400          # Const.h: имя файла графика = unix - START_DATETIME
WS_SLOTS = 5                         # WEBSOCKETS_SERVER_CLIENT_MAX
WS_PAGES_MAX = 3                     # WS_PAGES_MAX
WS_MAX_DATA = 15 * 1024              # WEBSOCKETS_MAX_DATA_SIZE -> close 1009
WS_FRAME = 1024                      # WEB_SOCKETS_FRAME_SIZE
WS_PARAMS_SIZE = 1000                # WS_PARAMS_SIZE
WS_ALIVE_CHECKS = 3
ORDER_FIFO_SIZE = 16
SETTINGS_MAX = 4096                  # SETTINGS_MAX_SIZE
STATUS_RESEND_S = 300                # STATUS_RESEND_INTERVAL_MS
FS_TOTAL = 14680064                  # LittleFS 16 МБ сборки, примерно
AUTH_TOKENS_MAX = 4
AUTH_TOKEN_TTL = 3600
FILE_TAG_MAX_SIZE = 300000

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_TEMPLATES = os.path.join(HERE, "..", "..", "data_svelte")  # items.json и widgets.json проекта

# Файлы, которые есть только на плате: по HTTP всегда берутся из папки данных, даже если такие же лежат в --root
BOARD_FILES = {"/settings.json", "/config.json", "/layout.json", "/scenario.txt", "/values.json",
               "/devlist.json", "/ota.json", "/myProfile.json", "/flashProfile.json", "/wifi_last.json"}

# Модули, собранные в esp8266_16mb (platformio.ini:868-889) -> подтипы элементов
BUILT_SUBTYPES = {"Cron", "Loging", "IoTMath", "Runtime", "Timer", "Variable", "VButton", "Dht1122t", "Dht1122h",
                  "Ds18b20", "Pressure", "PressureFan", "BurstFireSSR", "ButtonIn", "ButtonOut", "Dimmer8266",
                  "TelegramLT", "Thermostat"}

MIME = {".html": "text/html", ".htm": "text/html", ".css": "text/css", ".txt": "text/plain",
        ".js": "application/javascript", ".json": "application/json", ".png": "image/png", ".gif": "image/gif",
        ".jpg": "image/jpeg", ".ico": "image/x-icon", ".svg": "image/svg+xml", ".ttf": "application/x-font-ttf",
        ".otf": "application/x-font-opentype", ".woff": "application/font-woff", ".woff2": "application/font-woff2",
        ".eot": "application/vnd.ms-fontobject", ".sfnt": "application/font-sfnt", ".xml": "text/xml",
        ".pdf": "application/pdf", ".zip": "application/zip", ".gz": "application/x-gzip",
        ".appcache": "text/cache-manifest"}


def is_board_file(path):
    return (path in BOARD_FILES or path.startswith("/lg/") or path.startswith("/db/")
            or (path.startswith("/dash") and path.endswith(".json")))


def mime_type(path):
    ext = os.path.splitext(path)[1].lower()
    return MIME.get(ext, "application/octet-stream")


# ---------------------------------------------------------------------------
# JSON и числа так, как их пишет прошивка
# ---------------------------------------------------------------------------
def jdump(obj):
    """Компактный JSON, как ArduinoJson: без пробелов, UTF-8 как есть."""
    return json.dumps(obj, ensure_ascii=False, separators=(",", ":"))


def json_escape(s):
    """Строка JSON в кавычках: как jsonEscapeInto/jsonAppendString (WsSender.cpp:194-217)."""
    out = ['"']
    for c in s:
        if c == '"':
            out.append('\\"')
        elif c == "\\":
            out.append("\\\\")
        elif c == "\n":
            out.append("\\n")
        elif c == "\r":
            out.append("\\r")
        elif c == "\t":
            out.append("\\t")
        elif ord(c) < 0x20:
            out.append("\\u%04x" % ord(c))
        else:
            out.append(c)
    out.append('"')
    return "".join(out)


def parse_json_object(text):
    """Объект JSON в начале текста (как ArduinoJson: хвост после значения не мешает). None, если не объект."""
    if isinstance(text, bytes):
        try:
            text = text.decode("utf-8")
        except UnicodeDecodeError:
            return None
    t = text.lstrip(" \t\r\n")
    try:
        obj, _ = json.JSONDecoder().raw_decode(t)
    except ValueError:
        return None
    return obj if isinstance(obj, dict) else None


def scalar_str(v):
    """Значение поля JSON как строка (ArduinoJson as<String>)."""
    if isinstance(v, bool):
        return "true" if v else "false"
    if isinstance(v, int):
        return str(v)
    if isinstance(v, float):
        return str(int(v)) if v.is_integer() else repr(v)
    if v is None:
        return "null"
    if isinstance(v, str):
        return v
    return jdump(v)


def to_int(v, default=0):
    """jsonReadInt: числа, строки с числом в начале, иначе default."""
    if isinstance(v, bool):
        return int(v)
    if isinstance(v, int):
        return v
    if isinstance(v, float):
        return int(v) if math.isfinite(v) else default
    if isinstance(v, str):
        m = re.match(r"\s*([-+]?\d+)", v)
        return int(m.group(1)) if m else default
    return default


def to_float(v, default=0.0):
    if isinstance(v, (int, float)) and not isinstance(v, bool):
        return float(v)
    if isinstance(v, str):
        m = re.match(r"\s*([-+]?(\d+\.?\d*|\.\d+)([eE][-+]?\d+)?)", v)
        return float(m.group(1)) if m else default
    return default


def f32(v):
    """Число float32, как на ESP."""
    try:
        return struct.unpack("<f", struct.pack("<f", v))[0]
    except (OverflowError, struct.error):
        return math.copysign(math.inf, v)


def arduino_float(v):
    """String(float): два знака после точки (StringUtils.cpp floatText)."""
    v = f32(v)
    if math.isnan(v):
        return "nan"
    if math.isinf(v):
        return "inf" if v > 0 else "-inf"
    return "%.2f" % v


def c_round(x, digits):
    """round() из C: половина - от нуля."""
    sot = 10 ** digits
    if not math.isfinite(x):
        return x
    return math.copysign(math.floor(abs(x) * sot + 0.5), x) / sot


def is_digit_dot_comma_str(s):
    """StringUtils.cpp isDigitDotCommaStr: пустая строка - число 0, минус только первым, одна точка."""
    if s == "":
        return True
    dot = False
    digit = False
    for i, c in enumerate(s):
        if c.isdigit() and c.isascii():
            digit = True
        elif c == "-":
            if i != 0:
                return False
        elif c == ".":
            if dot:
                return False
            dot = True
        else:
            return False
    return digit


def pretty_seconds(sec):
    """TimeUtils.cpp prettySeconds: hh:mm:ss или Nd hh:mm."""
    sec = int(sec)
    s = sec % 60
    m = (sec // 60) % 60
    h = (sec // 3600) % 24
    d = sec // 86400
    if d:
        return "%dd %02d:%02d" % (d, h, m)
    return "%02d:%02d:%02d" % (h, m, s)


def pretty_bytes(n):
    if n < 1024:
        return "%db" % n
    if n < 1024 * 1024:
        return "%.2fkB" % (n / 1024.0)
    return "%.2fMB" % (n / 1024.0 / 1024.0)


def fnv1a(data):
    h = 2166136261
    for b in data:
        h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return h


def str_date_to_unix(s):
    """NTP.cpp strDateToUnix: dd.mm.yyyy -> полночь этой даты (как unix). Неверная дата -> 0."""
    m = re.match(r"\s*(\d+)\.(\d+)\.(\d+)", s or "")
    if not m:
        return 0
    try:
        return calendar.timegm((int(m.group(3)), int(m.group(2)), int(m.group(1)), 0, 0, 0))
    except (ValueError, OverflowError):
        return 0


# ---------------------------------------------------------------------------
# Журнал для тестов (/__fake/log)
# ---------------------------------------------------------------------------
class EventLog:
    def __init__(self):
        self.items = collections.deque(maxlen=20000)

    def add(self, **kw):
        kw["t"] = round(time.time(), 3)
        self.items.append(kw)

    def take(self, clear):
        out = list(self.items)
        if clear:
            self.items.clear()
        return out


LOG = EventLog()


# ---------------------------------------------------------------------------
# "Флешка" платы: папка данных. --root только для чтения (веб-файлы)
# ---------------------------------------------------------------------------
class BoardFS:
    def __init__(self, data, root):
        self.data = os.path.abspath(data)
        self.root = os.path.abspath(root) if root else None
        os.makedirs(self.data, exist_ok=True)

    @staticmethod
    def norm(path):
        return path if path.startswith("/") else "/" + path

    def _real(self, base, path):
        if base is None:
            return None
        rel = self.norm(path).lstrip("/")
        p = os.path.normpath(os.path.join(base, rel)) if rel else base
        if p != base and not p.startswith(base + os.sep):
            return None  # попытка выйти за пределы папки
        return p

    def real(self, path):
        return self._real(self.data, path)

    def exists(self, path):
        p = self.real(path)
        return bool(p) and os.path.exists(p)

    def isdir(self, path):
        p = self.real(path)
        return bool(p) and os.path.isdir(p)

    def read(self, path):
        p = self.real(path)
        if not p or not os.path.isfile(p):
            return None
        with open(p, "rb") as f:
            return f.read()

    def read_any(self, path):
        """Для отправки файла по WebSocket: сначала папка данных, потом --root."""
        data = self.read(path)
        if data is not None:
            return data
        p = self._real(self.root, path)
        if p and os.path.isfile(p):
            with open(p, "rb") as f:
                return f.read()
        return None

    def http_file(self, path):
        """Для HTTP: файлы платы - из папки данных, остальные - сначала из --root."""
        order = [self.data] if is_board_file(path) else [self.root, self.data]
        for base in order:
            p = self._real(base, path)
            if p and os.path.isfile(p):
                return p
        return None

    def write(self, path, data):
        """Запись через ~tmp и переименование (FileUtils.cpp replaceFile)."""
        p = self.real(path)
        if not p or os.path.isdir(p):
            return False
        try:
            os.makedirs(os.path.dirname(p), exist_ok=True)
            tmp = os.path.join(os.path.dirname(p), "~tmp")
            with open(tmp, "wb") as f:
                f.write(data)
            os.replace(tmp, p)
            return True
        except OSError:
            return False

    def append(self, path, data):
        p = self.real(path)
        if not p:
            return False
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "ab") as f:
            f.write(data)
        return True

    def remove_empty_parents(self, p):
        """LittleFS на ESP8266 удаляет папку вместе с последним файлом."""
        d = os.path.dirname(p)
        while d != self.data and d.startswith(self.data):
            try:
                if os.listdir(d):
                    break
                os.rmdir(d)
            except OSError:
                break
            d = os.path.dirname(d)

    def remove(self, path):
        p = self.real(path)
        if not p or not os.path.exists(p) or p == self.data:
            return False
        if os.path.isdir(p):
            shutil.rmtree(p, ignore_errors=True)
        else:
            os.remove(p)
        self.remove_empty_parents(p)
        return True

    def listdir(self, path):
        p = self.real(path)
        if not p or not os.path.isdir(p):
            return []
        out = []
        for name in sorted(os.listdir(p)):
            full = os.path.join(p, name)
            out.append((name, os.path.isdir(full), 0 if os.path.isdir(full) else os.path.getsize(full)))
        return out

    def used(self):
        total = 8192
        for dirpath, dirnames, filenames in os.walk(self.data):
            total += 4096 * len(dirnames)
            for fn in filenames:
                try:
                    total += (os.path.getsize(os.path.join(dirpath, fn)) + 4095) // 4096 * 4096
                except OSError:
                    pass
        return total


# ---------------------------------------------------------------------------
# Файлы по умолчанию (создаются при первом запуске)
# ---------------------------------------------------------------------------
def default_settings(auth):
    s = collections.OrderedDict()
    s["name"] = "Теплица"
    s["apssid"] = "IoTmanager"
    s["appass"] = ""
    s["routerssid"] = ["home", "dacha"]
    s["routerpass"] = ["homepass1", "dachapass2"]
    s["timezone"] = 3
    s["ntp"] = "pool.ntp.org"
    s["weblogin"] = auth[0]
    s["webpass"] = auth[1]
    s["mqttServer"] = "m.example.com"
    s["mqttPort"] = 1883
    s["mqttPrefix"] = "/demo"
    s["mqttUser"] = "user1"
    s["mqttPass"] = "mqttpass1"
    s["HOMEd_names"] = 0
    s["serverip"] = "http://ota.example.com"
    s["serverlocal"] = ""
    s["log"] = 0
    s["serlog"] = 0
    s["mqttin"] = 0
    s["udps"] = 1
    s["wg"] = "group1"
    s["stat"] = 0
    s["i2c"] = 0
    s["pinSCL"] = 0
    s["pinSDA"] = 0
    s["i2cFreq"] = 100000
    s["safePins"] = ""
    s["hidemenu"] = 0
    return s


# запасные шаблоны, если items.json/widgets.json проекта недоступны
FALLBACK_ITEMS = {
    "Ds18b20": {"global": 0, "type": "Reading", "subtype": "Ds18b20", "id": "dstmp", "widget": "anydataTmp",
                "page": "Сенсоры", "descr": "DS температура", "int": 15, "pin": 2, "index": 0, "addr": "",
                "errVal": "-127", "round": 1, "moduleName": "Ds18b20"},
    "Pressure": {"global": 0, "type": "Reading", "subtype": "Pressure", "id": "press", "widget": "anydataBar",
                 "page": "Сенсоры", "descr": "Давление", "int": 1, "pin": 0, "out": "0.5-4.5", "pMin": 0,
                 "pMax": 30, "adc": 0, "plus": 0, "multiply": 1, "round": 1, "moduleName": "Pressure"},
    "ButtonOut": {"global": 0, "type": "Writing", "subtype": "ButtonOut", "needSave": 0, "id": "btn",
                  "widget": "toggle", "page": "Кнопки", "descr": "Освещение", "int": 0, "inv": 0, "pin": 2,
                  "moduleName": "ButtonOut"},
    "Dimmer8266": {"global": 0, "type": "Writing", "subtype": "Dimmer8266", "id": "fan", "widget": "range100",
                   "page": "Кнопки", "descr": "Вентилятор", "int": 0, "zc": 0, "triac": 12, "edge": 1, "mode": 1,
                   "minPwr": 40, "shift": 500, "pulse": 200, "mains": 50, "min": 0, "max": 100, "step": 1,
                   "val": 0, "moduleName": "Dimmer8266"},
    "Variable": {"global": 0, "type": "Reading", "subtype": "Variable", "id": "txt", "needSave": 0,
                 "widget": "inputTxt", "page": "Ввод", "descr": "Введите текст", "int": "0", "val": "текст",
                 "moduleName": "Variable"},
    "VButton": {"global": 0, "type": "Reading", "subtype": "VButton", "id": "vbtn", "needSave": 0,
                "widget": "toggle", "page": "Кнопки", "descr": "Кнопка", "int": "0", "val": "0",
                "moduleName": "VButton"},
    "Loging": {"global": 0, "type": "Writing", "subtype": "Loging", "id": "log", "widget": "chart2",
               "page": "Графики", "descr": "Температура", "int": 5, "logid": "t", "daysSave": 5, "daysShow": 0,
               "points": 300, "moduleName": "Loging"},
}
FALLBACK_WIDGETS = [
    {"name": "anydataTmp", "label": "Температура", "widget": "anydata", "after": "°С", "icon": "thermometer"},
    {"name": "anydataBar", "label": "давление Bar", "widget": "anydata", "after": "bar", "icon": "speedometer"},
    {"name": "toggle", "label": "Переключатель", "widget": "toggle", "icon": "", "iconOff": ""},
    {"name": "range100", "label": "Ползунок 0–100", "widget": "range", "after": "%", "k": 1, "min": 0,
     "max": 100, "debounce": 500},
    {"name": "inputTxt", "label": "Ввод текста", "widget": "input", "size": "small", "color": "orange",
     "type": "text"},
    {"name": "inputDgt", "label": "Ввод числа", "widget": "input", "color": "blue", "type": "number"},
    {"name": "inputDate", "label": "Ввод даты", "widget": "input", "size": "small", "color": "orange",
     "type": "date"},
    {"name": "chart2", "label": "График с точками", "widget": "chart", "maxCount": 86400, "dateFormat": "HH:mm"},
]


def load_templates(tdir):
    items, widgets = None, None
    try:
        with open(os.path.join(tdir, "items.json"), encoding="utf-8") as f:
            items = json.load(f)
        with open(os.path.join(tdir, "widgets.json"), encoding="utf-8") as f:
            widgets = json.load(f)
    except (OSError, ValueError):
        pass
    return items, widgets


def item_template(items, subtype, widget=None):
    if items:
        for it in items:
            if it.get("subtype") == subtype and (widget is None or it.get("widget") == widget):
                return dict(it)
    t = FALLBACK_ITEMS.get(subtype)
    return dict(t) if t else {"subtype": subtype}


def build_default_config(items_tpl):
    """config.json из шаблонов items.json: датчики, кнопка, диммер, переменные, график."""
    plan = [
        ("Ds18b20", None, {"id": "temp", "page": "Теплица", "descr": "Температура", "int": 5, "round": 1}),
        ("Pressure", None, {"id": "press", "page": "Теплица", "descr": "Давление", "int": 3}),
        ("ButtonOut", None, {"id": "relay", "page": "Управление", "descr": "Насос", "needSave": 1, "pin": 12}),
        ("Dimmer8266", None, {"id": "fan", "page": "Управление", "descr": "Вентилятор"}),
        ("VButton", None, {"id": "auto", "page": "Управление", "descr": "Автомат", "needSave": 1}),
        ("Variable", "inputTxt", {"id": "txt", "page": "Управление", "descr": "Сообщение", "val": "Привет"}),
        ("Variable", "inputDgt", {"id": "setp", "page": "Управление", "descr": "Уставка", "val": "25",
                                  "round": 1, "needSave": 1}),
        ("Loging", "chart2", {"id": "tlog", "logid": "temp", "page": "Графики", "descr": "Температура",
                              "int": 5, "daysShow": 1, "daysSave": 5, "points": 300}),
    ]
    cfg = []
    for order, (subtype, widget, over) in enumerate(plan, 1):
        t = item_template(items_tpl, subtype, widget)
        if subtype == "Variable" and widget == "inputDgt" and items_tpl is None:
            t.update({"widget": "inputDgt", "round": 0})
        t.pop("name", None)
        t.pop("num", None)
        if subtype == "Loging":
            t.setdefault("logid", "temp")
        t.update(over)
        t["order"] = order
        cfg.append(t)
    return cfg


def build_default_layout(config, widgets_tpl, root):
    wmap = {w.get("name"): w for w in (widgets_tpl or FALLBACK_WIDGETS)}
    layout = []
    order = 0
    for it in config:
        w = wmap.get(it.get("widget"))
        if not w:
            continue
        e = dict(w)
        e["page"] = it.get("page", "")
        e["descr"] = it.get("descr", "")
        e["topic"] = root + "/" + it["id"]
        e["order"] = order
        order += 1
        layout.append(e)
        if it.get("subtype") == "Loging" and "inputDate" in wmap:
            d = dict(wmap["inputDate"])
            d["page"] = it.get("page", "")
            d["descr"] = "День"
            d["topic"] = root + "/" + it["id"] + "-date"
            d["order"] = order
            order += 1
            layout.append(d)
    return layout


DEFAULT_SCENARIO = """if temp > 28 & auto == 1 then relay = 1
if temp < 24 & auto == 1 then relay = 0
if press > 9 then fan = 100
"""

FLASH_PROFILE = {
    "projectProp": {"platformio": {"default_envs": FW_NAME, "data_dir": "data_svelte"}},
    "modules": {
        "virtual_elments": [{"path": "src/modules/virtual/" + m, "active": True} for m in
                            ("Cron", "Loging", "Math", "Runtime", "Timer", "Variable", "VButton")],
        "sensors": [{"path": "src/modules/sensors/" + m, "active": True} for m in
                    ("Dht1122", "Ds18b20", "Pressure")],
        "exec": [{"path": "src/modules/exec/" + m, "active": True} for m in
                 ("BurstFireSSR", "ButtonIn", "ButtonOut", "Dimmer8266", "TelegramLT", "Thermostat")],
    },
}


def make_history(fs, item_id, tz, days=3):
    """История графика: файл на каждый день, точка каждые 5 минут, формат {"x":..,"y1":..},"""
    now = int(time.time())
    local_now = now + tz * 3600
    today_midnight_local = local_now - local_now % 86400
    for back in range(days, -1, -1):
        day_local = today_midnight_local - back * 86400
        start_utc = day_local - tz * 3600 + 60     # файл создан в начале суток (по местному времени)
        end_utc = min(start_utc + 86400 - 120, now)
        parts = []
        t = start_utc
        while t <= end_utc:
            hour = ((t + tz * 3600) % 86400) / 3600.0
            y = 22 + 4 * math.sin((hour - 9) / 24.0 * 2 * math.pi) + random.uniform(-0.4, 0.4)
            parts.append('{"x":%d,"y1":%s},' % (t, ("%.6g" % round(y, 1))))
            t += 300
        if not parts:
            continue
        path = "/lg/%s/%d.txt" % (item_id, start_utc - START_DATETIME)
        fs.write(path, "".join(parts).encode())
        if back == 0:
            fs.write("/db/%s.txt" % item_id, path.encode())


def ensure_defaults(fs, templates_dir, auth, log):
    items_tpl, widgets_tpl = load_templates(templates_dir)
    created = []
    s = default_settings(auth)
    if not fs.exists("/settings.json"):
        fs.write("/settings.json", jdump(s).encode())
        created.append("settings.json")
    root = s["mqttPrefix"] + "/" + CHIP_ID
    cur = parse_json_object(fs.read("/settings.json") or b"") or {}
    if isinstance(cur.get("mqttPrefix"), str):
        root = cur["mqttPrefix"] + "/" + CHIP_ID
    if not fs.exists("/config.json"):
        cfg = build_default_config(items_tpl)
        fs.write("/config.json", json.dumps(cfg, ensure_ascii=False, indent=1).encode())
        created.append("config.json")
        if not fs.exists("/layout.json"):
            fs.write("/layout.json", json.dumps(build_default_layout(cfg, widgets_tpl, root),
                                                ensure_ascii=False, indent=1).encode())
            created.append("layout.json")
    if not fs.exists("/scenario.txt"):
        fs.write("/scenario.txt", DEFAULT_SCENARIO.encode())
        created.append("scenario.txt")
    if not fs.exists("/values.json"):
        fs.write("/values.json", b'{"relay":"0","auto":"1","setp":"25.0"}')
        created.append("values.json")
    if not fs.exists("/flashProfile.json"):
        fs.write("/flashProfile.json", jdump(FLASH_PROFILE).encode())
        created.append("flashProfile.json")
    if not fs.exists("/items.json"):
        fs.write("/items.json", json.dumps(items_tpl or [{"name": "Выберите элемент", "num": 0}] +
                                           ([] if items_tpl else list(FALLBACK_ITEMS.values())),
                                           ensure_ascii=False, indent=4).encode())
        created.append("items.json")
    if not fs.exists("/widgets.json"):
        fs.write("/widgets.json", json.dumps(widgets_tpl or FALLBACK_WIDGETS, ensure_ascii=False,
                                             indent=4).encode())
        created.append("widgets.json")
    for name in ("edit.htm.gz", "favicon.ico"):  # общие файлы проекта, без личных данных
        src = os.path.join(templates_dir, name)
        if not fs.exists("/" + name) and os.path.isfile(src):
            with open(src, "rb") as f:
                fs.write("/" + name, f.read())
            created.append(name)
    if not fs.exists("/lg"):
        tz = to_int(cur.get("timezone", 3))
        make_history(fs, "tlog", tz)
        created.append("lg/tlog/*")
    if created:
        log("созданы файлы платы: " + ", ".join(created))


# ---------------------------------------------------------------------------
# Элементы конфигурации (IoTItem и модули)
# ---------------------------------------------------------------------------
class Item:
    local = True

    def __init__(self, board, conf):
        self.b = board
        self.conf = conf
        self.id = scalar_str(conf.get("id", ""))
        self.subtype = scalar_str(conf.get("subtype", "")) if "subtype" in conf else ""
        iv = to_int(conf.get("int", 0))
        self.interval = abs(iv) / 1000.0 if iv < 0 else float(iv)  # секунды (отрицательное - мс)
        self.multiply = to_float(conf.get("multiply", 1), 1.0) if "multiply" in conf else 1.0
        self.plus = to_float(conf.get("plus", 0)) if "plus" in conf else 0.0
        self.round = to_int(conf.get("round", -1)) if "round" in conf else -1
        self.num_digits = to_int(conf.get("numDigits", 1)) if "numDigits" in conf else 1
        self.map = [0, 0, 0, 0]
        mp = scalar_str(conf.get("map", "")) if "map" in conf else ""
        if mp:
            parts = mp.split(",")
            self.map = [to_int(parts[i]) if i < len(parts) else 0 for i in range(4)]
        self.need_save = bool(to_int(conf.get("needSave", 0)))
        self.valD = 0.0
        self.valS = ""
        self.is_decimal = True
        self.sent_hash = None
        self.sent_at = 0.0
        self.next_at = 0.0
        self.init_module()
        if "val" in conf:  # начальное значение
            self.set_value_str(scalar_str(conf["val"]), gen=False)
        if self.need_save and self.id in board.values:  # сохранённое значение, без multiply/plus/map
            v = scalar_str(board.values[self.id])
            self.is_decimal = is_digit_dot_comma_str(v)
            if self.is_decimal:
                self.valD = to_float(v)
                self.round_value()
            else:
                self.valS = v
            board.publish_status(self.id, self.valS)

    def init_module(self):
        pass

    # --- значение ---
    def round_value(self):
        if not self.is_decimal:
            return self.valS
        if 0 <= self.round <= 6:
            self.valD = c_round(self.valD, self.round)
            w = self.num_digits + self.round
            if math.isnan(self.valD) or math.isinf(self.valD):
                txt = "nan" if math.isnan(self.valD) else ("inf" if self.valD > 0 else "-inf")
                self.valS = txt.rjust(w)
            else:
                self.valS = "%0*.*f" % (w, self.round, f32(self.valD))
        else:
            self.valS = arduino_float(self.valD)
        return self.valS

    def get_value(self):
        return self.round_value() if self.is_decimal else self.valS

    def set_value_str(self, s, gen=True):
        """IoTItem::setValue(String)."""
        self.is_decimal = is_digit_dot_comma_str(s)
        if self.is_decimal:
            self.valD = to_float(s)
            self.round_value()
        else:
            self.valS = s
        self.set_value(gen)

    def set_value(self, gen=True):
        """IoTItem::setValue(IoTValue)."""
        if self.is_decimal:
            self.reg_event_float(self.valD, gen)
        else:
            self.reg_event(self.valS, gen)

    def reg_event_float(self, v, gen=True):
        self.valD = v
        self.is_decimal = True
        if self.multiply:
            self.valD *= self.multiply
        if self.plus:
            self.valD += self.plus
        if self.map[0] != self.map[1]:
            m = self.map
            self.valD = (self.valD - m[0]) * (m[3] - m[2]) / (m[1] - m[0]) + m[2]
        self.reg_event(self.round_value(), gen)

    def reg_event(self, value, gen=True):
        """IoTItem::regEvent: неизменившееся значение повторяется не чаще раза в 300 с."""
        if self.need_save:
            self.b.store_value(self.id, value)
        h = hash(value)
        now = time.monotonic()
        if not self.sent_at or h != self.sent_hash or now - self.sent_at >= STATUS_RESEND_S:
            self.sent_hash = h
            self.sent_at = now
            self.b.publish_status(self.id, value)

    def forget_sent(self):
        self.sent_at = 0.0

    # --- периодическая работа ---
    def loop(self, now):
        if self.interval > 0 and now >= self.next_at:
            self.next_at = now + self.interval
            self.do_by_interval()

    def do_by_interval(self):
        pass

    def publish_value(self, client):
        pass

    def clear_history(self):
        pass


class SensorItem(Item):
    """Ds18b20 / Dht1122 / Pressure: случайное блуждание, иногда nan у датчиков температуры."""

    def init_module(self):
        st = self.subtype
        if st == "Pressure":
            self.base, self.spread, self.lo, self.hi, self.nan_chance = 7.0, 0.15, 3.0, 11.0, 0.0
        elif st == "Dht1122h":
            self.base, self.spread, self.lo, self.hi, self.nan_chance = 55.0, 0.6, 30.0, 90.0, 0.03
        else:
            self.base, self.spread, self.lo, self.hi, self.nan_chance = 23.0, 0.25, 15.0, 35.0, 0.07
        self.cur = self.base + random.uniform(-1, 1)

    def do_by_interval(self):
        if random.random() < self.nan_chance:
            self.reg_event_float(math.nan)
            self.b.serial_print("E", self.subtype, "'%s' ошибка чтения датчика" % self.id)
            return
        self.cur += random.uniform(-self.spread, self.spread) + (self.base - self.cur) * 0.05
        self.cur = max(self.lo, min(self.hi, self.cur))
        self.reg_event_float(self.cur)


class IntItem(Item):
    """ButtonOut / VButton: значение - целое (String)(int)valD."""

    def init_module(self):
        self.round = 0
        self.interval_cfg = self.interval
        self.interval = 0.0  # у ButtonOut int - длительность импульса, периодической работы нет

    def get_value(self):
        return str(int(self.valD)) if math.isfinite(self.valD) else "0"

    def set_value_str(self, s, gen=True):
        self.is_decimal = is_digit_dot_comma_str(s)
        if self.is_decimal:
            self.valD = to_float(s)
        else:
            self.valS = s  # valD прежнее: отправится старое значение
        self.set_value(gen)

    def set_value(self, gen=True):
        self.valD = float(int(self.valD)) if math.isfinite(self.valD) else 0.0
        self.valS = self.get_value()
        self.reg_event(self.get_value(), gen)


class DimmerItem(Item):
    def set_value(self, gen=True):
        self.reg_event_float(self.valD, gen)


class DateItem(Item):
    """Элемент <id>-date, создаётся графиком (Loging.cpp:510-563)."""

    def __init__(self, board, conf):
        super().__init__(board, conf)
        self.is_decimal = False
        self.first_time = True

    def set_value_str(self, s, gen=True):
        self.valS = s
        self.set_value(gen)

    def set_value(self, gen=True):
        self.reg_event(self.valS, gen)
        # дата изменилась: история графика всем страницам
        log_id = self.id.split("-")[0]
        for it in self.b.items:
            if it.subtype == "Loging" and it.id == log_id:
                it.publish_value(-1)

    def get_value(self):
        return self.valS

    def set_today(self):
        self.set_value_str(self.b.today_str())
        self.b.serial_print("i", "Loging", "today date set " + self.b.today_str())

    def do_by_interval(self):
        if self.b.time_synced and self.first_time:
            self.set_today()
            self.first_time = False


class LogingItem(Item):
    """График (Loging.cpp)."""

    def init_module(self):
        c = self.conf
        self.logid = scalar_str(c.get("logid", ""))
        self.points = min(to_int(c.get("points", 0)), 300)
        self.days = to_int(c.get("daysSave", 1)) * 86400
        self.days_show = to_int(c.get("daysShow", 1)) * 86400
        minutes = to_int(c.get("int", 0))
        self.interval = minutes * (2 if self.b.fast else 60)
        self.date_item = DateItem(self.b, {"id": self.id + "-date", "int": "20", "subtype": "date"})
        self.b.items.append(self.date_item)  # конструктор добавляет элемент даты раньше самого графика

    def get_value(self):
        return ""

    def topic(self):
        return self.b.root + "/" + self.id

    def files(self):
        names = [n for n, isdir, _ in self.b.fs.listdir("/lg/" + self.id) if not isdir and n != "~tmp"]
        return sorted(names)

    def file_local_time(self, name):
        try:
            return int(name.split(".")[0]) + START_DATETIME + self.b.tz() * 3600
        except ValueError:
            return 0

    def publish_value(self, client):
        """История выбранного дня: charta на каждый файл, или пустой chartb всем."""
        req = str_date_to_unix(self.date_item.valS)
        meta = '{"maxCount":86400,"topic":"%s"}' % self.topic()
        no_data = True
        for name in self.files():
            t = self.file_local_time(name)
            if req - self.days_show < t < req + 86400:
                no_data = False
                self.b.send_file("/lg/%s/%s" % (self.id, name), "charta", meta, client)
        if no_data:
            self.b.send_chars("chartb", '{"maxCount":0,"topic":"%s","status":[]}' % self.topic(), -1)

    def reg_event(self, value, gen=True):
        """Точку отправляем, только если выбран сегодняшний день."""
        if self.date_item.valS == self.b.today_str():
            js = '{"maxCount":86400,"topic":"%s","status":[{"x":%d,"y1":%s}]}' % (
                self.topic(), int(self.b.now()), value)
            self.b.send_chars("chartb", js, -1)

    def _log_point(self, value, module="Loging"):
        if value == "":
            self.b.serial_print("E", module, "'%s' loging value is empty, return" % self.id)
            return
        if not self.b.time_synced:
            self.b.serial_print("E", module, "'%s' Сant loging - time not synchronized, return" % self.id)
            return
        # String::toFloat (atof): "nan"/"inf" дают nan/inf, остальной текст - 0
        low = value.strip().lower().lstrip("+-")
        y = f32(math.nan if low.startswith(("nan", "inf")) else to_float(value, 0.0))
        if math.isnan(y) or math.isinf(y):
            self.b.serial_print("E", module, "'%s' value is not a number, skipped" % self.id)
            return
        self.reg_event(value)
        point = ('{"x":%d,"y1":%s},' % (int(self.b.now()), "%.7g" % y)).encode()
        cur = (self.b.fs.read("/db/%s.txt" % self.id) or b"").decode(errors="replace")
        fresh = not cur or not self.b.fs.exists(cur)
        if not fresh:
            name = cur.rsplit("/", 1)[-1]
            t = self.file_local_time(name)
            if time.strftime("%d.%m.%Y", time.gmtime(t)) != self.b.today_str():
                fresh = True
            else:
                lines = (self.b.fs.read(cur) or b"").count(b"{")
                fresh = lines > self.points
        if fresh:
            path = "/lg/%s/%d.txt" % (self.id, int(self.b.now()) - START_DATETIME)
            self.b.fs.write(path, point)
            self.b.fs.write("/db/%s.txt" % self.id, path.encode())
            self.b.serial_print("i", module, "'%s' file created %s" % (self.id, path))
        else:
            self.b.fs.append(cur, point)
            self.b.serial_print("i", module, "'%s' loging in file %s" % (self.id, cur))

    def do_by_interval(self):
        it = self.b.find_item(self.logid)
        if not it:
            self.b.serial_print("E", "Loging", "'%s' loging object not exist, return" % self.id)
            return
        self._log_point(it.get_value())

    def set_value_str(self, s, gen=True):
        """Ручная точка /control|tlog/число: chartb уходит дважды (Loging.cpp:489-495)."""
        self.is_decimal = is_digit_dot_comma_str(s)
        if self.is_decimal:
            self.valD = to_float(s)
            self.valS = arduino_float(self.valD)
        else:
            self.valS = s
        self._log_point(arduino_float(self.valD), "LogingEvent")
        self.reg_event(self.valS)

    def clear_history(self):
        self.b.fs.remove("/lg/" + self.id)


def make_item(board, conf):
    st = scalar_str(conf.get("subtype", ""))
    if st in ("Ds18b20", "Dht1122t", "Dht1122h", "Pressure"):
        return SensorItem(board, conf)
    if st in ("ButtonOut", "VButton"):
        return IntItem(board, conf)
    if st == "Dimmer8266":
        return DimmerItem(board, conf)
    if st == "Loging":
        return LogingItem(board, conf)
    return Item(board, conf)


# ---------------------------------------------------------------------------
# WebSocket: одно соединение
# ---------------------------------------------------------------------------
class Job:
    __slots__ = ("kind", "header", "text", "path", "started")

    def __init__(self, kind, header="", text=b"", path=""):
        self.kind = kind        # text | file | shared | data | params
        self.header = header
        self.text = text
        self.path = path
        self.started = False


def ws_frame(opcode, payload, fin=True):
    b0 = (0x80 if fin else 0) | opcode
    n = len(payload)
    if n < 126:
        head = struct.pack("!BB", b0, n)
    elif n < 65536:
        head = struct.pack("!BBH", b0, 126, n)
    else:
        head = struct.pack("!BBQ", b0, 127, n)
    return head + payload


def unmask(data, key):
    n = len(data)
    if not n:
        return data
    k = (key * (n // 4 + 1))[:n]
    return (int.from_bytes(data, "big") ^ int.from_bytes(k, "big")).to_bytes(n, "big")


class WsConn:
    def __init__(self, board, num, reader, writer):
        self.b = board
        self.num = num
        self.reader = reader
        self.writer = writer
        self.ready = False       # рукопожатие закончено
        self.authed = False
        self.page = False        # присылал /page|
        self.alive = WS_ALIVE_CHECKS
        self.jobs = collections.deque()
        self.changed = collections.OrderedDict()  # id -> значение: изменения для занятого клиента
        self.wake = asyncio.Event()
        self.closed = False
        self.writer_task = None

    # --- очередь отправки ---
    def push(self, job):
        if self.closed:
            return
        if not self.jobs:
            job.started = True   # очередь пуста: прошивка отправила бы сразу (wsSendNow)
        elif job.kind == "shared":
            for j in self.jobs:  # такое же общее сообщение ещё ждёт отправки - второе не нужно
                if j.kind == "shared" and j.header == job.header and not j.started:
                    return
        self.jobs.append(job)
        self.wake.set()

    def mark_changed(self, item_id, value):
        if item_id not in self.changed:
            self.changed[item_id] = value
        else:
            self.changed[item_id] = value  # место в очереди прежнее
        self.wake.set()

    def _write_msg(self, kind, payload):
        if kind == "text":
            data = payload.encode() if isinstance(payload, str) else payload
            self.writer.write(ws_frame(0x1, data))
            LOG.add(dir="out", proto="ws", client=self.num, type="text", data=data.decode(errors="replace"))
            return
        # двоичное сообщение "header|NNNN|meta+данные", кадрами не больше 1024 байт
        frames = []
        n = len(payload)
        pos = 0
        first = True
        while True:
            part = payload[pos:pos + WS_FRAME]
            pos += len(part)
            last = pos >= n
            frames.append(ws_frame(0x2 if first else 0x0, part, fin=last))
            first = False
            if last:
                break
        self.writer.write(b"".join(frames))
        hdr = payload[:6].decode(errors="replace")
        try:
            off = int(payload[7:11])
        except ValueError:
            off = 12
        entry = dict(dir="out", proto="ws", client=self.num, type="bin", header=hdr, offset=off,
                     meta=payload[12:off].decode(errors="replace"), len=n, frames=len(frames))
        if n <= 2048:
            entry["data"] = payload[off:].decode(errors="replace")
        LOG.add(**entry)

    async def writer_loop(self):
        try:
            while not self.closed:
                if self.jobs:
                    job = self.jobs[0]
                    job.started = True
                    for kind, payload in self.b.render_job(self, job):
                        self._write_msg(kind, payload)
                    await self.writer.drain()
                    if self.jobs and self.jobs[0] is job:
                        self.jobs.popleft()
                elif self.changed:
                    item_id, value = self.changed.popitem(last=False)
                    it = self.b.find_item(item_id)
                    if it:
                        value = it.get_value()
                    self._write_msg("bin", b"status|0012|" + self.b.status_json(item_id, value))
                    await self.writer.drain()
                else:
                    self.wake.clear()
                    await self.wake.wait()
        except (ConnectionError, OSError, asyncio.CancelledError):
            pass
        finally:
            self.drop("writer")

    def write_direct_text(self, text):
        """Прямая запись мимо очереди (как standWebSocket.sendTXT перед dropClient)."""
        if self.closed:
            return
        try:
            self._write_msg("text", text)
        except (ConnectionError, OSError):
            pass

    def send_ping(self):
        if not self.closed:
            try:
                self.writer.write(ws_frame(0x9, b""))
            except (ConnectionError, OSError):
                self.drop("ping")

    def close_code(self, code):
        if self.closed:
            return
        try:
            self.writer.write(ws_frame(0x8, struct.pack("!H", code)))
        except (ConnectionError, OSError):
            pass
        LOG.add(dir="evt", proto="ws", client=self.num, event="close", code=code)
        self.drop("close %d" % code)

    def drop(self, why=""):
        if self.closed:
            return
        self.closed = True
        self.wake.set()
        try:
            self.writer.close()
        except (ConnectionError, OSError, RuntimeError):
            pass
        self.b.on_ws_disconnect(self, why)

    # --- чтение ---
    async def serve(self):
        try:
            if not await self.handshake():
                return
            self.writer_task = asyncio.ensure_future(self.writer_loop())
            self.b.on_ws_connected(self)
            in_fragment = False
            while not self.closed:
                head = await self.reader.readexactly(2)
                fin = head[0] & 0x80
                op = head[0] & 0x0F
                masked = head[1] & 0x80
                ln = head[1] & 0x7F
                if ln == 126:
                    ln = struct.unpack("!H", await self.reader.readexactly(2))[0]
                elif ln == 127:
                    ln = struct.unpack("!Q", await self.reader.readexactly(8))[0]
                if ln > WS_MAX_DATA:
                    LOG.add(dir="in", proto="ws", client=self.num, type="toobig", len=ln)
                    self.close_code(1009)
                    return
                key = await self.reader.readexactly(4) if masked else None
                if ln > 0 and self.b.modes.get("bigheap") and ln > 2048:
                    LOG.add(dir="in", proto="ws", client=self.num, type="nomemory", len=ln)
                    self.close_code(1011)
                    return
                payload = await self.reader.readexactly(ln) if ln else b""
                if key:
                    payload = unmask(payload, key)
                if op == 0x8:      # закрытие
                    code = struct.unpack("!H", payload[:2])[0] if len(payload) >= 2 else 1000
                    LOG.add(dir="in", proto="ws", client=self.num, type="close", code=code)
                    try:
                        self.writer.write(ws_frame(0x8, payload[:2]))
                    except (ConnectionError, OSError):
                        pass
                    self.drop("client close")
                    return
                if op == 0x9:      # ping от клиента -> pong
                    self.writer.write(ws_frame(0xA, payload))
                    continue
                if op == 0xA:      # pong
                    self.alive = WS_ALIVE_CHECKS
                    continue
                if op == 0x1 and fin and not in_fragment:
                    await self.b.on_ws_text(self, payload)
                    continue
                # двоичные и фрагментированные сообщения прошивка только записывает в журнал
                LOG.add(dir="in", proto="ws", client=self.num, type="ignored", opcode=op, fin=bool(fin), len=ln)
                if op in (0x1, 0x2) and not fin:
                    in_fragment = True
                elif op == 0x0 and fin:
                    in_fragment = False
        except (asyncio.IncompleteReadError, ConnectionError, OSError, asyncio.CancelledError):
            pass
        finally:
            self.drop("read end")

    async def handshake(self):
        try:
            raw = await asyncio.wait_for(self.reader.readuntil(b"\r\n\r\n"), 10)
        except (asyncio.TimeoutError, asyncio.IncompleteReadError, asyncio.LimitOverrunError, ConnectionError):
            self.drop("no handshake")
            return False
        lines = raw.decode("latin-1").split("\r\n")
        req = lines[0].split(" ")
        hdr = {}
        for ln in lines[1:]:
            if ":" in ln:
                k, v = ln.split(":", 1)
                hdr[k.strip().lower()] = v.strip()
        url = req[1] if len(req) > 1 else ""
        ok = (len(req) >= 3 and req[0] == "GET" and url != ""
              and "upgrade" in hdr.get("connection", "").lower()
              and hdr.get("upgrade", "").lower() == "websocket"
              and hdr.get("sec-websocket-key", "") != ""
              and hdr.get("sec-websocket-version", "") == "13")
        if not ok:
            body = b"This is a Websocket server only!"
            self.writer.write(b"HTTP/1.1 400 Bad Request\r\nServer: arduino-WebSocket-Server\r\n"
                              b"Content-Type: text/plain\r\nContent-Length: %d\r\nConnection: close\r\n"
                              b"Sec-WebSocket-Version: 13\r\n\r\n%s" % (len(body), body))
            LOG.add(dir="evt", proto="ws", client=self.num, event="bad handshake", url=url)
            self.drop("bad handshake")
            return False
        accept = base64.b64encode(hashlib.sha1(
            (hdr["sec-websocket-key"] + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()
        resp = ("HTTP/1.1 101 Switching Protocols\r\nServer: arduino-WebSocketsServer\r\nUpgrade: websocket\r\n"
                "Connection: Upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Accept: " + accept + "\r\n")
        if hdr.get("sec-websocket-protocol"):
            resp += "Sec-WebSocket-Protocol: arduino\r\n"
        resp += "\r\n"
        self.writer.write(resp.encode())
        self.writer.write(ws_frame(0x9, b""))  # библиотека сразу шлёт ping
        self.ready = True
        return True


# ---------------------------------------------------------------------------
# Плата
# ---------------------------------------------------------------------------
class Board:
    def __init__(self, args):
        self.args = args
        self.fast = args.fast
        self.fs = BoardFS(args.data, args.root)
        self.templates = args.templates
        self.modes = {}
        self.conns = [None] * WS_SLOTS
        self.tcp_count = 0
        self.tokens = []                 # [(token, ts)]
        self.items = []
        self.values = {}
        self.unsaved = {}
        self.values_saved_at = 0.0
        self.orders = collections.deque()
        self.reconfigure_asked = False
        self.reconfigure_client = -1
        self.upgrade_asked = False
        self.upgrade_path = ""
        self.reboot_until = 0.0
        self.booting = False
        self.gen = 0                     # поколение (меняется при перезагрузке), для отложенных действий
        self.time_offset = 0.0
        self.time_synced = not args.nosync
        self.settings_raw = "{}"
        self._settings_cache = (None, {})
        self.errors = collections.OrderedDict()
        self.ssid_list = collections.OrderedDict([("0", "home"), ("1", "dacha"), ("2", "TP-Link_5G"),
                                                  ("3", "Keenetic-7781")])
        self.last_scan = -100.0
        self.root = ""
        self.mqtt_server_seen = ""
        self.flash_writes = 0
        self.prev_today = ""
        self.boot_mono = time.monotonic()
        self.ip = args.ip
        self.devlist_ram = "[]"

    # --- время ---
    def now(self):
        return time.time() + self.time_offset

    def tz(self):
        return to_int(self.settings().get("timezone", 0))

    def local_tm(self):
        return time.gmtime(self.now() + self.tz() * 3600)

    def today_str(self):
        tm = self.local_tm()
        return "%02d.%02d.%d" % (tm.tm_mday, tm.tm_mon, tm.tm_year)

    def uptime_ms(self):
        return int((time.monotonic() - self.boot_mono) * 1000)

    # --- настройки ---
    def settings(self):
        if self._settings_cache[0] != self.settings_raw:
            self._settings_cache = (self.settings_raw, parse_json_object(self.settings_raw) or {})
        return self._settings_cache[1]

    def settings_write_field(self, key, value):
        """jsonWriteStr_: разобрать, поменять, собрать компактно (как ArduinoJson)."""
        d = parse_json_object(self.settings_raw)
        if d is None:
            d = {}
        d[key] = value
        self.settings_raw = jdump(d)

    def load_settings(self):
        """EspFileSystem.cpp loadSettings: файл -> RAM, затем id, ip, root."""
        data = self.fs.read("/settings.json")
        ok = False
        if data is not None and len(data) <= SETTINGS_MAX:
            text = data.decode("utf-8", errors="replace").replace("\r\n", "")
            if text.startswith("\ufeff"):
                text = text[1:]
            text = text.strip()
            if text.startswith("{"):
                self.settings_raw = text
                ok = True
        prefix = scalar_str(self.settings().get("mqttPrefix", "")) if "mqttPrefix" in self.settings() else ""
        self.settings_write_field("id", CHIP_ID)
        self.root = prefix + "/" + CHIP_ID
        self.settings_write_field("ip", self.ip)
        self.settings_write_field("root", self.root)
        return ok

    def web_creds(self):
        s = self.settings()
        u = scalar_str(s["weblogin"]) if "weblogin" in s else "admin"
        p = scalar_str(s["webpass"]) if "webpass" in s else "admin"
        if s.get("weblogin", 1) is None:
            u = ""
        if s.get("webpass", 1) is None:
            p = ""
        return u, p

    def auth_enabled(self):
        u, p = self.web_creds()
        return u != "" and p != ""

    def creds_match(self, user, pwd):
        u, p = self.web_creds()
        return u != "" and p != "" and user == u and pwd == p and not self.modes.get("authfail")

    def new_token(self):
        t = "".join("%08x" % random.getrandbits(32) for _ in range(4))
        if len(self.tokens) >= AUTH_TOKENS_MAX:
            self.tokens.sort(key=lambda x: x[1])
            self.tokens.pop(0)
        self.tokens.append((t, time.monotonic()))
        return t

    def token_valid(self, token):
        if len(token) < 16 or self.modes.get("authfail"):
            return False
        for i, (t, ts) in enumerate(self.tokens):
            if t == token:
                if time.monotonic() - ts < AUTH_TOKEN_TTL:
                    return True
                self.tokens.pop(i)
                return False
        return False

    # --- ошибки ---
    def errors_json(self):
        return jdump(self.errors)

    def update_periodic_errors(self):
        e = self.errors
        e["heap"] = pretty_bytes(random.randint(22000, 26000))
        e["heapmin"] = "%s (веб-сокет /config|, через %s после запуска)" % (pretty_bytes(14500), pretty_seconds(42))
        e["heapblk"] = pretty_bytes(random.randint(9000, 12000))
        e["loopm"] = "%d мс (подключение MQTT)" % random.randint(3, 40)
        e["loopx"] = "180 мс (сводка за минуту)"
        e["rssi"] = 4
        up = self.uptime_ms() // 1000
        e["upt"] = pretty_seconds(up)
        e["uptm"] = pretty_seconds(up if e.get("mqtt") == "e5" else 0)
        e["uptw"] = pretty_seconds(up)
        e["fl"] = self.flash_writes
        e["bver"] = str(FW_VERSION)
        e["bn"] = FW_NAME
        e["fchip"] = FLASH_CHIP
        e["fbuild"] = FLASH_BUILD
        e["wver"] = self.web_version()
        e["rst"] = "Software/System restart"
        used = self.fs.used()
        e["freeBytes"] = "%.2f%% (%s)" % (100.0 * (FS_TOTAL - used) / FS_TOTAL, pretty_bytes(FS_TOTAL - used))
        if self.time_synced:
            tm = self.local_tm()
            e["timenow"] = "%02d.%02d.%02d %02d:%02d" % (tm.tm_mday, tm.tm_mon, tm.tm_year % 100, tm.tm_hour,
                                                        tm.tm_min)

    def web_version(self):
        data = None
        p = self.fs.http_file("/index.html")
        if p:
            with open(p, "rb") as f:
                data = f.read(20000)
        if not data:
            return ""
        text = data.decode("utf-8", errors="replace")
        a, b = text.find("<title>"), text.find("</title>")
        if a < 0 or b < 0:
            return ""
        title = text[a + 7:b].strip()
        return title.split(" ")[-1] if title else ""

    # --- журнал платы (corelg) ---
    def serial_print(self, level, module, msg):
        line = "%s [%s] [%s] %s" % (pretty_seconds(self.uptime_ms() // 1000), level, module, msg)
        if self.args.verbose:
            print(line, flush=True)
        if to_int(self.settings().get("log", 0)) != 0 and self.ready_conns():
            for c in self.ready_conns():
                if not c.jobs:   # строка журнала занятому клиенту не ставится в очередь
                    c.push(Job("data", "corelg", line.encode()))

    def console(self, msg):
        print(time.strftime("%H:%M:%S ") + msg, flush=True)

    # --- элементы ---
    def find_item(self, item_id):
        for it in self.items:
            if it.id == item_id:
                return it
        return None

    def configure(self, path="/config.json"):
        """ESPConfiguration.cpp: элементы массива по одному, испорченный элемент пропускается."""
        data = self.fs.read(path)
        if data is None:
            return
        text = data.decode("utf-8", errors="replace")
        depth = 0
        start = -1
        in_str = False
        esc = False
        for i, ch in enumerate(text):
            if in_str:
                if esc:
                    esc = False
                elif ch == "\\":
                    esc = True
                elif ch == '"':
                    in_str = False
                continue
            if ch == '"':
                in_str = True
            elif ch == "{":
                if depth == 0:
                    start = i
                depth += 1
            elif ch == "}" and depth > 0:
                depth -= 1
                if depth == 0 and start >= 0:
                    self._configure_element(text[start:i + 1])
                    start = -1

    def _configure_element(self, text):
        conf = parse_json_object(text)
        if conf is None:
            self.serial_print("E", "Config", "json error, element skipped")
            return
        st = scalar_str(conf.get("subtype", ""))
        if st not in BUILT_SUBTYPES:
            self.serial_print("E", "Config", "module '%s' not found, element '%s' skipped"
                              % (st, scalar_str(conf.get("id", ""))))
            return
        it = make_item(self, conf)
        self.items.append(it)

    def load_values(self):
        data = self.fs.read("/values.json")
        d = parse_json_object(data or b"{}")
        self.values = d if d is not None else {}
        self.unsaved = {}

    def store_value(self, key, value):
        self.unsaved[key] = value

    def save_values_now(self):
        if not self.unsaved:
            return
        self.values.update(self.unsaved)
        self.unsaved = {}
        self.fs.write("/values.json", jdump(self.values).encode())
        self.flash_writes += 1

    def reconfigure(self):
        """WsServer.cpp reconfigureIfAsked: элементы заново из config.json, затем errors запросившему."""
        self.save_values_now()
        self.items = []
        self.load_settings()
        self.load_values()
        self.configure("/config.json")
        self.errors["safe"] = 0
        self.errors["scn"] = ""
        self.publish_status("onStart", "1.00")  # createItemFromNet("onStart","1",1)
        self.serial_print("i", "Config", "reconfigured, items: %d" % len(self.items))
        if self.reconfigure_client >= 0:
            self.send_string("errors", self.reconfigure_client)
        self.reconfigure_client = -1

    # --- MQTT (имитация) ---
    def mqtt_status(self, code, broadcast=True):
        self.errors["mqtt"] = code
        if broadcast:
            self.send_string("errors", -1)

    def mqtt_connect(self):
        server = scalar_str(self.settings().get("mqttServer", "")) if "mqttServer" in self.settings() else ""
        gen = self.gen
        if not server:
            self.mqtt_status("e11")
            self.serial_print("E", "MQTT", "mqtt server empty")
            return

        def done():
            if gen != self.gen:
                return
            if self.modes.get("mqttfail"):
                self.mqtt_status("e3")
                self.serial_print("E", "MQTT", "✖ connection error")
            else:
                self.mqtt_status("e5")
                self.serial_print("i", "MQTT", "✔ connected")
        asyncio.get_event_loop().call_later(2.0, done)

    # --- список устройств ---
    def this_device(self):
        s = self.settings()
        return {"wg": scalar_str(s.get("wg", "")), "ip": scalar_str(s.get("ip", "")),
                "id": scalar_str(s.get("id", "")), "name": scalar_str(s.get("name", "")),
                "status": False, "fv": FW_VERSION}

    def add_this_device(self):
        if to_int(self.settings().get("udps", 0)) != 0:
            neighbor = {"wg": scalar_str(self.settings().get("wg", "")), "ip": "127.0.0.2",
                        "id": "7654321-1234567", "name": "Гараж", "status": False, "fv": FW_VERSION}
            self.devlist_ram = jdump([self.this_device(), neighbor])
        elif not self.fs.exists("/devlist.json"):
            self.fs.write("/devlist.json", jdump([self.this_device()]).encode())

    # --- загрузка ---
    def boot(self):
        self.gen += 1
        self.boot_mono = time.monotonic()
        self.items = []
        self.orders.clear()
        self.reconfigure_asked = False
        self.upgrade_asked = False
        tm = time.localtime()
        self.errors = collections.OrderedDict()
        self.errors["bt"] = "%d.%d.%d %d:%d:%d" % (tm.tm_mday, tm.tm_mon, tm.tm_year, tm.tm_hour, tm.tm_min,
                                                   tm.tm_sec)
        self.errors["safe"] = 0
        self.errors["mqtt"] = "e13"
        self.errors["tme1"] = 0 if self.time_synced else 1
        self.errors["passer"] = 0
        self.errors["wse1"] = 0
        self.errors["jse1"] = 0
        self.errors["scn"] = ""
        self.load_settings()
        self.load_values()
        self.configure("/config.json")
        self.update_periodic_errors()
        self.add_this_device()
        self.mqtt_connect()
        self.prev_today = self.today_str() if self.time_synced else ""
        self.next_periodic = time.monotonic() + self.periodic_interval()
        self.next_keepalive = time.monotonic() + 3
        self.values_saved_at = time.monotonic()
        self.serial_print("i", "Main", "boot, items: %d" % len(self.items))

    def periodic_interval(self):
        return 5.0 if self.fast else 60.0

    def reboot(self, delay=1.0):
        """restartEsp: значения на флешку, через ~1 с все соединения закрыты, ~5 с плата не отвечает."""
        self.save_values_now()
        self.console("перезагрузка")
        gen = self.gen

        def go():
            if gen != self.gen:
                return
            self.reboot_until = time.monotonic() + 5.0
            self.gen += 1
            for c in self.ready_conns(all_tcp=True):
                c.drop("reboot")
            self.booting = True

            def up():
                self.booting = False
                self.boot()
                self.console("плата снова работает")
            asyncio.get_event_loop().call_later(5.0, up)
        asyncio.get_event_loop().call_later(delay, go)

    def refusing(self):
        return self.booting or time.monotonic() < self.reboot_until

    # --- соединения ---
    def ready_conns(self, all_tcp=False):
        return [c for c in self.conns if c is not None and not c.closed and (all_tcp or c.ready)]

    def on_ws_connected(self, conn):
        """WStype_CONNECTED: авторизация сброшена; больше 3 страниц - /full| и отказ."""
        conn.authed = False
        conn.alive = WS_ALIVE_CHECKS
        LOG.add(dir="evt", proto="ws", client=conn.num, event="connected")
        self.serial_print("i", "WS %d" % conn.num, "WS client connected")
        pages = sum(1 for c in self.ready_conns() if c is not conn)
        if self.modes.get("full"):
            pages = max(pages, WS_PAGES_MAX)
        if pages >= WS_PAGES_MAX:
            self.serial_print("E", "WS", "Too many clients, new one rejected")
            self.errors["wse1"] = 1
            conn.write_direct_text("/full|")
            conn.drop("full")

    def on_ws_disconnect(self, conn, why):
        if 0 <= conn.num < WS_SLOTS and self.conns[conn.num] is conn:
            self.conns[conn.num] = None
            self.tcp_count = sum(1 for c in self.conns if c is not None)
            LOG.add(dir="evt", proto="ws", client=conn.num, event="disconnected", why=why)
            if conn.writer_task:
                conn.writer_task.cancel()

    async def ws_accept(self, reader, writer):
        if self.refusing():
            writer.close()
            return
        num = -1
        for i in range(WS_SLOTS):
            if self.conns[i] is None:
                num = i
                break
        if num < 0:  # шестое TCP-соединение библиотека закрывает до рукопожатия
            LOG.add(dir="evt", proto="ws", client=-1, event="no free slot")
            writer.close()
            return
        conn = WsConn(self, num, reader, writer)
        self.conns[num] = conn
        await conn.serve()

    # --- отправка ---
    def shared_string(self, header):
        if header == "errors":
            return self.errors_json()
        if header == "settin":
            return self.settings_raw
        if header == "ssidli":
            return jdump(self.ssid_list)
        if header == "devlis":
            return self.devlist_ram
        return ""

    def send_string(self, header, client=-1):
        """sendStringToWs для общих строк (errors, settin, ssidli, devlis): копия в момент отправки."""
        targets = self.ready_conns() if client < 0 else [c for c in self.ready_conns() if c.num == client]
        for c in targets:
            c.push(Job("shared", header))

    def send_chars(self, header, data, client=-1):
        """sendCharsToWs / sendStringToWs с обычной строкой: данные копируются сразу."""
        if isinstance(data, str):
            data = data.encode()
        targets = self.ready_conns() if client < 0 else [c for c in self.ready_conns() if c.num == client]
        for c in targets:
            c.push(Job("data", header, data))

    def send_file(self, path, header, meta, client=-1):
        targets = self.ready_conns() if client < 0 else [c for c in self.ready_conns() if c.num == client]
        for c in targets:
            c.push(Job("file", header, meta.encode(), path))

    def send_text(self, conn, text):
        conn.push(Job("text", "", text.encode()))

    def status_json(self, item_id, value):
        return ('{"status":%s,"topic":%s}' % (json_escape(value), json_escape(self.root + "/" + item_id))).encode()

    def publish_status(self, item_id, value):
        """publishStatusWs: свободному клиенту - сразу, занятому - только последнее значение потом."""
        js = None
        for c in self.ready_conns():
            if not c.jobs and not c.changed:
                if js is None:
                    js = self.status_json(item_id, value)
                c.push(Job("data", "status", js))
            else:
                c.mark_changed(item_id, value)

    def render_job(self, conn, job):
        """Сообщения задания, собранные в момент отправки (как в WsSender.cpp)."""
        if job.kind == "text":
            return [("text", job.text)]
        hdr = job.header.encode()
        if job.kind == "file":
            content = self.fs.read_any(job.path)
            if not content and job.header != "scenar":
                return []  # нет файла или пустой: ничего (кроме scenar)
            meta = job.text
            return [("bin", hdr + b"|%04d|" % (12 + len(meta)) + meta + (content or b""))]
        if job.kind == "shared":
            return [("bin", hdr + b"|0012|" + self.shared_string(job.header).encode())]
        if job.kind == "data":
            return [("bin", hdr + b"|0012|" + job.text)]
        if job.kind == "params":
            return [("bin", m) for m in self.render_params(conn)]
        return []

    def render_params(self, conn):
        """Значения всех локальных элементов (кроме графиков) сообщениями до 1000 байт."""
        conn.changed.clear()
        msgs = []
        buf = None
        for it in list(self.items):
            if not it.local or it.subtype == "Loging":
                continue
            part = (json_escape(it.id) + ":" + json_escape(it.get_value())).encode()
            need = len(part) - 5 + 6   # длины без кавычек и двоеточия + 6
            cur = 12 + (len(buf) if buf is not None else 0)
            if cur + need + 1 > WS_PARAMS_SIZE:
                if buf is not None:
                    msgs.append(b"params|0012|" + buf + b"}")
                    buf = None
                if 12 + need + 1 > WS_PARAMS_SIZE:
                    msgs.append(b"params|0012|{" + part + b"}")  # очень длинное значение - отдельно
                    continue
            buf = (buf + b"," if buf is not None else b"{") + part
        if buf is not None:
            msgs.append(b"params|0012|" + buf + b"}")
        return msgs

    def send_device_list(self, num):
        if to_int(self.settings().get("udps", 0)) != 0:
            self.send_string("devlis", num)
        else:
            self.send_file("/devlist.json", "devlis", "", num)

    def write_ws_file(self, name, body):
        """writeFileUint8tByFrames: пустое сообщение записывается как один пробел."""
        ok = self.fs.write("/" + name, body if body else b" ")
        self.flash_writes += 1
        return ok

    def reply_saved(self, num, what, ok):
        self.send_chars("issave", '{"what":"%s","ok":%d}' % (what, 1 if ok else 0), num)

    # --- входящие сообщения WebSocket (WsServer.cpp webSocketEvent, WStype_TEXT) ---
    async def on_ws_text(self, conn, payload):
        conn.alive = WS_ALIVE_CHECKS
        text_preview = payload[:4096].decode("utf-8", errors="replace")
        LOG.add(dir="in", proto="ws", client=conn.num, type="text", data=text_preview, len=len(payload))
        if self.modes.get("slow"):
            await asyncio.sleep(random.uniform(1.0, 2.0))
            if conn.closed:
                return
        self.handle_command(conn, payload)

    def handle_command(self, conn, payload):
        num = conn.num
        header = ""
        hlen = 0
        found = False
        for i in range(min(16, len(payload))):
            hlen += 1
            ch = chr(payload[i])
            header += ch
            if ch == "|":
                found = True
                break
        if not found:
            self.serial_print("E", "WS %d" % num, "Package without header")
        body = payload[hlen:]
        sbody = body.decode("utf-8", errors="replace")

        open_cmd = header in ("/pi|", "/tst|", "/|", "/params|", "/charts|", "/control|", "/devlist|", "/auth|",
                              "/page|")
        if not open_cmd and self.auth_enabled() and not conn.authed:
            self.send_text(conn, "/authreq|")
            self.serial_print("E", "WS %d" % num, "Access denied: " + header)
            return

        if header == "/auth|":
            ok = False
            if ":" in sbody:
                u, p = sbody.split(":", 1)
                ok = self.creds_match(u, p)
            else:
                ok = self.token_valid(sbody)
            if ok:
                conn.authed = True
                self.send_text(conn, "/authok|")
                self.serial_print("i", "WS %d" % num, "WebSocket client authenticated")
            else:
                self.send_text(conn, "/authfail|")
                self.serial_print("E", "WS %d" % num, "WebSocket authentication failed")

        if header == "/page|":
            # новое правило: активна одна вкладка; прежние вкладки, приславшие /page|, отключаются
            for other in self.ready_conns():
                if other is not conn and other.page:
                    other.write_direct_text("/away|")
                    other.drop("away")
            conn.page = True
            self.send_text(conn, "/pageok|")

        if header == "/pi|":
            self.send_text(conn, "/po|")

        if header == "/|":
            self.send_file("/layout.json", "layout", "", num)

        if header == "/params|":
            conn.push(Job("params", "params"))
            self.send_text(conn, "/parend|")

        if header == "/charts|":
            for it in list(self.items):
                if it.subtype == "Loging":
                    it.publish_value(num)

        if header == "/config|":
            self.send_file("/items.json", "itemsj", "", num)
            self.send_file("/widgets.json", "widget", "", num)
            self.send_file("/config.json", "config", "", num)
            self.send_file("/scenario.txt", "scenar", "", num)
            self.send_string("errors", num)
            self.send_string("settin", num)

        if header == "/gifnoc|":
            self.reply_saved(num, "config", self.write_ws_file("config.json", body))
        if header == "/tuoyal|":
            self.reply_saved(num, "layout", self.write_ws_file("layout.json", body))
        if header == "/oiranecs|":
            self.reply_saved(num, "scenario", self.write_ws_file("scenario.txt", body))
        if header in ("/oiranecs|", "/apply|"):
            self.reconfigure_asked = True
            self.reconfigure_client = num

        if header == "/connection|":
            self.send_file("/widgets.json", "widget", "", num)
            self.send_file("/config.json", "config", "", num)
            self.send_file("/scenario.txt", "scenar", "", num)
            self.send_string("settin", num)
            self.send_string("ssidli", num)
            self.send_string("errors", num)

        if header == "/sgnittes|":
            if not (2 <= len(body) < SETTINGS_MAX) or parse_json_object(body) is None:
                self.serial_print("E", "WS", "wrong settings, not saved")
                self.reply_saved(num, "settings", False)
                return
            self.settings_raw = sbody
            ok = self.fs.write("/settings.json", body)
            self.flash_writes += 1
            self.reply_saved(num, "settings", ok)
            self.send_string("errors", num)
            self.add_this_device()
            self.serial_print("i", "WIFI", "settings changed")

        if header == "/mqtt|":
            self.send_string("settin", num)
            self.mqtt_status("e13")
            s = self.settings()
            self.root = (scalar_str(s.get("mqttPrefix", "")) if "mqttPrefix" in s else "") + "/" + CHIP_ID
            self.mqtt_connect()
            self.send_string("errors", num)
            self.send_string("ssidli", num)

        if header == "/scan|":
            self.send_string("ssidli", num)
            self.request_scan()

        if header == "/list|":
            self.send_string("settin", num)

        if header == "/devlist|":
            self.send_device_list(num)

        if header == "/tsil|":
            self.write_ws_file("devlist.json", body)

        if header == "/system|":
            self.send_string("errors", num)
            self.send_string("settin", num)

        if header == "/localt|":
            ts = payload[8:].decode("utf-8", errors="replace").split(".")[0]
            t = to_int(ts)
            self.time_offset = t - time.time()
            was = self.time_synced
            self.time_synced = True
            self.errors["tme1"] = 0
            if not was:
                self.prev_today = self.today_str()
            self.serial_print("i", "Time", "Время установлено из браузера: %d" % t)

        if header == "/dev|":
            self.send_string("errors", num)
            self.send_string("settin", num)
            self.send_file("/config.json", "config", "", num)
            self.send_file("/items.json", "itemsj", "", num)

        if header == "/profile|":
            self.send_file("/ota.json", "otaupd", "", num)
            if self.fs.exists("/myProfile.json"):
                self.send_file("/myProfile.json", "prfile", "", num)
            elif self.fs.exists("/flashProfile.json"):
                self.send_file("/flashProfile.json", "prfile", "", num)

        if header == "/rorre|":
            d = parse_json_object(body)
            if d is not None:
                for k, v in d.items():
                    self.errors[k] = v

        if header == "/reboot|":
            self.reboot()

        if header == "/clean|":
            self.serial_print("i", "Files", "cleanLogs")
            self.fs.remove("/db")
            for it in list(self.items):
                it.clear_history()

        if header == "/update|":
            self.upgrade_path = sbody
            self.upgrade_asked = True

        if header == "/control|":
            slash = sbody.find("/")
            if slash > 0:
                self.generate_order(sbody[:slash], sbody[slash + 1:])
            self.serial_print("i", "=>WS", "Msg from svelte web, WS No: %d, msg: %s" % (num, sbody))

        if header == "/tst|":
            self.send_text(conn, "/tstr|")

        if header == "/order|":
            d = parse_json_object(body) or {}
            self.serial_print("i", "=>WS", "Msg from module, id: " + scalar_str(d.get("id", "")))

    # --- команды элементам ---
    def generate_order(self, item_id, value):
        if item_id == "":
            return
        if value in ("null", "undefined", "NaN"):
            self.serial_print("E", "ORDER", "empty value ignored: " + item_id)
            it = self.find_item(item_id)
            if it:
                self.publish_status(item_id, it.get_value())
            return
        if len(self.orders) >= ORDER_FIFO_SIZE:
            self.execute_order(item_id, value)
        else:
            self.orders.append((item_id, value))

    def execute_order(self, item_id, value):
        it = self.find_item(item_id)
        if it:
            self.serial_print("i", "ORDER", "order found %s %s" % (item_id, value))
            it.forget_sent()
            it.set_value_str(value)

    def request_scan(self):
        now = time.monotonic()
        if now - self.last_scan < 10:
            return
        self.last_scan = now
        gen = self.gen

        def done():
            if gen != self.gen:
                return
            names = ["home", "dacha", "TP-Link_5G", "Keenetic-7781", "MGTS_GPON_12", "DIRECT-roku"]
            random.shuffle(names)
            names = names[:random.randint(3, len(names))]
            self.ssid_list = collections.OrderedDict((str(i), n) for i, n in enumerate(names))
            self.send_string("ssidli", -1)
            self.serial_print("i", "WIFI", "scan done, %d networks" % len(names))
        asyncio.get_event_loop().call_later(3.0, done)

    def do_upgrade(self):
        """OTA с сервера: в интернет фальшивая плата не ходит, результат - ошибка в /ota.json."""
        path = self.upgrade_path
        s = self.settings()
        if not path and not scalar_str(s.get("serverip", "")) and not scalar_str(s.get("serverlocal", "")):
            self.fs.write("/ota.json", b'{"fs":2,"build":2}')
        else:
            self.fs.write("/ota.json", b'{"fs":1,"build":1}')
        self.serial_print("E", "Update", "server not reachable (fake board has no internet)")

    # --- главный цикл (loop()) ---
    async def main_loop(self):
        while True:
            await asyncio.sleep(0.02)
            if self.booting:
                continue
            try:
                self.loop_once()
            except Exception as e:  # плата не должна падать из-за ошибки в имитации
                import traceback
                traceback.print_exc()
                self.console("ошибка в цикле: %r" % e)

    def loop_once(self):
        now = time.monotonic()
        if self.orders:
            self.execute_order(*self.orders.popleft())
        if self.upgrade_asked:
            self.upgrade_asked = False
            self.do_upgrade()
        elif self.reconfigure_asked:
            self.reconfigure_asked = False
            self.reconfigure()
        for it in list(self.items):
            it.loop(now)
        if now - self.values_saved_at >= 10:
            self.values_saved_at = now
            self.save_values_now()
        if self.time_synced:
            today = self.today_str()
            if self.prev_today and today != self.prev_today:
                self.serial_print("i", "NTP", "Change day core event")
                for it in list(self.items):
                    if isinstance(it, DateItem):
                        it.set_today()
            self.prev_today = today
        if now >= self.next_keepalive:
            self.next_keepalive = now + 3
            for c in self.ready_conns():
                if c.alive <= 0:
                    LOG.add(dir="evt", proto="ws", client=c.num, event="keepalive timeout")
                    c.drop("keepalive")
                else:
                    c.alive -= 1
                    c.send_ping()
        if now >= self.next_periodic:
            self.next_periodic = now + self.periodic_interval()
            self.update_periodic_errors()
            self.serial_print("i", "HEAP", self.errors.get("heap", ""))
            self.send_string("ssidli", -1)
            self.send_string("errors", -1)
            if to_int(self.settings().get("udps", 0)) != 0:
                self.send_string("devlis", -1)

    def state(self):
        return {"settings": self.settings(), "settings_raw": self.settings_raw, "errors": self.errors,
                "items": {it.id: it.get_value() for it in self.items if it.local},
                "root": self.root, "time_synced": self.time_synced, "today": self.today_str(),
                "modes": self.modes,
                "clients": [{"num": c.num, "ready": c.ready, "authed": c.authed, "page": c.page,
                             "queue": len(c.jobs)} for c in self.ready_conns(all_tcp=True)]}


# ---------------------------------------------------------------------------
# HTTP (ESP8266WebServer + StandWebServer.cpp)
# ---------------------------------------------------------------------------
REASONS = {200: "OK", 304: "Not Modified", 400: "Bad Request", 401: "Unauthorized", 404: "Not Found",
           409: "Conflict", 500: "Internal Server Error", 505: "HTTP Version not supported"}


class Resp:
    def __init__(self, status=200, body=b"", ctype="text/plain", headers=None, chunks=None, close_only=False):
        self.status = status
        self.body = body.encode() if isinstance(body, str) else body
        self.ctype = ctype
        self.headers = headers or []
        self.chunks = chunks
        self.close_only = close_only

    def encode(self):
        lines = ["HTTP/1.1 %d %s" % (self.status, REASONS.get(self.status, "OK"))]
        if self.ctype:
            lines.append("Content-Type: " + self.ctype)
        for k, v in self.headers:
            lines.append("%s: %s" % (k, v))
        if self.chunks is not None:
            lines.append("Transfer-Encoding: chunked")
        else:
            lines.append("Content-Length: %d" % len(self.body))
        lines.append("Connection: close")
        head = ("\r\n".join(lines) + "\r\n\r\n").encode()
        if self.chunks is not None:
            out = [head]
            for c in self.chunks:
                c = c.encode() if isinstance(c, str) else c
                if c:
                    out.append(b"%x\r\n%s\r\n" % (len(c), c))
            out.append(b"0\r\n\r\n")
            return b"".join(out)
        return head + self.body


class Request:
    def __init__(self, method, raw_url, headers, body):
        self.method = method
        self.raw_url = raw_url
        self.headers = headers
        self.body = body
        parsed = urllib.parse.urlsplit(raw_url)
        self.uri = parsed.path
        self.args = urllib.parse.parse_qsl(parsed.query, keep_blank_values=True)
        self.files = []   # (filename, bytes)
        ctype = headers.get("content-type", "")
        if method in ("POST", "PUT", "PATCH", "DELETE") and body:
            if ctype.startswith("multipart/form-data"):
                m = re.search(r'boundary="?([^";]+)"?', ctype)
                if m:
                    self._parse_multipart(m.group(1).encode())
            elif ctype.startswith("application/x-www-form-urlencoded"):
                self.args += urllib.parse.parse_qsl(body.decode("utf-8", errors="replace"), keep_blank_values=True)
            else:
                self.args.append(("plain", body.decode("utf-8", errors="replace")))

    def _parse_multipart(self, boundary):
        for part in self.body.split(b"--" + boundary)[1:]:
            if part.startswith(b"--"):
                break
            if part.startswith(b"\r\n"):
                part = part[2:]
            if part.endswith(b"\r\n"):
                part = part[:-2]
            head, _, data = part.partition(b"\r\n\r\n")
            hd = head.decode("utf-8", errors="replace")
            name = re.search(r'name="([^"]*)"', hd)
            fname = re.search(r'filename="([^"]*)"', hd)
            if fname is not None:
                self.files.append((fname.group(1), data))
            elif name:
                self.args.append((name.group(1), data.decode("utf-8", errors="replace")))

    def arg(self, name):
        for k, v in self.args:
            if k == name:
                return v
        return ""

    def has_arg(self, name):
        return any(k == name for k, _ in self.args)


class HttpServer:
    def __init__(self, board):
        self.b = board
        self.lock = asyncio.Lock()   # плата обслуживает одно соединение за раз
        self.tag_cache = {}

    async def accept(self, reader, writer):
        try:
            if self.b.refusing():
                return
            try:
                raw = await asyncio.wait_for(reader.readuntil(b"\r\n\r\n"), 15)
            except (asyncio.TimeoutError, asyncio.IncompleteReadError, asyncio.LimitOverrunError):
                return
            lines = raw.decode("latin-1").split("\r\n")
            parts = lines[0].split(" ")
            if len(parts) < 2:
                return
            method, url = parts[0], parts[1]
            headers = {}
            for ln in lines[1:]:
                if ":" in ln:
                    k, v = ln.split(":", 1)
                    headers[k.strip().lower()] = v.strip()
            n = to_int(headers.get("content-length", "0"))
            body = await reader.readexactly(n) if n > 0 else b""
            req = Request(method, url, headers, body)
            if req.uri.startswith("/__fake/"):
                resp = self.fake_hook(req)
            else:
                async with self.lock:
                    if self.b.modes.get("slow"):
                        await asyncio.sleep(random.uniform(1.0, 2.0))
                    resp = self.route(req)
                    LOG.add(dir="in", proto="http", method=method, path=url, status=resp.status,
                            len=len(body), files=[f for f, _ in req.files])
            if resp.close_only:
                return
            writer.write(resp.encode())
            await writer.drain()
        except (ConnectionError, OSError, asyncio.IncompleteReadError):
            pass
        finally:
            try:
                writer.close()
            except (ConnectionError, OSError, RuntimeError):
                pass

    # --- авторизация ---
    def basic_ok(self, req):
        h = req.headers.get("authorization", "")
        if not h.startswith("Basic "):
            return False
        u, p = self.b.web_creds()
        return h[6:] == base64.b64encode((u + ":" + p).encode()).decode() and not self.b.modes.get("authfail")

    def need_auth(self, req):
        """requireAuth(): None если можно, иначе ответ 401."""
        if not self.b.auth_enabled() or self.basic_ok(req):
            return None
        return Resp(401, "Unauthorized", "text/plain", [("WWW-Authenticate", 'Basic realm="IoT Manager Login"')])

    # --- маршруты ---
    def route(self, req):
        b = self.b
        if "/.." in req.raw_url:
            return Resp(close_only=True)   # хук ESP8266: соединение просто закрывается
        u, m = req.uri, req.method
        if m == "GET" and (u == "/build" or u.startswith("/build/")):
            r = self.serve_static(req, u, with_etag=False)
            if r:
                return r
        if m == "GET" and u == "/favicon.ico":
            r = self.serve_static(req, u, with_etag=True)
            if r:
                return r
        if u == "/set" and m == "GET":
            return self.need_auth(req) or self.h_set(req)
        if u == "/status" and m == "GET":
            return self.need_auth(req) or self.h_status()
        if u == "/list" and m == "GET":
            return self.need_auth(req) or self.h_list(req)
        if u == "/edit":
            if m == "GET":
                return self.need_auth(req) or (self.file_read(req, "/edit.htm") or Resp(404, "FileNotFound"))
            if m == "PUT":
                return self.need_auth(req) or self.h_create(req)
            if m == "DELETE":
                return self.need_auth(req) or self.h_delete(req)
            if m == "POST":
                return self.need_auth(req) or self.h_upload(req)
        if u == "/localota" and m == "GET":
            return self.need_auth(req) or Resp(200, "<form action='/localota_handler' method='GET'><label for="
                                                    "'server'>Server Address:</label><input type='text' name="
                                                    "'server' value='http://192.168.1.2:5500'><input type='submit'"
                                                    " value='Update'></form>", "text/html")
        if u == "/localota_handler" and m == "GET":
            r = self.need_auth(req)
            if r:
                return r
            b.upgrade_path = req.arg("server")
            b.upgrade_asked = True
            return Resp(500, "Обновление не удалось: сервер недоступен", "text/html; charset=utf-8")
        if u == "/update":
            if m == "GET":
                return self.need_auth(req) or self.h_update_page(req)
            if m == "POST":
                return self.need_auth(req) or self.h_update_post(req)
            if m == "OPTIONS":
                return Resp(200, b"", "text/html", [("Access-Control-Allow-Origin", "*")])
        if u == "/login" and m == "GET":
            return self.need_auth(req) or Resp(200, '{"token":"%s"}' % b.new_token(), "application/json",
                                               [("Cache-Control", "no-store")])
        if u == "/ui" and m == "GET":
            return self.h_ui()
        # onNotFound: файлы
        open_ = u in ("/", "/index.html") or self.is_dash(u)
        if not open_:
            r = self.need_auth(req)
            if r:
                return r
        return self.not_found(req)

    @staticmethod
    def is_dash(u):
        return u.startswith("/dash") and u.find("/", 1) < 0 and "%" not in u

    def serve_static(self, req, u, with_etag):
        path = u
        p = self.b.fs.http_file(path)
        gz = False
        if not p:
            p = self.b.fs.http_file(path + ".gz")
            gz = bool(p)
        if not p:
            return None
        with open(p, "rb") as f:
            data = f.read()
        ctype = mime_type(path)
        headers = [("Cache-Control", "max-age=31536000")]
        if gz:
            headers.append(("Content-Encoding", "gzip"))
        if with_etag:
            tag = '"%s"' % hashlib.md5(data).hexdigest()
            headers.append(("ETag", tag))
            if req.headers.get("if-none-match") == tag:
                return Resp(304, b"", "text/html", headers)
        return Resp(200, data, ctype, headers)

    def file_read(self, req, path):
        """handleFileRead: /x/ -> /x/index.html, .gz запасной, ETag для /index.html и /dash*."""
        if path.endswith("/"):
            path += "index.html"
        is_open = path == "/index.html" or self.is_dash(path)
        ctype = "application/octet-stream" if req.has_arg("download") else mime_type(path)
        p = self.b.fs.http_file(path)
        served = path
        if not p:
            served = path + ".gz"
            p = self.b.fs.http_file(served)
        if not p:
            return None
        with open(p, "rb") as f:
            data = f.read()
        headers = []
        if served.endswith(".gz") and ctype not in ("application/x-gzip", "application/octet-stream"):
            headers.append(("Content-Encoding", "gzip"))
        if is_open and 0 < len(data) <= FILE_TAG_MAX_SIZE:
            key = (served, len(data))
            tag = self.tag_cache.get(key)
            if tag is None:
                tag = '"%08x-%x"' % (fnv1a(data), len(data))
                if len(self.tag_cache) >= 3:
                    self.tag_cache.pop(next(iter(self.tag_cache)))
                self.tag_cache[key] = tag
            etag_headers = [("Cache-Control", "no-cache"), ("ETag", tag)]
            if req.headers.get("if-none-match") == tag:
                return Resp(304, b"", "text/html", etag_headers)
            headers = etag_headers + headers
        return Resp(200, data, ctype, headers)

    def not_found(self, req):
        uri = urllib.parse.unquote(req.uri)
        r = self.file_read(req, uri)
        if r:
            return r
        msg = "Error: File not found\n\nURI: %s\nMethod: %s\nArguments: %d\n" % (
            uri, "GET" if req.method == "GET" else "POST", len(req.args))
        for k, v in req.args:
            msg += " NAME:%s\n VALUE:%s\n" % (k, v)
        msg += "path=%s\n" % req.arg("path")
        return Resp(404, msg)

    def h_ui(self):
        raw = self.b.settings_raw
        hide = False
        k = raw.find('"hidemenu"')
        if k >= 0:
            c = raw.find(":", k)
            if c >= 0:
                v = raw[c + 1:c + 9].strip()
                hide = v.startswith("1") or v.startswith("true")
        ans = '{"hide":%d,"apply":1' % (1 if hide else 0)
        if self.b.errors.get("safe") == 1:
            ans += ',"safe":1'
        return Resp(200, ans + "}", "application/json", [("Cache-Control", "no-store")])

    def h_status(self):
        js = '{"type":"LittleFS_8266", "isOk":"true", "totalBytes":"%d", "usedBytes":"%d","unsupportedFiles":""}' % (
            FS_TOTAL, self.b.fs.used())
        return Resp(200, js, "application/json")

    def h_list(self, req):
        if not req.has_arg("dir"):
            return Resp(400, "DIR ARG MISSING\r\n")
        path = req.arg("dir")
        if path != "/" and not self.b.fs.exists(path):
            return Resp(400, "BAD PATH\r\n")
        chunks = []
        out = ""
        for name, isdir, size in self.b.fs.listdir(path):
            if out:
                chunks.append(out)
                out = ","
            else:
                out = "["
            if isdir:
                out += '{"type":"dir'
            else:
                out += '{"type":"file","size":"%d' % size
            out += '","name":"%s"}' % name
        out += "]"
        chunks.append(out)
        return Resp(200, b"", "text/json", chunks=chunks)

    def h_create(self, req):
        fs = self.b.fs
        path = req.arg("path")
        if path == "":
            return Resp(400, "PATH ARG MISSING\r\n")
        if path == "/":
            return Resp(400, "BAD PATH\r\n")
        if fs.exists(path):
            return Resp(400, "PATH FILE EXISTS\r\n")
        src = req.arg("src")
        self.tag_cache.clear()
        if src == "":
            if path.endswith("/"):
                path = path[:-1]
                p = fs.real(path)
                try:
                    os.makedirs(p)
                except (OSError, TypeError):
                    return Resp(500, "MKDIR FAILED\r\n")
            else:
                p = fs.real(path)
                try:
                    os.makedirs(os.path.dirname(p), exist_ok=True)
                    open(p, "wb").close()
                except (OSError, TypeError):
                    return Resp(500, "CREATE FAILED\r\n")
            if "/" in path:
                path = path[:path.rfind("/")]
            return Resp(200, path)
        if src == "/":
            return Resp(400, "BAD SRC\r\n")
        if not fs.exists(src):
            return Resp(400, "SRC FILE NOT FOUND\r\n")
        path = path.rstrip("/") if path.endswith("/") else path
        src = src[:-1] if src.endswith("/") else src
        try:
            ps, pd = fs.real(src), fs.real(path)
            os.makedirs(os.path.dirname(pd), exist_ok=True)
            os.replace(ps, pd)
            fs.remove_empty_parents(ps)
        except (OSError, TypeError):
            return Resp(500, "RENAME FAILED\r\n")
        return Resp(200, self.last_existing_parent(src))

    def last_existing_parent(self, path):
        while path and not self.b.fs.exists(path):
            path = path[:path.rfind("/")] if path.rfind("/") > 0 else ""
        return path

    def h_delete(self, req):
        self.tag_cache.clear()
        path = req.args[0][1] if req.args else ""
        if path == "" or path == "/":
            return Resp(400, "BAD PATH\r\n")
        if not self.b.fs.exists(path):
            return Resp(404, "FileNotFound")
        self.b.fs.remove(path)
        return Resp(200, self.last_existing_parent(path))

    def h_upload(self, req):
        """handleFileUpload: путь = имя файла в multipart, запись через ~tmp, защита важных файлов."""
        b = self.b
        error = ""
        content_length = len(req.body)
        for fname, data in req.files:
            error = ""
            path = BoardFS.norm(fname)
            room = (FS_TOTAL > b.fs.used() + content_length + 16384) and not b.modes.get("nospace")
            if not room and self.precious(path):
                error = "NO SPACE: мало места на плате, файл не заменён. Удалите ненужные файлы (картинки, старые графики)"
                continue
            p = b.fs.real(path)
            if not p or os.path.isdir(p):
                error = "CREATE FAILED"
                continue
            self.tag_cache.clear()
            if path == "/settings.json":
                text = data
                valid = 2 <= len(text) < SETTINGS_MAX
                if valid:
                    if text.startswith(b"\xef\xbb\xbf"):
                        text = text[3:]
                    valid = parse_json_object(text) is not None
                if not valid:
                    error = "BAD SETTINGS: файл не является объектом json или больше 4 КБ, плата его не прочитает. Не заменён"
                    continue
            if not b.fs.write(path, data):
                error = "WRITE FAILED"
                continue
            b.flash_writes += 1
            if path == "/settings.json":
                b.load_settings()
                b.serial_print("i", "FS", "settings reloaded")
        if error:
            return Resp(500, error + "\r\n")
        return Resp(200, b"")

    @staticmethod
    def precious(path):
        return path in ("/settings.json", "/config.json", "/scenario.txt", "/layout.json", "/values.json") or (
            path.startswith("/dash") and path.endswith(".json"))

    def h_update_page(self, req):
        if not req.has_arg("info"):
            return Resp(200, UPDATE_PAGE, "text/html; charset=utf-8")
        b = self.b
        js = ('{"board":"%s","id":"%s","ver":%d,"build":"%s","md5":"%s","safe":%d,"up":%d,"heap":%d,"fchip":%d,"fbuild":%d,"net":%s}' % (
            FW_NAME, CHIP_ID, FW_VERSION, b.errors.get("bt", ""), hashlib.md5(b"fakeboard").hexdigest(),
            1 if b.errors.get("safe") == 1 else 0, b.uptime_ms() // 1000, random.randint(22000, 26000), FLASH_CHIP, FLASH_BUILD,
            "false" if b.modes.get("nonet") else "true"))
        return Resp(200, js, "application/json", [("Cache-Control", "no-store")])

    def h_update_post(self, req):
        cors = [("Access-Control-Allow-Origin", "*")]
        if not req.files:
            return Resp(500, "Файл не получен", "text/plain; charset=utf-8", cors)
        data = req.files[0][1]
        err = ""
        if not data:
            err = "Файл пустой"
        elif len(data) < 32:
            err = "Файл слишком маленький"
        elif data[0] not in (0xE9, 0x1F) and b"littlefs" not in data[:64]:
            err = "Это не прошивка и не образ файловой системы"
        if err:
            return Resp(500, err, "text/plain; charset=utf-8", cors)
        self.b.reboot(delay=0.5)
        return Resp(200, "Файл записан, устройство перезагружается", "text/plain; charset=utf-8", cors)

    def h_set(self, req):
        b = self.b
        ssid, pwd = req.has_arg("routerssid"), req.has_arg("routerpass")
        if (ssid or pwd) and b.modes.get("nonet"):
            if ssid:
                b.settings_write_field("routerssid", req.arg("routerssid"))
            if pwd:
                b.settings_write_field("routerpass", req.arg("routerpass"))
            b.fs.write("/settings.json", b.settings_raw.encode())
            return Resp(200, "ok")
        return Resp(409, "Плата подключена к роутеру, сеть меняется на странице «Подключение»",
                    "text/plain; charset=utf-8")

    # --- крючки для тестов ---
    def fake_hook(self, req):
        b = self.b
        u = req.uri
        if u == "/__fake/log":
            return Resp(200, json.dumps(LOG.take(req.has_arg("clear") and req.arg("clear") != "0"),
                                        ensure_ascii=False), "application/json; charset=utf-8")
        if u == "/__fake/mode":
            for k, v in req.args:
                if k == "drop":
                    for c in b.ready_conns(all_tcp=True):
                        c.drop("fake drop")
                    continue
                on = v not in ("0", "", "false", "off")
                if on:
                    b.modes[k] = True
                else:
                    b.modes.pop(k, None)
            return Resp(200, json.dumps(b.modes), "application/json")
        if u == "/__fake/state":
            return Resp(200, json.dumps(b.state(), ensure_ascii=False), "application/json; charset=utf-8")
        return Resp(404, "unknown fake hook")


UPDATE_PAGE = """<!DOCTYPE html>
<html lang="ru"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Обновление прошивки</title></head>
<body><h1>Обновление прошивки</h1><p>Фальшивая плата: страница-заглушка встроенной страницы обновления.</p>
<p><input type="file" id="f" accept=".bin"></p><p><button id="b">Обновить</button></p><p id="s"></p>
<script>
document.getElementById('b').onclick=function(){var f=document.getElementById('f').files[0],x=new XMLHttpRequest(),d=new FormData();
if(!f)return;d.append('file',f);x.onload=function(){document.getElementById('s').textContent=x.responseText};
x.open('POST','/update');x.send(d)};
</script></body></html>"""


# ---------------------------------------------------------------------------
# Запуск
# ---------------------------------------------------------------------------
def parse_args(argv=None):
    ap = argparse.ArgumentParser(description="Фальшивая плата IoTManager для проверки веб-интерфейса")
    ap.add_argument("--http", type=int, default=8080, help="порт HTTP (на плате 80)")
    ap.add_argument("--ws", type=int, default=8081, help="порт WebSocket (на плате 81)")
    ap.add_argument("--root", default=None, help="папка с веб-файлами (index.html, build/...)")
    ap.add_argument("--data", default=os.path.join(HERE, "fs"), help="папка файлов платы")
    g = ap.add_mutually_exclusive_group()
    g.add_argument("--auth", default=None, help="логин:пароль веб-интерфейса (weblogin/webpass)")
    g.add_argument("--noauth", action="store_true", help="пароль выключен (weblogin и webpass пустые)")
    ap.add_argument("--fast", action="store_true", help="errors каждые 5 с, точки графика чаще")
    ap.add_argument("--nosync", action="store_true", help="время не синхронизировано, пока не придёт /localt|")
    ap.add_argument("--ip", default="127.0.0.1", help="адрес платы в settings.ip и списке устройств")
    ap.add_argument("--flash", default=None, help="память flash в МБ: на микросхеме,у сборки, например 16,4")
    ap.add_argument("--chip", default=None, help="chipId платы (для нескольких фальшивых плат сразу)")
    ap.add_argument("--bind", default="127.0.0.1", help="на каком адресе слушать (0.0.0.0 - для телефона в сети)")
    ap.add_argument("--templates", default=DEFAULT_TEMPLATES, help="папка с items.json/widgets.json")
    ap.add_argument("--verbose", action="store_true", help="печатать журнал платы в консоль")
    return ap.parse_args(argv)


async def amain(args):
    global CHIP_ID, FLASH_CHIP, FLASH_BUILD
    if args.chip:
        CHIP_ID = args.chip
    if args.flash:
        c, _, b = args.flash.partition(",")
        FLASH_CHIP, FLASH_BUILD = int(c) << 20, int(b or c) << 20
    auth = ("admin", "admin")
    if args.auth:
        u, _, p = args.auth.partition(":")
        auth = (u, p)
    if args.noauth:
        auth = ("", "")
    if args.root and not os.path.isdir(args.root):
        print("нет папки --root: " + args.root, file=sys.stderr)
        sys.exit(2)
    board = Board(args)
    ensure_defaults(board.fs, args.templates, auth, board.console)
    if args.auth or args.noauth:  # флаг меняет пароль и в файле настроек
        d = parse_json_object(board.fs.read("/settings.json") or b"{}") or {}
        d["weblogin"], d["webpass"] = auth
        board.fs.write("/settings.json", jdump(d).encode())
    board.boot()
    http = HttpServer(board)
    srv_http = await asyncio.start_server(http.accept, args.bind, args.http, limit=1 << 20)
    srv_ws = await asyncio.start_server(board.ws_accept, args.bind, args.ws, limit=1 << 16)
    board.console("фальшивая плата: http://127.0.0.1:%d/  ws://127.0.0.1:%d/  данные: %s  веб-файлы: %s  "
                  "пароль: %s" % (args.http, args.ws, board.fs.data, board.fs.root or "-",
                                  "%s:%s" % board.web_creds() if board.auth_enabled() else "выключен"))
    async with srv_http, srv_ws:
        await board.main_loop()


def main():
    args = parse_args()
    try:
        asyncio.run(amain(args))
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
