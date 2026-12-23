# UpdateDevices.py - обновление работающих устройств по Wi-Fi, без провода.
#
# Запустите двойным щелчком UpdateDevices.bat: откроется окно со списком устройств.
# В Linux и macOS окно открывает команда python3 UpdateDevices.py. То же самое можно сделать и в терминале:
#
#   py UpdateDevices.py list                    найти устройства в своей сети и показать таблицу, ничего не меняя
#   py UpdateDevices.py 192.168.1.50            обновить устройство (можно перечислить несколько адресов)
#   py UpdateDevices.py all                     обновить все найденные, по одному
#
#   --user, --password   логин и пароль веб-интерфейса, если они не такие, как в data_svelte/settings.json
#   --firmware ПУТЬ      файл firmware.bin или папка с ним. Обычно берётся самая новая сборка из firmware, .pio/build и iotm
#   --net 192.168.2      искать устройства в другой подсети
#   --light              на время обновления убрать конфигурацию: для устройств, которым не хватает памяти
#   --force              обновлять, даже если в новой прошивке нет модулей, которые есть в конфигурации
#   --yes                ничего не спрашивать: ни перед обновлением всех устройств, ни про изменившиеся строки сценария
#
# Прошивку для каждой платы сначала соберите в окне Configurator.bat: она появится в папке firmware/<плата>.
# Файлы интерфейса берутся из data_svelte.
#
# Старые прошивки умеют обновляться только вместе с файловой системой и при этом могут потерять настройки. Поэтому для
# каждого устройства программа собирает маленький образ, в который уже вложены его собственные настройки, а после
# обновления сверяет все файлы с резервной копией. Копии лежат в папке device_backups, в них есть пароль Wi-Fi.

import argparse, base64, concurrent.futures, ctypes, datetime, functools, glob, hashlib, http.client, http.server, json, os, queue, re
import secrets, socket, struct, subprocess, sys, threading, time, traceback, urllib.parse, webbrowser, zlib

ROOT = os.path.dirname(os.path.abspath(__file__))
READY = os.path.join(ROOT, "firmware")  # сюда складывает прошивки Configurator.py, для каждой платы в свою папку
WEB_DIR = os.path.join(ROOT, "data_svelte")
BACKUPS = os.path.join(ROOT, "device_backups")
HTTP_PORT, WS_PORT, SERVER_PORT = 80, 81, 5500
# размер файловой системы платы: если он другой, прошивка собрана с другой разметкой памяти и обновлять нельзя
FS_SIZE = {"esp8266_4mb": 1024000, "esp8266_16mb": 14655488}
BLOCK = 8192
MARK = "не_закончено.txt"
OWN_AP = "192.168.4.1"  # адрес устройства в его собственной сети Wi-Fi: там оно работает, когда нет настроек роутера
# Из двух копий корневого каталога плата берёт ту, у которой больше номер версии. С заведомо большим номером каталог образа
# начинает действовать, как только записан его первый сектор: если связь оборвётся, настройки сети всё равно останутся.
# Делится на 17, потому что от остатка зависит, когда LittleFS перенесёт каталог на другое место
NEWEST = 17 * 60000000
USER_FILES = ["/settings.json", "/config.json", "/layout.json", "/scenario.txt", "/values.json"]
# Новая прошивка держит значения в /values/values.json, а по адресу /values.json отдаёт и удаляет этот файл.
# Здесь он везде называется /values.json: копии и образ одинаковы для старой и новой прошивки, а файл из корня
# новая прошивка при включении сама переносит в папку
VALUES_IN_FOLDER = "/values/values.json"
# эти слова есть в самом ядре прошивки: включён ли модуль, по ним не понять, поэтому смотрим ещё и в myProfile.json
CORE_WORDS = {"ExternalMQTT", "LogingDaily", "SysExt", "Telegram", "U", "I"}
NETWORK_KEYS = ["name", "routerssid", "routerpass", "apssid", "appass", "weblogin", "webpass", "hidemenu", "timezone", "ntp",
                "mqttServer", "mqttPort", "mqttPrefix", "mqttUser", "mqttPass", "log", "udps", "wg"]
WIFI = {"6": "отличный", "5": "очень хороший", "4": "хороший", "3": "слабый", "2": "очень слабый", "1": "нет сигнала"}

screen = None  # окно программы. None - работаем в терминале
new_line = True  # с этого места в журнале начинается новая строка


class Stop(Exception):
    """Обновление устройства остановлено, текст для пользователя"""


def say(text="", end="\n"):
    """Пишет в окно или в терминал, а ещё в журнал: там у каждой строки есть время"""
    global new_line
    if screen:
        screen.write(text + end)
    else:
        print(text, end=end, flush=True)
    words = text.lstrip("\n")
    stamp = time.strftime("%d.%m.%Y %H:%M:%S  ") if new_line and words else ""
    new_line = end == "\n"
    try:
        os.makedirs(BACKUPS, exist_ok=True)
        with open(os.path.join(BACKUPS, "log.txt"), "a", encoding="utf-8") as f:
            f.write(text[:len(text) - len(words)] + stamp + words + end)
    except OSError:
        pass  # журнал занят другой программой: прерывать из-за этого обновление нельзя


def way(window, terminal):
    """Подсказка зависит от того, где работает человек: в окне или в терминале"""
    return window if screen else terminal


def light_hint():
    return way("включите «Дополнительно» – «Освободить память устройства»", "добавьте ключ --light")


def agree(question):
    if screen:
        return screen.ask(question.strip())
    return input(question + " (да/нет): ").strip().lower() in ("да", "д", "y", "yes")


# ---------------------------------------------------------------------------
# Образ LittleFS: один корневой каталог и ровно столько блоков, сколько занято
# ---------------------------------------------------------------------------
def make_image(files, fs_size, inline=()):
    """files: имя -> bytes. Имена из inline (и всё до 64 байт) хранятся прямо в каталоге, остальное - в блоках данных"""
    blocks, entries = [], []
    for name in sorted(files, key=lambda n: n.encode()):
        data, raw = files[name], name.encode()
        if len(data) <= 64 or (name in inline and len(data) <= 1022):
            entries.append((raw, 0x201, data))
            continue
        first, pos, i = 2 + len(blocks), 0, 0
        while pos < len(data):
            links = b""
            if i:
                j = 0
                while True:  # список с пропусками: ссылки на блоки i-1, i-2, i-4 ...
                    links += struct.pack("<I", first + i - (1 << j))
                    if i >> j & 1:
                        break
                    j += 1
            part = data[pos:pos + BLOCK - len(links)]
            blocks.append((links + part).ljust(BLOCK, b"\xff"))
            pos, i = pos + len(part), i + 1
        entries.append((raw, 0x202, struct.pack("<II", first + i - 1, len(data))))

    def directory(revision):
        out, last = bytearray(struct.pack("<I", revision)), 0xFFFFFFFF

        def tag(kind, number, size):
            nonlocal last
            value = kind << 20 | number << 10 | size
            out.extend(struct.pack(">I", value ^ last))
            last = value

        tag(0x0FF, 0, 8)
        out.extend(b"littlefs")
        tag(0x201, 0, 24)
        out.extend(struct.pack("<6I", 0x00020000, BLOCK, fs_size // BLOCK, 32, 0x7FFFFFFF, 1022))
        for number, (raw, kind, body) in enumerate(entries, 1):
            tag(0x001, number, len(raw))
            out.extend(raw)
            tag(kind, number, len(body))
            out.extend(body)
        end = (len(out) + 8 + 63) // 64 * 64
        if end > BLOCK // 2:
            raise ValueError("слишком много файлов для маленького образа")
        tag(0x500, 0x3FF, end - len(out) - 4)
        out.extend(struct.pack("<I", zlib.crc32(bytes(out)) ^ 0xFFFFFFFF))
        return bytes(out).ljust(BLOCK, b"\xff")

    return directory(NEWEST + 2) + directory(NEWEST + 1) + b"".join(blocks)


def device_image(files, fs_size):
    """Образ с файлами пользователя. Настройки сети лежат прямо в каталоге: они переживут даже оборвавшуюся запись"""
    image = {name[1:]: files[name] for name in USER_FILES if name in files}
    settings = load_json(files["/settings.json"])
    short = json.dumps(settings, ensure_ascii=False, separators=(",", ":")).encode()
    if len(short) > 1022:  # не помещается в каталог: оставляем то, что нужно для связи, полный файл вернётся из копии
        few = {}
        for key in NETWORK_KEYS + sorted(settings):
            if key in settings:
                more = dict(few, **{key: settings[key]})
                if len(json.dumps(more, ensure_ascii=False, separators=(",", ":")).encode()) <= 1022:
                    few = more
        short = json.dumps(few, ensure_ascii=False, separators=(",", ":")).encode()
    image["settings.json"] = short
    inline = ("settings.json", "values.json")
    for name in sorted(files, key=lambda n: len(files[n])):  # остальные небольшие файлы пользователя, пока есть место
        if name not in USER_FILES and name.count("/") == 1 and len(files[name]) <= BLOCK and not is_web_file(name) and len(image) < 25:
            image[name[1:]] = files[name]
            try:
                make_image(image, fs_size, inline)
            except ValueError:
                del image[name[1:]]
    return make_image(image, fs_size, inline)


# ---------------------------------------------------------------------------
# Файлы
# ---------------------------------------------------------------------------
def flash_text(info):
    """Память flash по сведениям прошивки: fchip - на микросхеме (только ESP8266), fbuild - на сколько рассчитана сборка.
    Прошивки до этой версии их не присылают"""
    def mb(n):
        return "%g МБ" % round(n / 1048576, 1) if n >= 1048576 else "%d КБ" % (n // 1024)
    try:
        chip, build = int(info.get("fchip", 0)), int(info.get("fbuild", 0))
    except (TypeError, ValueError):
        return ""
    if not chip or not build or chip == build:
        return mb(chip or build) if chip or build else ""
    return "%s, сборка %s" % (mb(chip), mb(build))


def load_json(data):
    try:
        value = json.loads(data.decode("utf-8-sig"))
        return value if isinstance(value, dict) else {}
    except ValueError:
        return {}


def login_in(data):
    """Логин и пароль веб-интерфейса из settings.json"""
    settings = load_json(data)
    return str(settings.get("weblogin", "")), str(settings.get("webpass", ""))


@functools.lru_cache(maxsize=None)
def web_files(near=""):
    """Файлы веб-интерфейса. index.html последний: пока его нет, браузер не откроет недозагруженный интерфейс.
    near - папка прошивки: рядом с ней могут лежать её собственные список элементов и профиль, у разных плат они разные"""
    files = {}
    for folder, _, names in os.walk(WEB_DIR):
        for name in names:
            path = os.path.join(folder, name)
            web = "/" + os.path.relpath(path, WEB_DIR).replace(os.sep, "/")
            if web not in USER_FILES + ["/ota.json", "/dev_conf.txt"]:
                with open(path, "rb") as f:
                    files[web] = f.read()
    for name in ("items.json", "flashProfile.json") if near else ():
        if os.path.isfile(os.path.join(near, name)):
            with open(os.path.join(near, name), "rb") as f:
                files["/" + name] = f.read()
    return dict(sorted(files.items(), key=lambda x: (x[0] == "/index.html", x[0])))


def is_web_file(name):
    return name.startswith("/build/") or name in web_files() or name == "/ota.json"


def same_file(name, want, have):
    """Файл устройства совпадает с копией? То, что устройство меняет само, ошибкой не считается"""
    if have is None:
        return False
    if have == want:
        return True
    if name in ("/settings.json", "/values.json"):
        a, b = load_json(want), load_json(have)
        return bool(b) and all(k in b and (name == "/values.json" or b[k] == v) for k, v in a.items() if k not in ("ip", "id", "root"))
    if name in USER_FILES:
        return False
    return have.startswith(want)  # в журналы устройство дописывает


def changed_lines(text):
    """Строки сценария, которые новая прошивка выполнит не так, как прежние: (номера строк с a / b * c, номера строк с exit())"""
    formulas, exits = [], []
    line, before, divided = 1, "", [False]  # divided - было ли деление в текущем произведении, отдельно для каждых скобок
    for token in re.findall(r'\n|#[^\n]*|"(?:\\.|[^"\\])*"|[A-Za-z_]\w*|-?\d[\d.]*|\S', text):
        if token == "\n" or token[0] == "#":
            line += token == "\n"
            continue
        operand = token[0] in '"_' or token[0].isalnum() or len(token) > 1
        if token in "({":
            if before == "exit" and token == "(":
                exits.append(line)
            divided.append(False)
        elif token in ")}":
            if len(divided) > 1:
                divided.pop()
            if token == "}":
                divided[-1] = False
        elif token == "/":
            divided[-1] = True
        elif token == "*":
            if divided[-1] and line not in formulas:
                formulas.append(line)
        elif token != "." and not (operand and before in ("/", "*", ".")):
            divided[-1] = False  # началось другое выражение или слагаемое
        before = "" if before == "." and token == "exit" else token  # t1.exit() работает как раньше
        line += token.count("\n")
    return formulas, exits


@functools.lru_cache(maxsize=None)
def disabled_elements(near):
    """Элементы модулей, которые были выключены при сборке. Профиль лежит рядом с прошивкой, а если она собрана в VS Code - в папке проекта"""
    on, off = set(), set()
    path = os.path.join(near, "flashProfile.json")
    try:
        with open(path if os.path.isfile(path) else os.path.join(ROOT, "myProfile.json"), encoding="utf-8-sig") as f:
            modules = [m for section in json.load(f)["modules"].values() for m in section]
        for module in modules:
            with open(os.path.join(ROOT, module["path"], "modinfo.json"), encoding="utf-8-sig") as f:
                (on if module["active"] else off).update(item.get("subtype") for item in json.load(f)["configItem"])
    except (OSError, ValueError, KeyError):
        pass
    return off - on


class Firmware:
    def __init__(self, path):
        self.path, self.near = path, os.path.dirname(os.path.abspath(path))
        with open(path, "rb") as f:
            self.data = f.read()
        self.time = datetime.datetime.fromtimestamp(os.path.getmtime(path))
        self.md5 = hashlib.md5(self.data).hexdigest()

    def boards(self):
        return {m.decode() for m in re.findall(rb"esp[a-z0-9]*_[a-z0-9_]*mb[a-z0-9_]*(?=\0)", self.data)}

    def has(self, word):
        return word.encode() + b"\0" in self.data

    def is_running(self, md5):
        """md5 программы на плате. Байт 2 (режим flash) плата записывает свой"""
        return any(hashlib.md5(self.data[:2] + bytes([mode]) + self.data[3:]).hexdigest() == md5 for mode in range(4))


def newest(board, given):
    """Сборка для платы: (время, файл). Файл пустой - сборок нет.
    Первой берётся сборка Configurator из firmware/: рядом с ней лежат items.json и flashProfile.json именно этой сборки.
    Сборка из VS Code или старая из iotm/ могла оказаться новее и молча уйти на плату с файлами от другой платы"""
    if given:
        paths = [given, os.path.join(given, "firmware.bin"), os.path.join(given, board, "firmware.bin")]
    else:
        ready = os.path.join(READY, board, "firmware.bin")
        if os.path.isfile(ready):
            return os.path.getmtime(ready), ready
        paths = [os.path.join(ROOT, ".pio", "build", board, "firmware.bin")]
        paths += glob.glob(os.path.join(glob.escape(ROOT), "iotm", board, "*", "firmware.bin"))
    return max(((os.path.getmtime(p), p) for p in paths if os.path.isfile(p)), key=lambda build: build[0], default=(0, ""))


def find_firmware(board, given):
    how = "Откройте Configurator.bat, выберите %s и нажмите «Собрать прошивку»" % board
    path = newest(board, given)[1]
    if not path:
        raise Stop("Нет прошивки для этой платы. " + ("Не найден файл " + given if given else how))
    firmware = Firmware(path)
    if firmware.boards() != {board}:
        raise Stop("Прошивка не от этой платы. Нужна %s, а %s собрана для %s" % (board, firmware.path, ", ".join(firmware.boards()) or "неизвестной платы"))
    if b'"md5":"' not in firmware.data:  # эту строку отдаёт страница /update новой прошивки
        raise Stop("Прошивка из старой версии проекта: %s. %s" % (firmware.path, how))
    return firmware


# ---------------------------------------------------------------------------
# Устройство: обмен по HTTP (порт 80) и WebSocket (порт 81)
# ---------------------------------------------------------------------------
class Device:
    def __init__(self, ip, logins):
        self.ip, self.logins, self.login = ip, logins, None
        self.board = self.name = self.version = self.build = self.id = ""
        self.info = None      # есть только у новой прошивки: сведения со страницы /update
        self.wifi = self.heap = ""
        self.flash = ""       # память flash: на микросхеме и, если отличается, на сколько рассчитана прошивка
        self.sizes = {}       # файлы устройства и их размеры, у новой прошивки: так видно, что интерфейс устарел
        self.pc = ""          # адрес этого компьютера, каким его видит устройство
        self.realm = ""       # чем устройство представилось, когда попросило пароль

    def ask(self, method, path, body=None, kind=None, timeout=15, tries=3):
        """Запрос к устройству: (код, тело). Если оно занято, запрос повторяется"""
        for left in reversed(range(tries)):
            conn = http.client.HTTPConnection(self.ip, HTTP_PORT, timeout=timeout)
            try:
                headers = {"Connection": "close"}
                if self.login:
                    headers["Authorization"] = "Basic " + base64.b64encode(("%s:%s" % self.login).encode()).decode()
                if kind:
                    headers["Content-Type"] = kind
                conn.request(method, urllib.parse.quote(path, safe="/?=&"), body, headers)
                self.pc = conn.sock.getsockname()[0] if conn.sock else self.pc
                answer = conn.getresponse()
                self.realm = answer.getheader("WWW-Authenticate", "")
                return answer.status, answer.read()
            except (OSError, http.client.HTTPException):
                if not left:
                    raise
                time.sleep(1.5)
            finally:
                conn.close()

    def connect(self, tries=3):
        """Узнаёт версию прошивки и подбирает пароль. False - это не IoT Manager"""
        self.login, self.info = None, None
        for login in [None] + self.logins:
            self.login = login
            # именно info=1: у ESP32 веб-сервер отбрасывает параметр без значения и отдаёт вместо сведений страницу
            code, body = self.ask("GET", "/update?info=1", timeout=8, tries=tries)
            if code != 401:
                break
            if "IoT Manager" not in self.realm:
                return False  # чужому устройству пароль не отправляем
        else:
            raise Stop("Не подошёл пароль веб-интерфейса" + way("", ". Укажите его: --user ЛОГИН --password ПАРОЛЬ"))
        info = load_json(body) if code == 200 else {}
        if "board" in info:
            self.info = info
            self.board, self.id, self.version, self.build = info["board"], info.get("id", ""), str(info["ver"]), info.get("build", "")
            self.heap = "%.1f кБ" % (info.get("heap", 0) / 1024)
            self.flash = flash_text(info)
            try:
                self.name = load_json(self.ask("GET", "/settings.json")[1]).get("name", "")
            except (OSError, http.client.HTTPException):
                pass
            return True
        state = self.system()
        if not state:
            return False
        errors, settings = state
        self.board, self.version, self.build = errors.get("bn", ""), str(errors.get("bver", "")), errors.get("bt", "")
        self.heap, self.wifi = str(errors.get("heap", "")).replace("kB", " кБ").replace("  ", " "), str(errors.get("rssi", ""))
        self.wifi = WIFI.get(self.wifi, self.wifi)
        self.flash = flash_text(errors)
        self.name, self.id = settings.get("name", ""), settings.get("id", "")
        return True

    def system(self):
        """Сведения со страницы «Системные» по WebSocket: (errors, settings)"""
        try:
            with Socket(self) as ws:
                ws.send("/system|")
                got, until = {}, time.time() + 8
                while time.time() < until and len(got) < 2:
                    text = ws.read(until - time.time())
                    if text is None:
                        break
                    if text[:7] in ("errors|", "settin|"):
                        got[text[:6]] = load_json(text[12:].encode())
                return (got["errors"], got.get("settin", {})) if "errors" in got else None
        except OSError:
            return None

    def command(self, text, tries=3):
        for left in reversed(range(tries)):
            try:
                with Socket(self) as ws:
                    ws.send(text)
                    time.sleep(0.7)
                    return
            except OSError:
                if not left:
                    raise
                time.sleep(2)

    def list(self, folder="/"):
        files = self.list_folder(folder)
        if folder == "/" and VALUES_IN_FOLDER in files:
            size = files.pop(VALUES_IN_FOLDER)
            files.setdefault("/values.json", size)  # если есть оба, плата возьмёт файл из корня
        return files

    def list_folder(self, folder):
        code, body = self.ask("GET", "/list?dir=" + folder)
        if code != 200:
            raise Stop("Устройство не отдаёт список файлов (код %d)" % code)
        try:
            items = json.loads(body.decode("utf-8", "replace"))
        except ValueError:
            raise Stop("Устройство отдало список файлов не целиком: похоже, ему не хватает памяти. Отключите и включите его питание и повторите обновление")
        files = {}
        for item in items:
            path = folder.rstrip("/") + "/" + item["name"].lstrip("/").split("/")[-1]
            if item["type"] == "dir":
                files.update(self.list_folder(path))
            else:
                files[path] = int(item.get("size", 0))
        return files

    def read(self, path):
        """Содержимое файла. None - файла нет или он не читается"""
        try:
            code, body = self.ask("GET", path, timeout=30)
            return body if code == 200 else None
        except http.client.HTTPException:
            return None

    def write(self, path, data):
        mark = "----iotm" + secrets.token_hex(8)
        head = '--%s\r\nContent-Disposition: form-data; name="data"; filename="%s"\r\nContent-Type: application/octet-stream\r\n\r\n' % (mark, path)
        code, body = self.ask("POST", "/edit", head.encode() + data + ("\r\n--%s--\r\n" % mark).encode(), "multipart/form-data; boundary=" + mark, timeout=60)
        return code == 200

    def remove(self, path):
        return self.ask("DELETE", "/edit?path=" + path)[0] == 200

    def wait(self, seconds, new=None):
        """Ждёт, пока устройство ответит. new=True - новой прошивкой, False - старой"""
        until = time.time() + seconds
        while time.time() < until:
            time.sleep(2)
            try:
                if self.connect(tries=1) and (new is None or bool(self.info) == new):
                    return True
            except (OSError, http.client.HTTPException):
                pass
        return False


class Socket:
    """Минимальный клиент WebSocket"""

    def __init__(self, device):
        self.device, self.sock, self.rest = device, None, b""

    def __enter__(self):
        self.sock = socket.create_connection((self.device.ip, WS_PORT), timeout=8)
        key = base64.b64encode(secrets.token_bytes(16)).decode()
        self.sock.sendall(("GET / HTTP/1.1\r\nHost: %s:%d\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: %s\r\n"
                           "Sec-WebSocket-Version: 13\r\n\r\n" % (self.device.ip, WS_PORT, key)).encode())
        while b"\r\n\r\n" not in self.rest:
            part = self.sock.recv(1024)
            if not part or len(self.rest) > 8192:  # чужое устройство, например камера, может слать данные без конца
                raise OSError("нет ответа WebSocket")
            self.rest += part
        head, self.rest = self.rest.split(b"\r\n\r\n", 1)
        if b" 101 " not in head.split(b"\r\n")[0]:
            raise OSError("это не WebSocket")
        if self.device.login:
            self.send("/auth|%s:%s" % self.device.login)
            until = time.time() + 5
            while time.time() < until:
                text = self.read(until - time.time())
                if text is None or text.startswith("/auth"):
                    break
        return self

    def __exit__(self, *args):
        self.sock.close()

    def frame(self, code, data):
        mask = secrets.token_bytes(4)
        size = bytes([len(data) | 0x80]) if len(data) < 126 else b"\xfe" + struct.pack(">H", len(data))
        self.sock.sendall(bytes([0x80 | code]) + size + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

    def send(self, text):
        self.frame(1, text.encode())

    def take(self, count):
        while len(self.rest) < count:
            part = self.sock.recv(4096)
            if not part:
                raise OSError("соединение закрыто")
            self.rest += part
        data, self.rest = self.rest[:count], self.rest[count:]
        return data

    def read(self, seconds):
        """Одно сообщение целиком. None - ничего не пришло"""
        message = b""
        try:
            while True:
                self.sock.settimeout(max(0.1, seconds))
                first, size = self.take(2)
                size &= 0x7F
                if size == 126:
                    size = struct.unpack(">H", self.take(2))[0]
                elif size == 127:
                    size = struct.unpack(">Q", self.take(8))[0]
                data = self.take(size)
                if first & 15 == 9:
                    self.frame(10, data)
                elif first & 15 == 8:
                    return None
                elif first & 15 < 3:
                    message += data
                    if first & 0x80:
                        return message.decode("utf-8", "replace")
        except OSError:
            return None


# ---------------------------------------------------------------------------
# Маленький сервер на этом компьютере: старая прошивка сама забирает с него файлы
# ---------------------------------------------------------------------------
class Server:
    def __init__(self):
        self.files, self.key, self.events = {}, secrets.token_hex(4), queue.Queue()
        server = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                parts = [p for p in self.path.split("/") if p]
                data = server.files.get(parts[-1]) if len(parts) == 2 and parts[0] == server.key else None
                if len(parts) == 2 and parts[0] == server.key:
                    server.events.put(("ask", parts[1]))
                if data is None:
                    self.send_response(404)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                self.send_response(200)
                self.send_header("Content-Length", str(len(data)))
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("x-MD5", hashlib.md5(data).hexdigest())
                self.end_headers()
                try:
                    for i in range(0, len(data), 4096):
                        self.wfile.write(data[i:i + 4096])
                    self.wfile.flush()
                    server.events.put(("sent", parts[1]))
                except OSError:
                    server.events.put(("broken", parts[1]))

            def log_message(self, *args):
                pass

        class Http(http.server.ThreadingHTTPServer):
            daemon_threads = True
            allow_reuse_address = os.name != "nt"  # в Windows это позволило бы занять чужой порт

        try:
            self.http = Http(("0.0.0.0", SERVER_PORT), Handler)
        except OSError:  # порт занят, например расширением Live Server
            self.http = Http(("0.0.0.0", 0), Handler)
        self.port = self.http.server_address[1]
        threading.Thread(target=self.http.serve_forever, daemon=True).start()

    def url(self, pc):
        return "http://%s:%d/%s/" % (pc, self.port, self.key)

    def wait(self, what, seconds):
        """Ждёт событие, например ("ask", "littlefs.bin"). Возвращает False, если передача оборвалась или время вышло"""
        until = time.time() + seconds
        while time.time() < until:
            try:
                event = self.events.get(timeout=max(0.1, until - time.time()))
            except queue.Empty:
                return False
            if event == what:
                return True
            if event[0] == "broken":
                return False
        return False

    def clear(self):
        while not self.events.empty():
            self.events.get()

    def close(self):
        self.http.shutdown()
        self.http.server_close()


# ---------------------------------------------------------------------------
# Обновление одного устройства
# ---------------------------------------------------------------------------
def home_of(device):
    """Папка с копиями устройства. Ищется по номеру: имя могло измениться или не прочитаться"""
    name, number = (re.sub(r"[^\w-]+", "_", word).strip("_") for word in (device.name or "device", device.id or device.ip))
    known = glob.glob(os.path.join(glob.escape(BACKUPS), "*_" + number))
    return known[0] if known else os.path.join(BACKUPS, name + "_" + number)


class Update:
    def __init__(self, device, args):
        self.device, self.args = device, args
        if not device.info and device.board not in FS_SIZE:
            raise Stop("Плату %s со старой прошивкой эта программа обновить не умеет, нужен провод" % device.board)
        self.firmware = find_firmware(device.board, args.firmware)
        self.home = home_of(device)
        self.mark = os.path.join(self.home, MARK)
        self.folder = ""  # копия, сделанная перед этим обновлением
        self.files = {}  # копия файлов устройства: путь -> bytes
        self.agreed = False  # человек уже ответил на вопросы questions()
        self.resumed = None  # заканчиваем прошлое обновление? None - ещё не выясняли
        self.note = ""  # что важно знать после обновления
        self.was_new = bool(device.info)  # новая прошивка стояла ещё до обновления
        self.network_returned = False     # настройки Wi-Fi пришлось вернуть из копии

    # --- резервная копия ---------------------------------------------------
    def fetch(self, name, size, strict=True):
        """Содержимое файла, главные файлы - с проверкой длины"""
        for _ in range(3):
            data = self.device.read(name)
            if data is not None and (len(data) == size or name not in USER_FILES):
                return data
            size = self.device.list().get(name, size)
        if strict:
            raise Stop("Файл %s не читается с устройства. Без полной копии обновлять нельзя" % name)
        return None  # файл повреждён прошлым обновлением, целый лежит в прежней копии

    def backup(self, strict):
        folder = os.path.join(self.home, datetime.datetime.now().strftime("%Y-%m-%d_%H-%M-%S"))
        say("  Копирую файлы с устройства...", end=" ")
        files = {}
        for name, size in self.device.list().items():
            # Новая прошивка файлы не стирает, а интерфейс есть в проекте. При слабом сигнале эти 200 КБ читались
            # дольше всего остального, и обновление останавливалось, не начавшись
            if self.was_new and is_web_file(name):
                continue
            # журналы графиков устройство удаляет само, файл мог пропасть между списком и чтением: обновление из-за этого не останавливаем
            data = self.fetch(name, size, strict and not name.startswith("/lg/"))
            if data is None:
                continue
            files[name] = data
            path = os.path.join(folder, *name.strip("/").split("/"))
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "wb") as f:
                f.write(data)
        say("%d шт., %d КБ, папка %s" % (len(files), sum(map(len, files.values())) // 1024, os.path.relpath(folder, ROOT)))
        return folder, files

    def unfinished(self):
        """Копия, сделанная перед обновлением, которое не удалось довести до конца"""
        if not os.path.isfile(self.mark):
            return False
        with open(self.mark, encoding="utf-8") as f:
            folder = os.path.join(self.home, f.read().strip())
        if time.time() - os.path.getmtime(self.mark) > 86400 and not self.args.yes and not agree(
                way(title(self.device) + ". ", "  ") + "Обновление от %s не было закончено. Вернуть файлы из копии, сделанной перед ним?" % os.path.basename(folder)[:10]):
            os.remove(self.mark)
            return False
        for where, _, names in os.walk(folder):
            for path in (os.path.join(where, name) for name in names):
                with open(path, "rb") as f:
                    self.files["/" + os.path.relpath(path, folder).replace(os.sep, "/")] = f.read()
        return "/settings.json" in self.files

    def installed(self):
        """Эта сборка уже работает на устройстве"""
        return bool(self.device.info) and self.firmware.is_running(self.device.info.get("md5", ""))

    def begin(self):
        """С этого места устройство меняется. Если обновление прервётся, следующий запуск вернёт файлы из этой копии"""
        if not os.path.isfile(self.mark):
            with open(self.mark, "w", encoding="utf-8") as f:
                f.write(os.path.basename(self.folder))

    def end(self):
        if os.path.isfile(self.mark):
            os.remove(self.mark)

    # --- проверки ----------------------------------------------------------
    def questions(self):
        """О чём спросить человека до начала обновления. Устройство только читается"""
        self.resumed = self.unfinished()
        if self.resumed:
            return []  # файлы на устройстве могут быть повреждены, а на вопросы о них уже отвечали в прошлый раз
        self.files = {name: self.fetch(name, size) for name, size in self.device.list().items() if name in ("/settings.json", "/config.json", "/scenario.txt")}
        missing, notes, questions = self.missing(), "" if self.was_new else self.scenario_notes(), []
        if missing:
            questions.append("В новой прошивке нет модулей, которые есть в конфигурации: %s. Эти элементы работать не будут.\n\n%s" % (", ".join(missing), self.how_to_add()))
        if notes:
            questions.append("Новая прошивка выполнит эти строки сценария иначе:\n" + notes)
        return questions

    def how_to_add(self):
        return "Чтобы они работали, откройте Configurator.bat, выберите %s, отметьте эти модули и соберите прошивку ещё раз." % self.device.board

    def missing(self):
        """Элементы конфигурации, для которых в новой прошивке нет модулей"""
        if not self.was_new and self.device.ip != OWN_AP and not load_json(self.files.get("/settings.json", b"")).get("routerssid"):
            raise Stop("В settings.json нет имени сети Wi-Fi. Откройте раздел «Подключение» на устройстве и сохраните настройки ещё раз")
        try:
            items = json.loads(self.files.get("/config.json", b"[]").decode("utf-8-sig") or "[]")
        except ValueError:
            raise Stop("config.json на устройстве повреждён. Откройте и сохраните конфигурацию ещё раз")
        used = {i.get("subtype") for i in items if isinstance(i, dict)} - {None, ""}
        return sorted(s for s in used if not self.firmware.has(s) or s in CORE_WORDS & disabled_elements(self.firmware.near))

    def check(self):
        missing = self.missing()
        say("  Прошивка %s от %s" % (self.device.board, self.firmware.time.strftime("%d.%m.%Y %H:%M")) + ("" if missing else ", все нужные модули в ней есть"))
        if missing:
            text = "В новой прошивке нет модулей, которые есть в конфигурации: " + ", ".join(missing)
            if not self.args.force and not self.agreed:
                raise Stop(text + ".\n  " + self.how_to_add() + way("", "\n  Если эти элементы не нужны, добавьте ключ --force"))
            say("  " + text + ". Эти элементы работать не будут")

    def scenario_notes(self):
        """Строки сценария, которые изменят смысл, с пояснениями"""
        text = self.files.get("/scenario.txt", b"").decode("utf-8", "replace")
        formulas, exits = changed_lines(text)
        lines, notes = text.split("\n"), []
        for numbers, note in ((formulas, "a / b * c она считает слева направо, а прежняя считала как a / (b * c). Чтобы результат не изменился, поставьте скобки"),
                              (exits, "exit() без имени элемента теперь прерывает сценарий, а раньше ничего не делал")):
            notes += ["    %d: %s" % (number, lines[number - 1].strip()[:100]) for number in numbers]
            if numbers:
                notes.append("    " + note)
        return "\n".join(notes)

    def check_scenario(self):
        """Новая прошивка считает некоторые формулы иначе. Решать, что с ними делать, должен человек"""
        notes = self.scenario_notes()
        if not notes:
            return
        say("  Новая прошивка выполнит эти строки сценария иначе:\n" + notes)
        if not self.args.yes and not self.agreed and not agree("  Обновить всё равно?"):
            raise Stop("Устройство не изменено. Исправьте сценарий и повторите обновление")

    # --- новая прошивка: файл отправляется прямо на устройство ---------------
    def send_file(self):
        mark = "----iotm" + secrets.token_hex(8)
        head = '--%s\r\nContent-Disposition: form-data; name="file"; filename="firmware.bin"\r\nContent-Type: application/octet-stream\r\n\r\n' % mark
        body = head.encode() + self.firmware.data + ("\r\n--%s--\r\n" % mark).encode()
        say("  Отправляю прошивку, не выключайте питание...", end=" ")
        started = time.time()
        try:
            code, answer = self.device.ask("POST", "/update?md5=" + self.firmware.md5, body, "multipart/form-data; boundary=" + mark, timeout=120, tries=1)
            say(answer.decode("utf-8", "replace"))
            if code != 200:
                raise Stop("Устройство не приняло прошивку и работает как раньше")
        except (OSError, http.client.HTTPException):
            say("связь прервалась, проверяю, что получилось")
        if not self.wait_new(started):
            raise Stop("Прошивка на устройстве осталась прежней. Повторите обновление")

    # --- старая прошивка: забирает файлы с этого компьютера сама --------------
    def old_way(self):
        device, server = self.device, Server()
        try:
            size = int(load_json(device.ask("GET", "/status")[1]).get("totalBytes", 0))
            if size != FS_SIZE[device.board]:
                raise Stop("Размер файловой системы %d, а у новой прошивки %d. Разметка памяти другая, обновить можно только по проводу" % (size, FS_SIZE[device.board]))
            image = device_image(self.files, size)

            if self.args.light:
                self.begin()
                self.lighten()
            say("  Проверяю, видит ли устройство этот компьютер...", end=" ")
            device.command("/update|" + server.url(device.pc))  # файлов на сервере ещё нет, поэтому устройство ничего не меняет
            if not server.wait(("ask", "littlefs.bin"), 40):
                say("нет")
                if self.args.light:
                    self.restore()
                    self.reboot()
                    self.end()
                raise Stop("Устройство не смогло обратиться к этому компьютеру, на нём ничего не изменилось.\n"
                           "  1. Разрешите Python доступ к сети в окне брандмауэра Windows. Если окно не появилось, найдите в поиске\n"
                           "     Windows «Разрешение взаимодействия с приложением через брандмауэр» и отметьте там Python.\n"
                           "     Если ваша сеть Wi-Fi в Windows отмечена как общедоступная, отметьте и столбец «Общедоступные» (или сделайте сеть частной).\n"
                           "     python.exe и pythonw.exe разрешаются отдельно: в списке могут быть обе строки.\n"
                           "  2. Закройте вкладки браузера с этим устройством.\n"
                           "  3. Повторите обновление.\n"
                           "  Если доступ уже разрешён, устройству может не хватать памяти: " + light_hint())
            say("да")
            time.sleep(3)

            self.begin()
            server.files = {"littlefs.bin": image, "firmware.bin": self.firmware.data}
            for attempt in (1, 2, 3):
                say("  Перезагружаю устройство: после запуска у него больше свободной памяти")
                self.reboot()
                server.clear()
                say("  Обновляю, не выключайте питание: файлы %d КБ..." % (len(image) // 1024), end=" ")
                device.command("/update|" + server.url(device.pc))
                if server.wait(("ask", "littlefs.bin"), 40) and server.wait(("ask", "firmware.bin"), 90):
                    say("готово, прошивка %d КБ..." % (len(self.firmware.data) // 1024), end=" ")
                    if server.wait(("sent", "firmware.bin"), 120):
                        say("отправлена")
                        if self.wait_new():
                            return
                say("не получилось\n  Жду, пока устройство освободится: это может занять минуту, не выключайте его")
                self.reboot()  # старая прошивка должна заново прочитать файловую систему
                if device.info:
                    return
                self.restore(short=True)
                if attempt < 3:
                    say("  Пробую ещё раз (%d из 3)" % (attempt + 1))
            self.restore(web=True)  # старой прошивке нужен и прежний веб-интерфейс
            self.reboot()
            self.end()
            raise Stop("Обновить не удалось, устройство работает со старой прошивкой и своей конфигурацией" +
                       ".\n  Если плату недавно прошивали по проводу, сначала нажмите на ней Reset или отключите и включите питание" +
                       ("" if self.args.light else ".\n  Если ей не хватает памяти: " + light_hint()))
        finally:
            server.close()

    def lighten(self):
        """Без конфигурации и сценария у старой прошивки на 10-20 КБ больше свободной памяти. Файлы потом вернутся из копии"""
        say("  Временно убираю конфигурацию, чтобы освободить память")
        self.files.setdefault("/config.json", b"[]")
        if not (self.device.write("/config.json", b"[]") and self.device.write("/scenario.txt", b"")):
            raise Stop("Не удалось записать файлы на устройство")
        self.reboot()

    def lost(self):
        return Stop("Устройство не отвечает. Отключите и включите его питание. Когда оно появится в сети, повторите обновление:\n"
                    "  программа продолжит с того же места. Если вместо этого появилась его собственная сеть Wi-Fi, подключите к ней компьютер\n"
                    "  и %s. Копия файлов: %s" % (way("нажмите «Найти устройства»", "выполните UpdateDevices.py " + OWN_AP), os.path.relpath(self.home, ROOT)))

    def reboot(self):
        """Перезагружает устройство и ждёт его. Если передача оборвалась, старая прошивка ещё минуту ждёт данные и никому
        не отвечает. Пока она не приняла команду, трогать файлы нельзя: она помнит файловую систему такой, какой та была раньше"""
        until = time.time() + 150
        while True:
            try:
                self.device.command("/reboot|", tries=1)
                break
            except OSError:
                if time.time() > until:
                    raise self.lost()
                time.sleep(5)
        if self.network_returned and self.device.ip == OWN_AP:
            raise Stop("Настройки Wi-Fi возвращены, устройство подключается к вашей сети. Подключите к ней компьютер и повторите обновление\n"
                       "  с обычным адресом устройства: программа его закончит")
        if not self.device.wait(120):
            raise self.lost()

    def wait_new(self, started=0):
        """Ждёт устройство с новой прошивкой. False - вернулось, но прошивка прежняя. started - когда началась отправка файла"""
        device, begin = self.device, time.time()
        say("  Жду, пока устройство перезагрузится...", end=" ")
        for seconds in (70, 60):
            until = time.time() + seconds
            while device.wait(until - time.time(), True):
                if not self.was_new or self.installed():
                    say("работает новая прошивка")
                    return True
                rebooted = time.time() - device.info.get("up", 0) > started
                if rebooted or time.time() - begin > 15:
                    break  # прошивка та же, и перезагрузки уже не будет
            if device.wait(4):
                say("прошивка осталась прежней")
                return False
            found = find_by_id(device, self.args)  # роутер мог выдать другой адрес
            if found:
                say("его новый адрес %s..." % found, end=" ")
                device.ip = found
        say("не отвечает")
        raise self.lost()

    # --- файлы -------------------------------------------------------------
    def restore(self, web=False, short=False):
        """Сверяет файлы пользователя с копией и возвращает потерянные. True - нужна перезагрузка, чтобы они заработали.
        short - вернуть только главные файлы: так делается перед следующей попыткой"""
        device, restart = self.device, False
        mine = {n: d for n, d in self.files.items() if web or not is_web_file(n)}
        for _ in range(3):
            now = device.list()
            # журнал графика, которого на устройстве уже нет, оно удалило само: возвращать его незачем
            mine = {n: d for n, d in mine.items() if not n.startswith("/lg/") or n in now}
            bad = [n for n, d in mine.items() if (n in now or n in USER_FILES or not short) and not same_file(n, d, device.read(n) if n in now else None)]
            if not bad:
                return restart
            restart = restart or any(n in USER_FILES for n in bad)
            self.network_returned = self.network_returned or "/settings.json" in bad
            say("  Возвращаю из копии: " + ", ".join(n[1:] for n in bad[:5]) + (" и ещё %d" % (len(bad) - 5) if len(bad) > 5 else ""))
            # сначала удаляем всё повреждённое: пока такие файлы есть, файловая система может не принимать запись
            for name in bad:
                if name in now:
                    device.remove(name)
            for name in bad:
                if name in USER_FILES or not short:
                    device.write(name, mine[name])
        raise Stop("Не удалось вернуть файлы: %s. Запустите обновление этого устройства ещё раз: файлы из копии вернутся сами. "
                   "Копия лежит в папке %s. Загрузить их вручную можно через http://%s/edit, когда на устройстве уже есть файлы интерфейса" % (", ".join(bad), os.path.relpath(self.home, ROOT), device.ip))

    def send_web(self):
        device, files = self.device, web_files(self.firmware.near)
        now = device.list()
        old = [n for n in now if n.startswith("/build/") and n not in files]
        new = {n: d for n, d in files.items() if now.get(n) != len(d) or device.read(n) != d}
        if new:
            say("  Загружаю файлы интерфейса: %d шт., %d КБ..." % (len(new), sum(map(len, new.values())) // 1024), end=" ")
            for name in old:
                device.remove(name)
            for name, data in new.items():
                for _ in range(3):
                    if device.write(name, data) and device.read(name) == data:
                        break
                else:
                    raise Stop("Не удалось записать %s. Повторите обновление" % name)
            say("готово")

    # --- всё вместе ----------------------------------------------------------
    def run(self):
        device = self.device
        asked = device.login  # пароль, который спросила прежняя прошивка. None - не спрашивала
        say("\n=== %s «%s», %s, прошивка %s %s" % (device.ip, device.name, device.board, device.version, device.build and "от " + device.build) +
            (", память flash " + device.flash if device.flash else ""))
        resumed = self.unfinished() if self.resumed is None else self.resumed
        if resumed:
            say("  Прошлое обновление не закончено, продолжаю. Файлы сверяю с копией, сделанной перед ним")
        self.folder, files = self.backup(strict=not resumed)
        if not resumed:
            self.files = files
        self.check()
        if all(login_in(self.files.get("/settings.json", b""))):  # его спросит новая прошивка, даже если старая не спрашивала
            device.logins = [login_in(self.files["/settings.json"])] + device.logins

        if not device.info:
            if resumed:
                if device.ip != OWN_AP:
                    self.reboot()
                if self.restore() and device.ip == OWN_AP:
                    self.reboot()
            else:
                self.check_scenario()
            self.old_way()
        elif self.installed():
            say("  Эта прошивка уже установлена")
        else:
            self.send_file()

        restart = self.restore()
        self.send_web()
        if restart:
            say("  Перезагружаю устройство с возвращёнными файлами")
            self.reboot()
            self.restore()
        self.end()
        device.sizes = {}
        say("  Готово: http://%s" % device.ip)
        if device.login and (not asked or resumed and self.was_new):  # во втором случае неизвестно, спрашивала ли прежняя прошивка
            self.note = "Веб-интерфейс теперь спрашивает логин и пароль: " + ("admin и admin" if device.login == ("admin", "admin") else
                "они были записаны в настройках устройства,\n  смотрите weblogin и webpass в " + os.path.relpath(os.path.join(self.folder, "settings.json"), ROOT))
            say("  " + self.note)


# ---------------------------------------------------------------------------
# Поиск устройств
# ---------------------------------------------------------------------------
def my_networks(args):
    if args.net:
        return [".".join(args.net.split("/")[0].split(".")[:3])]
    addresses = set()
    for target in ("192.168.1.1", "10.0.0.1", "172.16.0.1", "8.8.8.8"):  # соединения нет, система только выбирает свой адрес
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            try:
                s.connect((target, 9))
                addresses.add(s.getsockname()[0])
            except OSError:
                pass
    try:
        addresses |= set(socket.gethostbyname_ex(socket.gethostname())[2])
    except OSError:
        pass
    return sorted({a.rsplit(".", 1)[0] for a in addresses if not a.startswith(("127.", "169.254.", "0."))})


def is_open(ip):
    try:
        socket.create_connection((ip, WS_PORT), timeout=3).close()  # со слабым Wi-Fi устройство отвечает не сразу
        return True
    except OSError:
        return False


def known_logins(args):
    """Что пробовать, если устройство спросило пароль: из командной строки, из настроек проекта, стандартный
    и из копий устройств, которые уже обновлялись"""
    files = [os.path.join(WEB_DIR, "settings.json")] + sorted(glob.glob(os.path.join(glob.escape(BACKUPS), "*", "*", "settings.json")), reverse=True)
    logins = [(args.user, args.password)]
    for path in files:
        try:
            with open(path, "rb") as f:
                logins.append(login_in(f.read()))
        except OSError:
            pass
    logins.insert(2, ("admin", "admin"))
    return [login for login in dict.fromkeys(logins) if all(login)]


def look(ip, logins):
    """Устройство IoT Manager по этому адресу или None"""
    device = Device(ip, logins)
    try:
        if not device.connect():
            return None
    except Stop as e:
        device.name = str(e)
        return device
    except (OSError, ValueError, KeyError, http.client.HTTPException):  # не отвечает или ответило чужое устройство
        return None
    if device.info:
        try:
            device.sizes = device.list()
        except (Stop, OSError, ValueError, http.client.HTTPException):
            pass
    return device


def answering(nets, logins):
    """Устройства IoT Manager, каждое сразу, как только ответило. Пустые адреса молчат до конца ожидания, поэтому спрашиваем
    сразу многих"""
    def ask(ip):
        return look(ip, logins) if is_open(ip) else None

    with concurrent.futures.ThreadPoolExecutor(256) as pool:
        for answer in concurrent.futures.as_completed([pool.submit(ask, "%s.%d" % (net, i)) for net in nets for i in range(1, 255)]):
            if answer.result():
                yield answer.result()


def scan(args, show=lambda device: None):
    """Все устройства IoT Manager по порядку адресов. show вызывается для каждого сразу, как только оно ответило"""
    nets = my_networks(args)
    say("Ищу устройства в сети " + ", ".join(n + ".*" for n in nets) if nets else "Компьютер не подключён к сети")
    devices = []
    for device in answering(nets, args.logins):
        devices.append(device)
        show(device)
    return sorted(devices, key=lambda d: socket.inet_aton(d.ip))


def find_by_id(device, args):
    if not device.id:
        return None
    return next((d.ip for d in answering([device.ip.rsplit(".", 1)[0]], device.logins) if d.id == device.id and d.ip != device.ip), None)


SILENT = "IoT Manager не отвечает. Проверьте адрес и закройте вкладки браузера с этим устройством"


def update_one(run):
    """Выполняет обновление. Возвращает причину, если его пришлось остановить"""
    keep_awake(True)
    try:
        run()
        return ""
    except Stop as e:
        trouble = str(e)
    except (OSError, http.client.HTTPException) as e:
        trouble = "Связь с устройством пропала (%s). Повторите обновление, программа продолжит с того же места" % e
    finally:
        keep_awake(False)
    say("\n  ОСТАНОВЛЕНО: " + trouble)
    return trouble


def keep_awake(on):
    """Не даёт компьютеру заснуть посреди обновления"""
    if os.name == "nt":
        ctypes.windll.kernel32.SetThreadExecutionState(0x80000001 if on else 0x80000000)


def plan(device, args):
    """(надо ли обновлять, пояснение для таблицы)"""
    if not device.info and device.board not in FS_SIZE:
        return False, "только по проводу"
    try:
        firmware = find_firmware(device.board, args.firmware)
    except Stop as e:
        return False, (str(e)[0].lower() + str(e)[1:]).split(". ")[0]
    if os.path.isfile(os.path.join(home_of(device), MARK)):
        return True, "обновление не закончено"
    if device.info and firmware.is_running(device.info.get("md5", "")):
        old = device.sizes and any(device.sizes.get(name) != len(data) for name, data in web_files(firmware.near).items())
        return (True, "можно обновить интерфейс") if old else (False, "обновлено")
    return True, "можно обновить"


def table(devices, args):
    rows = [("IP", "Имя", "Плата", "Прошивка", "Wi-Fi", "Память", "Flash", "Что делать")]
    for d in devices:
        if d.board:
            rows.append((d.ip, d.name, d.board, (d.version + " от " + d.build) if d.build else d.version, d.wifi, d.heap, d.flash, plan(d, args)[1]))
        else:
            rows.append((d.ip, "?", "?", "?", "", "", "", d.name))
    widths = [max(len(str(r[i])) for r in rows) for i in range(len(rows[0]))]
    for row in rows:
        say("  ".join(str(c).ljust(w) for c, w in zip(row, widths)).rstrip())


# ---------------------------------------------------------------------------
# Окно
# ---------------------------------------------------------------------------
TITLE = "Обновление устройств IoT Manager"
COLUMNS = (("check", "☐", 4), ("name", "Имя", 22), ("ip", "Адрес", 15), ("board", "Плата", 15), ("version", "Прошивка", 27),
           ("wifi", "Wi-Fi", 15), ("heap", "Память", 11), ("flash", "Flash", 17), ("state", "Состояние", 36))  # ширина в символах
COLOURS = {"good": "#1a7f37", "bad": "#c62828", "wait": "#a65f00", "busy": "#1565c0", "off": "#808080"}
NOTES = {"обновлено": "good", "обновление не закончено": "wait", "можно обновить": "", "можно обновить интерфейс": ""}  # состояния из plan(), остальные серые
KEYS = {65: "<<SelectAll>>", 67: "<<Copy>>", 86: "<<Paste>>", 88: "<<Cut>>"}  # клавиши A, C, V, X


def count(n, one, few, many):
    """1 устройство, 2 устройства, 5 устройств"""
    return "%d %s" % (n, many if n % 100 in (11, 12, 13, 14) or n % 10 not in (1, 2, 3, 4) else one if n % 10 == 1 else few)


def title(device):
    return "«%s»" % device.name if device.name and device.board else device.ip


def names(devices):
    return ", ".join(map(title, devices))


class Window:
    """Окно программы. Устройствами занимается отдельный поток, иначе окно на это время зависало бы. Менять окно можно только
    из того потока, где оно создано, поэтому рабочий поток передаёт ему задания через очередь"""

    def __init__(self, args):
        global screen
        import tkinter.font
        from tkinter import filedialog, messagebox, simpledialog, ttk
        if os.name == "nt":
            ctypes.windll.user32.SetProcessDPIAware()  # иначе при масштабе экрана больше 100 % буквы размыты
        screen, self.args, self.box, self.ask_file, self.ask_text = self, args, messagebox, filedialog.askopenfilename, simpledialog.askstring
        self.tasks = queue.Queue()
        self.devices, self.ready, self.checked = {}, set(), set()  # строка таблицы -> устройство; какие можно отметить; какие отмечены
        self.builds = {}      # плата -> сборка, по которой заполнена таблица
        self.busy = False     # рабочий поток занят
        self.fixed = False    # идёт обновление, отметки менять нельзя
        self.updating = None  # устройство, которое обновляется прямо сейчас
        self.halt = False     # остановиться, когда оно обновится

        root = self.root = tkinter.Tk()
        root.title(TITLE)
        root.protocol("WM_DELETE_WINDOW", self.close)
        if os.name == "nt":
            root.bind_all("<Control-KeyPress>", self.hotkey)
        root.bind("<FocusIn>", self.returned)
        root.report_callback_exception = lambda *error: say("\nОшибка в программе:\n" + "".join(traceback.format_exception(*error)))
        try:
            root.iconbitmap(default=os.path.join(WEB_DIR, "favicon.ico"))
        except tkinter.TclError:
            pass
        font = tkinter.font.nametofont("TkDefaultFont")
        self.em = em = font.measure("0")
        line = font.metrics("linespace")  # размеры считаем в буквах, они растут вместе с масштабом экрана
        ttk.Style().configure("Treeview", rowheight=line * 8 // 5)

        top = ttk.Frame(root, padding=em)
        top.pack(fill="x")
        self.find_button = ttk.Button(top, text="Найти устройства", command=self.search)
        self.find_button.pack(side="left")
        ttk.Label(top, text="Нет в списке? Адрес или сеть:").pack(side="left", padx=(4 * em, em))
        self.address = ttk.Entry(top, width=16)
        self.address.pack(side="left")
        self.address.bind("<Return>", lambda event: self.add())
        self.add_button = ttk.Button(top, text="Добавить", command=self.add)
        self.add_button.pack(side="left", padx=em)
        self.more = ttk.Menubutton(top, text="Дополнительно")
        self.more.pack(side="right")
        menu, self.light = tkinter.Menu(self.more, tearoff=False), tkinter.BooleanVar(root, args.light)
        menu.add_checkbutton(label="Освободить память устройства", variable=self.light, command=self.explain_light)
        menu.add_separator()
        menu.add_command(label="Выбрать файл прошивки…", command=self.choose_firmware)
        menu.add_command(label="Выбирать прошивку автоматически", command=lambda: self.use_firmware(""))
        menu.add_separator()
        menu.add_command(label="Открыть папку с копиями", command=lambda: open_path(BACKUPS))
        menu.add_command(label="Открыть журнал", command=lambda: open_path(os.path.join(BACKUPS, "log.txt")))
        self.more["menu"] = menu

        # панели снизу размещаем раньше таблицы: если окно уменьшить, сожмётся она, а не кнопки
        log = ttk.Frame(root, padding=(em, 0, em, em))
        log.pack(side="bottom", fill="x")
        self.log = tkinter.Text(log, height=12, wrap="word", state="disabled", font=font, relief="solid", borderwidth=1, padx=em, pady=em // 2)
        scroll = ttk.Scrollbar(log, command=self.log.yview)
        scroll.pack(side="right", fill="y")
        self.log.configure(yscrollcommand=scroll.set)
        self.log.pack(side="left", fill="both", expand=True)

        bottom = ttk.Frame(root, padding=em)
        bottom.pack(side="bottom", fill="x")
        self.go_button = ttk.Button(bottom, width=26, command=self.update)
        self.go_button.pack(side="left")
        self.halt_button = ttk.Button(bottom, text="Остановить после этого устройства", command=self.stop)
        self.progress = ttk.Progressbar(bottom, mode="indeterminate", length=16 * em)
        self.status = ttk.Label(bottom)
        self.status.pack(side="left", padx=2 * em)

        middle = ttk.Frame(root, padding=(em, 0))
        middle.pack(fill="both", expand=True)
        self.table = ttk.Treeview(middle, columns=[c[0] for c in COLUMNS], show="headings", height=8, selectmode="browse")
        for key, title, width in COLUMNS:
            self.table.heading(key, text=title, anchor="center" if key == "check" else "w")
            self.table.column(key, width=width * em, stretch=key in ("name", "state"), anchor="center" if key == "check" else "w")
        self.table.heading("check", command=lambda: self.toggle(set(self.devices)))
        for tag, colour in COLOURS.items():
            self.table.tag_configure(tag, foreground=colour)
        self.table.bind("<Button-1>", lambda event: self.table.identify_region(event.x, event.y) == "cell" and self.toggle({self.table.identify_row(event.y)}))
        self.table.bind("<space>", lambda event: self.toggle({self.table.focus()}))
        self.table.bind("<Double-1>", self.open_device)
        scroll = ttk.Scrollbar(middle, command=self.table.yview)
        scroll.pack(side="right", fill="y")
        self.table.configure(yscrollcommand=scroll.set)
        self.table.pack(side="left", fill="both", expand=True)

        root.update_idletasks()
        root.geometry("%dx%d" % (root.winfo_reqwidth(), root.winfo_reqheight()))  # длинный текст не должен менять размер окна
        root.minsize(120 * em, root.winfo_reqheight() - 4 * line)
        root.eval("tk::PlaceWindow . center")
        self.write("Двойной щелчок по строке открывает устройство в браузере\n")
        self.poll()
        self.search()

    # --- связь рабочего потока с окном ---------------------------------------
    def post(self, task, *values):
        self.tasks.put((task, values))

    def poll(self):
        try:
            for _ in range(self.tasks.qsize()):  # новые задания подождут: окно должно успевать отвечать
                task, values = self.tasks.get()
                task(*values)
        finally:
            self.root.after(80, self.poll)

    def write(self, text):
        """Сюда попадает всё, что программа пишет через say()"""
        self.post(self.append, text)

    def append(self, text):
        self.log.configure(state="normal")
        self.log.insert("end", text)
        self.log.configure(state="disabled")
        self.log.see("end")

    def tell(self, text):
        """Строка рядом с кнопкой: что происходит и что делать дальше"""
        self.post(lambda: self.status.configure(text=text))

    def ask(self, text, icon="warning"):
        """Вопрос «да или нет». Рабочий поток ждёт ответа"""
        answer = queue.Queue()
        self.post(lambda: answer.put(self.dialog(self.box.askyesno, text, icon=icon, default="no" if icon == "warning" else "yes")))
        return answer.get()

    def dialog(self, kind, text, **options):
        lines = re.sub(r"\n +", "\n", text).split("\n")
        if len(lines) > 30:  # такое окошко не поместилось бы на экране
            self.append("\n" + text + "\n")
            lines[10:-14] = ["…", "Весь текст – внизу окна"]
        self.root.deiconify()  # окно могли свернуть
        self.root.lift()
        return kind(TITLE, "\n".join(lines), parent=self.root, **options)

    def hotkey(self, event):
        """В русской раскладке Tk сам не узнаёт Ctrl+C и Ctrl+V: ему приходит русская буква"""
        if event.keycode in KEYS and event.keysym.lower() not in ("a", "c", "v", "x"):
            event.widget.event_generate(KEYS[event.keycode])

    def work(self, job, *values):
        """Выполняет job в рабочем потоке"""
        def run():
            try:
                job(*values)
            except Exception:
                say("\nОшибка в программе:\n" + traceback.format_exc())
                self.tell("Ошибка в программе")
                if self.updating:
                    self.post(self.mark, self.updating, "не обновлено", "bad")
                self.post(self.dialog, self.box.showerror, "Ошибка в программе. Подробности – внизу окна и в журнале")
            self.post(self.rest)

        self.busy, self.args.light = True, self.light.get()
        self.progress.pack(side="right", before=self.go_button)
        self.progress.start(15)
        self.refresh()
        threading.Thread(target=run, daemon=True).start()

    def rest(self):
        self.busy, self.fixed, self.updating = False, False, None
        self.progress.stop()
        self.progress.pack_forget()
        self.refresh()
        self.returned()

    # --- таблица -----------------------------------------------------------
    def refresh(self):
        """Приводит кнопки и отметки в соответствие с тем, что сейчас можно делать"""
        for widget in (self.find_button, self.add_button, self.address, self.more):
            widget.configure(state="disabled" if self.busy else "normal")
        self.go_button.configure(text="Обновить отмеченные" + (": %d" % len(self.checked) if self.checked else ""),
                                 state="normal" if self.checked and not self.busy else "disabled")
        for row in self.devices:
            self.table.set(row, "check", "☑" if row in self.checked else "☐" if row in self.ready else "")
        self.table.heading("check", text="☑" if self.checked and self.checked == self.ready else "☐")

    def row(self, device):
        return next((r for r, d in self.devices.items() if d is device or d.ip == device.ip), None)

    def put(self, device):
        """Показывает устройство: добавляет строку или обновляет прежнюю"""
        row = self.row(device) or self.table.insert("", "end")
        self.devices[row], self.builds[device.board] = device, newest(device.board, self.args.firmware)
        can, note = plan(device, self.args) if device.board else (False, "нужен пароль: щёлкните дважды")
        self.ready = self.ready | {row} if can else self.ready - {row}
        self.checked &= self.ready
        for key, value in zip(("name", "ip", "board", "version", "wifi", "heap", "flash"), (
                device.name if device.board else "?", device.ip, device.board, device.version + (" от " + device.build if device.build else ""), device.wifi, device.heap,
                device.flash)):
            self.table.set(row, key, value)
        self.mark(device, note, "wait" if not device.board else NOTES.get(note, "off"))
        for number, other in enumerate(sorted(self.devices, key=lambda r: socket.inet_aton(self.devices[r].ip))):
            self.table.move(other, "", number)
        self.refresh()

    def returned(self, event=None):
        """Пока человек был в другом окне, прошивку могли собрать заново"""
        stale = [] if self.busy else [d for d in self.devices.values() if self.builds[d.board] != newest(d.board, self.args.firmware)]
        if stale:
            web_files.cache_clear()
            for device in stale:
                self.put(device)
            self.tell("Прошивка собрана заново. " + ("Отметьте, что обновить" if self.ready else "Обновлять нечего"))

    def mark(self, device, note, tag):
        row = self.row(device)
        if row:
            self.table.set(row, "state", note)
            self.table.item(row, tags=(tag,) if tag else ())

    def toggle(self, rows):
        rows &= self.ready
        if rows and not self.fixed:
            self.checked = self.checked - rows if rows <= self.checked else self.checked | rows
            self.refresh()

    def open_device(self, event):
        row = self.table.identify_row(event.y)
        self.toggle({row})  # первый щелчок из двух уже поменял отметку, возвращаем её
        device = self.devices.get(row)
        if device and device.board and self.fixed:
            say("  Пока идёт обновление, страницу устройства лучше не открывать: ему может не хватить памяти")
        elif device and device.board:
            webbrowser.open("http://" + device.ip)
        elif device and not self.busy:
            login = self.ask_text(TITLE, "Логин веб-интерфейса устройства %s:" % device.ip, initialvalue="admin", parent=self.root)
            password = login and self.ask_text(TITLE, "Пароль:", show="•", parent=self.root)
            if password:
                self.args.logins.insert(0, (login, password))
                self.work(self.look_job, device.ip)

    # --- поиск -------------------------------------------------------------
    def search(self):
        web_files.cache_clear()
        self.table.delete(*self.devices)
        self.devices, self.ready, self.checked = {}, set(), set()
        self.work(self.search_job, "")

    def add(self):
        text = self.address.get().strip(" .")
        parts = text.split(".")
        if self.busy:
            return
        if len(parts) not in (3, 4) or not all(p.isdigit() and int(p) < 256 for p in parts):
            self.dialog(self.box.showinfo, "Впишите адрес устройства, например 192.168.1.50, или начало адресов его сети: 192.168.1")
        elif len(parts) == 4:
            self.work(self.look_job, text)
        else:
            self.work(self.search_job, text)

    def search_job(self, net):
        self.tell("Ищу устройства…")
        self.args.net = net
        found = scan(self.args, lambda device: self.post(self.put, device))
        if not found:
            self.tell("Устройств не нашлось. Проверьте, что компьютер в той же сети, или впишите адрес вверху")
        elif any(d.board and plan(d, self.args)[0] for d in found):
            self.tell("Нашлось %s. Отметьте, что обновить" % count(len(found), "устройство", "устройства", "устройств"))
        else:
            self.tell("Нашлось %s. Обновлять нечего" % count(len(found), "устройство", "устройства", "устройств"))
        say("Нашлось %s" % count(len(found), "устройство", "устройства", "устройств") + (": " + names(found) if found else ""))
        self.explain(found)

    def explain(self, devices):
        """Если нет подходящей прошивки, говорит, что делать: в таблице помещаются только первые слова"""
        for board in sorted({d.board for d in devices if d.info or d.board in FS_SIZE}):
            try:
                find_firmware(board, self.args.firmware)
            except Stop as e:
                say("%s: %s%s" % (board, str(e)[0].lower(), str(e)[1:]))

    def look_job(self, ip):
        self.tell("Обращаюсь к %s…" % ip)
        device = look(ip, self.args.logins)
        if device:
            self.post(self.put, device)
            self.tell("Устройство %s добавлено" % ip if device.board else "Пароль не подошёл")
            self.explain([device])
        else:
            self.tell("%s не отвечает" % ip)
            say("%s: %s" % (ip, SILENT))

    # --- обновление ----------------------------------------------------------
    def update(self):
        web_files.cache_clear()  # пока окно открыто, файлы проекта могли измениться
        disabled_elements.cache_clear()
        self.halt, self.fixed = False, True
        self.work(self.update_job, [self.devices[row] for row in self.table.get_children() if row in self.checked])

    def update_job(self, devices):
        ready, failed = [], []
        for device in devices:  # все вопросы задаём до начала, чтобы потом можно было отойти от компьютера
            self.tell("Проверяю %s…" % title(device))
            self.post(self.mark, device, "проверяю…", "busy")
            trouble = update_one(lambda: ready.append(self.prepare(device)))
            if trouble:
                failed.append((device, trouble))
                self.post(self.mark, device, "не обновлено", "bad")
        skipped, ready = [u.device for u in ready if not u.agreed], [u for u in ready if u.agreed]
        for device in skipped:
            self.post(self.put, device)
        if failed:
            self.post(self.dialog, self.box.showwarning, "\n\n".join("%s обновить нельзя. %s" % (title(d), text) for d, text in failed))
        if not all(u.was_new for u in ready):
            Server().close()  # если брандмауэр Windows спросит про доступ, то сейчас, а не посреди обновления
        if not ready or not self.ask(self.summary(ready), "question"):
            for update in ready:
                self.post(self.put, update.device)
            return self.tell("Ничего не изменено")

        for update in ready:
            self.post(self.mark, update.device, "ждёт очереди", "busy")
        done, trouble = [], ""
        for number, update in enumerate(ready):
            if self.halt or trouble:
                self.post(self.put, update.device)
                continue
            device = self.updating = update.device
            self.post(self.show_halt, number + 1 < len(ready))
            self.tell("Обновляю %s%s. Не отключайте питание" % (title(device), ", %d из %d" % (number + 1, len(ready)) if len(ready) > 1 else ""))
            self.post(self.mark, device, "обновляется…", "busy")
            trouble = update_one(update.run)
            if trouble:
                self.post(self.mark, device, "не обновлено", "bad")
            else:
                done.append(update)
                self.post(self.put, device)
        self.post(self.show_halt, False)

        report = ["Обновлено: " + names(u.device for u in done)] if done else []
        report += ["%s: %s%s" % (title(u.device), u.note[0].lower(), u.note[1:]) for u in done if u.note]
        rest = [u.device for u in ready if u not in done and u.device is not self.updating]
        if trouble:
            report.append("%s не обновлено. %s" % (title(self.updating), trouble))
        if rest:
            report.append("Не тронуты: " + names(rest))
        self.tell("Готово, обновлено: %d" % len(done) if not trouble else "Обновление остановлено")
        self.post(self.dialog, self.box.showerror if trouble else self.box.showinfo, "\n\n".join(report))

    def prepare(self, device):
        say("Проверяю %s, %s" % (title(device), device.ip))
        known = device.id
        if not device.connect():  # с тех пор, как его нашли, всё могло измениться
            raise Stop(SILENT)
        if known and device.id and device.id != known:
            raise Stop("По адресу %s теперь другое устройство, %s. Нажмите «Найти устройства»" % (device.ip, title(device)))
        device.id = device.id or known
        update = Update(device, self.args)
        update.agreed = all(self.ask("%s. %s\n\nОбновить всё равно?" % (title(device), question)) for question in update.questions())
        return update

    def summary(self, updates):
        """Последний вопрос перед началом"""
        text, quick = "Обновить %s?\n" % count(len(updates), "устройство", "устройства", "устройств"), True
        for u in updates:
            where = os.path.relpath(u.firmware.path, ROOT) if os.path.splitdrive(u.firmware.path)[0].lower() == os.path.splitdrive(ROOT)[0].lower() else u.firmware.path
            what = "%s → сборка от %s (%s)" % (u.device.version, u.firmware.time.strftime("%d.%m.%Y %H:%M"), where)
            if u.resumed:
                what = "закончить прошлое обновление"
            elif u.installed():
                what = "только файлы интерфейса"
            quick = quick and what == "только файлы интерфейса"
            text += "\n%s%s: %s" % (title(u.device), " (%s)" % u.device.ip if u.device.name else "", what)
        if not quick:
            text += "\n\nОбновление обычно занимает 2–4 минуты на устройство. В это время сценарии не выполняются, а реле до перезагрузки остаются в том же положении. Отопление, полив и насосы лучше заранее выключить."
        text += "\n\nНе отключайте питание устройств и компьютера."
        weak = [u.device for u in updates if u.device.wifi in (WIFI["2"], WIFI["3"])]
        if weak:
            text += "\n\nСлабый Wi-Fi: %s. Обновление может пройти не с первой попытки, программа повторит его сама." % names(weak)
        if not all(u.was_new for u in updates):
            text += "\n\nЕсли Windows спросит про Python, разрешите доступ: иначе устройство не сможет забрать прошивку с этого компьютера."
        if not glob.glob(os.path.join(glob.escape(BACKUPS), "*", "")):
            text += "\n\nЭто первое обновление. Начните с одного устройства, до которого легко добраться с проводом."
        return text

    def show_halt(self, on):
        if on:
            self.halt_button.configure(state="normal")
            self.halt_button.pack(side="left", padx=(2 * self.em, 0), before=self.status)
        else:
            self.halt_button.pack_forget()

    def stop(self):
        self.halt = True
        self.halt_button.configure(state="disabled")
        self.tell("Закончу с %s и остановлюсь" % title(self.updating))

    # --- меню и закрытие -----------------------------------------------------
    def explain_light(self):
        self.tell("На время обновления уберу с устройства конфигурацию, потом верну из копии" if self.light.get() else "")

    def choose_firmware(self):
        path = self.ask_file(parent=self.root, title="Файл прошивки", initialdir=READY if os.path.isdir(READY) else ROOT, filetypes=[("Прошивка", "*.bin")])
        if path:
            self.use_firmware(path)

    def use_firmware(self, path):
        self.args.firmware = path
        for device in list(self.devices.values()):
            self.put(device)
        self.tell("Прошивка: " + os.path.basename(path) if path else "Беру самую новую сборку для каждой платы")

    def close(self):
        if self.updating and not self.dialog(self.box.askyesno, "Идёт обновление %s. Если закрыть программу сейчас, устройство может остаться без части файлов и не вернуться в сеть.\n\nВсё равно закрыть?" % title(self.updating),
                                             icon="warning", default="no"):
            return
        self.root.destroy()
        os._exit(0)  # рабочий поток может ещё ждать ответа устройства


def open_path(path):
    os.makedirs(BACKUPS, exist_ok=True)
    if os.name == "nt":
        os.startfile(path)
    else:
        webbrowser.open("file://" + path)


def open_window(args):
    try:
        import tkinter
    except ImportError:  # в Python, который ставит PlatformIO, его нет. Ищем на компьютере обычный
        try:
            if os.name == "nt" and subprocess.run(["py", "-3", "-c", "import tkinter"], capture_output=True).returncode == 0:
                subprocess.Popen(["pyw", "-3", os.path.abspath(__file__)] + sys.argv[1:])
                return 0
        except OSError:
            pass
        say("Для окна нужен Python 3 с сайта python.org, а в Linux ещё и пакет python3-tk. Без окна: UpdateDevices.py list")
        return 1
    if os.name == "nt":
        opened = ctypes.windll.user32.FindWindowW(None, TITLE)
        if opened:  # программу запустили второй раз
            ctypes.windll.user32.ShowWindow(opened, 9)
            ctypes.windll.user32.SetForegroundWindow(opened)
            return 0
    Window(args).root.mainloop()
    return 0


def main():
    parser = argparse.ArgumentParser(description="Обновление устройств IoT Manager по Wi-Fi. Без параметров открывается окно")
    parser.add_argument("targets", nargs="*", help="list - показать устройства, all - обновить все, или адреса устройств")
    parser.add_argument("--user", default="")
    parser.add_argument("--password", default="")
    parser.add_argument("--firmware", default="")
    parser.add_argument("--net", default="")
    parser.add_argument("--light", action="store_true")
    parser.add_argument("--force", action="store_true")
    parser.add_argument("--yes", action="store_true")
    args = parser.parse_args()

    args.logins = known_logins(args)

    if not args.targets:
        return open_window(args)
    if args.targets in (["list"], ["all"]):
        devices = scan(args)
        if not devices:
            say("Устройств не нашлось. Если они в другой подсети, укажите её: --net 192.168.2")
            return 1
        table(devices, args)
        devices = [d for d in devices if d.board and plan(d, args)[0]]
        if not devices:
            say("\nОбновлять нечего")
            return 0
        if args.targets == ["list"]:
            say("\nОбновить одно: UpdateDevices.py %s\nОбновить все по одному: UpdateDevices.py all" % devices[0].ip)
            return 0
        if not args.yes and not agree("\nОбновить их по одному? Каждое 2-4 минуты не выполняет сценарии и перезагружается"):
            return 0
    else:
        devices = []
        for ip in args.targets:
            device = look(ip, args.logins)
            if not device or not device.board:
                say("%s: %s" % (ip, device.name if device else SILENT))
                return 1
            devices.append(device)

    for number, device in enumerate(devices):
        trouble = update_one(lambda: Update(device, args).run())
        if trouble:
            if number + 1 < len(devices):
                say("  Остальные устройства не тронуты: " + ", ".join(d.ip for d in devices[number + 1:]))
            return 1
    return 0


if __name__ == "__main__":
    if sys.stdout:  # pythonw работает без терминала
        sys.stdout.reconfigure(errors="replace")  # необычный символ в имени устройства не должен прервать обновление
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        say("\nПрервано. Если устройство было в процессе обновления, повторите его: программа продолжит с того же места")
        sys.exit(1)
    except Exception:
        if not sys.stdout:  # окно не открылось, а терминала, где видна причина, нет
            ctypes.windll.user32.MessageBoxW(None, traceback.format_exc(), TITLE, 16)
        raise
