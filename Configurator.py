#!/usr/bin/env python3
"""Configurator.py - выбор платы и модулей и сборка прошивки. Открывать VS Code для этого не нужно.

Запустите двойным щелчком Configurator.bat. В Linux и macOS: python3 Configurator.py

Выберите плату, отметьте модули и нажмите «Собрать прошивку». Готовый файл появится в папке firmware/<плата>,
оттуда его берёт UpdateDevices.py - программа обновления устройств по Wi-Fi.

Кнопка «Прошить по проводу…» собирает прошивку и записывает её в плату, подключённую по USB. Для новой платы
вместе с ней записываются файлы из папки data_svelte: интерфейс, настройки и конфигурация.

Кнопка «Папка для флешки…» складывает в одну папку готовые прошивки и программу обновления, чтобы обновлять
устройства с другого компьютера. Настроек и паролей в этой папке нет.

Модули ищутся сами по файлам src/modules/*/*/modinfo.json. Файлы проекта создаёт PrepareProject.py, прошивку собирает
PlatformIO, он ставится вместе с расширением PlatformIO IDE для VS Code.
"""
import collections
import ctypes
import json
import os
import queue
import re
import shutil
import signal
import subprocess
import sys
import threading
import time
import tkinter as tk
import tkinter.font
import traceback
from pathlib import Path
from tkinter import filedialog, messagebox, ttk

BASE = Path(__file__).resolve().parent
PROFILE = BASE / "myProfile.json"
MODULES = BASE / "src" / "modules"
GENERATOR = BASE / "PrepareProject.py"
UPDATER = BASE / "UpdateDevices.py"
WEB = BASE / "data_svelte"
READY = BASE / "firmware"  # готовые прошивки: firmware/<плата>/firmware.bin, прежние лежат рядом в папке old
LOG = READY / "log.txt"    # всё, что напечатал PlatformIO при последней сборке
# Рабочая папка сборки, своя у каждой платы. Общую папку .pio/build PlatformIO очищает при каждой смене платы,
# и в неё же пишет VS Code, когда замечает, что проект изменился
WORK = BASE / ".pio" / "configurator"

TITLE = "Сборка прошивки IoT Manager"
TITLES = {"virtual_elments": "Виртуальные", "sensors": "Датчики",
          "executive_devices": "Исполнители", "screens": "Экраны"}
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)  # иначе каждая запущенная программа открывала бы чёрное окно
KEYS = {65: "<<SelectAll>>", 67: "<<Copy>>", 86: "<<Paste>>", 88: "<<Cut>>"}  # клавиши A, C, V, X

TOO_BIG = "Прошивка не помещается в память этой платы. Снимите отметки с модулей, которыми не пользуетесь."
OFFLINE = "Не удалось скачать библиотеки. Проверьте интернет и повторите сборку."
REASONS = (("greater than maximum allowed", TOO_BIG), ("overflowed by", TOO_BIG), ("will not fit in region", TOO_BIG),
           ("InternetConnectionError", OFFLINE), ("HTTPClientError", OFFLINE), ("ConnectionError", OFFLINE),
           ("No space left on device", "На диске компьютера кончилось место."))


# Что не так при прошивке по проводу. {port} заменяется именем порта
BUSY = ("Порт {port} занят другой программой. Закройте монитор порта в VS Code, Arduino IDE "
        "или другую программу, которая с ним работает, и попробуйте снова.")
GONE = "Порта {port} больше нет. Подключите плату и в окне прошивки нажмите «Обновить список»."
SILENT = ("Плата не отвечает. Проверьте, что кабель USB передаёт данные, а не только заряжает. Если не поможет: "
          "держите на плате кнопку FLASH (BOOT), нажмите и отпустите RESET, отпустите FLASH и прошейте снова.")
WIRE_REASONS = (("PermissionError", BUSY), ("Access is denied", BUSY), ("Отказано в доступе", BUSY),
                ("FileNotFoundError", GONE), ("cannot find the file", GONE), ("не удается найти", GONE),
                ("Failed to connect", SILENT), ("Timed out waiting for packet", SILENT), ("Wrong boot mode", SILENT))


# Папка для обновления с другого компьютера
CARRY = "IoTManager-update"
PRIVATE = {"settings.json", "config.json", "layout.json", "scenario.txt", "values.json", "ota.json", "dev_conf.txt"}  # на платы они не загружаются
CARRY_HELP = """Обновление устройств IoT Manager с любого компьютера

Компьютер должен быть в одной сети с устройствами.

1. Установите Python 3 с сайта python.org, если его ещё нет.
2. Скопируйте эту папку на компьютер и откройте в ней UpdateDevices.bat. В Linux и macOS: python3 UpdateDevices.py
3. Отметьте устройства и нажмите «Обновить отмеченные». Если Windows спросит про доступ к сети, разрешите его.

На время обновления выключите отопление, полив и насосы. Питание устройства не выключайте.
Если программа пишет, что в прошивке нет нужных модулей, отвечайте «Нет». Соберите прошивку с этими модулями
в Configurator.bat на основном компьютере и создайте эту папку заново.

С телефона, если на устройстве уже новая прошивка: откройте http://IP-устройства/update и выберите firmware.bin
из папки firmware, из папки с названием платы этого устройства.

Паролей в этой папке сначала нет. После обновления рядом появится папка device_backups с копиями устройств,
в них есть пароль Wi-Fi. Не отдавайте её посторонним и не удаляйте, пока не убедитесь, что всё работает.

Готовые прошивки:
"""


class Trouble(Exception):
    """Прошивка не собрана, текст для пользователя"""


def scan_modules(profile):
    """Обновить список модулей, сохранив галочки. Вернуть (новые, пропавшие, ошибки)."""
    if not MODULES.is_dir():
        return [], [], [f"нет папки {MODULES}, список модулей не менялся"]

    old = {m["path"]: (section, m["active"])
           for section, items in profile.get("modules", {}).items() for m in items}
    found = {section: [] for section in profile.get("modules", {})}
    seen, new, errors = set(), [], []

    for info in sorted(MODULES.rglob("modinfo.json"), key=lambda p: str(p).lower()):
        path = info.parent.relative_to(BASE).as_posix()
        seen.add(path)
        try:
            data = json.loads(info.read_text(encoding="utf-8-sig"))
            section, default = data["menuSection"], data["defActive"]
        except (OSError, ValueError, KeyError) as e:
            errors.append(f"{path}/modinfo.json: {e!r}")
            if path not in old:
                continue
            section, default = old[path]
        if path not in old:
            new.append(path)
        active = old[path][1] if path in old else default
        found.setdefault(section, []).append({"path": path, "active": active})

    profile["modules"] = {s: items for s, items in found.items() if items}
    return new, sorted(set(old) - seen), errors


def convert(text, original):
    """Вернуть значению из поля ввода тот тип, который был в профиле."""
    if isinstance(original, bool):
        value = text.strip().lower()
        if value not in ("true", "false", "1", "0"):
            raise ValueError("нужно true или false")
        return value in ("true", "1")
    if isinstance(original, int):
        return int(text.strip())
    if isinstance(original, float):
        return float(text.strip().replace(",", "."))
    return text


def left_out(profile, board):
    """Отмеченные модули, которые не умеют работать на этой плате. Правило то же, что в PrepareProject.py."""
    kind = "esp32*" if "esp32" in board else "bk72*" if "bk72" in board else "esp82*"
    names = []
    for module in (m for modules in profile["modules"].values() for m in modules if m["active"]):
        libs = json.loads((BASE / module["path"] / "modinfo.json").read_text(encoding="utf-8-sig"))["usedLibs"]
        if ("exclude" in libs[board]) if board in libs else kind not in libs:
            names.append(module["path"].split("/")[-1])
    return names


def find_pio():
    """PlatformIO, который поставило расширение VS Code. Если в имени пользователя есть русские буквы, он лежит в корне диска."""
    homes = [os.environ.get("PLATFORMIO_CORE_DIR"), Path.home() / ".platformio", Path(Path.home().anchor) / ".platformio"]
    for home in filter(None, homes):
        for path in (Path(home) / "penv" / "Scripts" / "pio.exe", Path(home) / "penv" / "bin" / "pio"):
            if path.is_file():
                return str(path)
    return shutil.which("pio")


def find_esptool(pio, board):
    """Python из PlatformIO и esptool.py из его пакетов: им проверяем, какая плата подключена.
    Для ESP8266 берём ту версию, которой прошивает платформа espressif8266, для остальных самую новую."""
    python = Path(pio).with_name("python.exe" if os.name == "nt" else "python")
    found = []
    for tool in Path(pio).resolve().parents[2].glob("packages/tool-esptoolpy*/esptool.py"):
        try:
            version = json.loads((tool.parent / "package.json").read_text(encoding="utf-8"))["version"]
            found.append((tuple(int(n) for n in version.split(".")), tool))
        except (OSError, ValueError, KeyError):
            continue
    if not found or not python.is_file():
        return None
    if board.startswith(("esp8266", "esp8285")):
        found = [f for f in found if f[0][:2] == (1, 30000)] or found
    return [str(python), str(max(found)[1])]


def serial_ports(pio):
    """USB-порты: [(порт, описание)]. Порты Bluetooth и прочие без USB пропускаем"""
    try:
        done = subprocess.run([pio, "device", "list", "--json-output"], capture_output=True, encoding="utf-8",
                              errors="replace", timeout=60, creationflags=NO_WINDOW)
        ports = json.loads(done.stdout)
    except (OSError, ValueError, subprocess.SubprocessError):
        return []
    found = []
    for port in ports:
        if "VID:PID" in port.get("hwid", ""):
            name = port["port"]
            found.append((name, re.sub(r"\s*\(%s\)$" % re.escape(name), "", port.get("description", ""))))
    return found


def wire_reason(lines, port):
    """Понятная причина, почему не удалось прошить по проводу"""
    text = "\n".join(lines)
    for key, reason in WIRE_REASONS:
        if key in text:
            return reason.format(port=port)
    errors = [line for line in lines if re.search(r"\berror\b|fatal", line, re.I)]
    return "Не удалось прошить.\n\n" + "\n".join(errors[-3:] or lines[-4:])


def replace(temp, target):
    """Заменить файл готовым. Прежний в эту секунду может читать программа обновления."""
    for attempt in range(30):
        try:
            return os.replace(temp, target)
        except PermissionError:
            if attempt == 29:
                raise
            time.sleep(0.1)


def open_path(path):
    if os.name == "nt":
        os.startfile(path)
    else:
        subprocess.Popen(["open" if sys.platform == "darwin" else "xdg-open", str(path)])


def changed(path):
    """Когда последний раз менялся файл или что-нибудь в папке"""
    if not path.is_dir():
        return path.stat().st_mtime
    return max((changed(entry) for entry in os.scandir(path)), default=0)


def date(seconds, form="%d.%m.%Y %H:%M"):
    return time.strftime(form, time.localtime(seconds))


class App:
    """Окно. Собирает прошивку отдельный поток, иначе окно на это время зависало бы. Менять окно он не может,
    поэтому оставляет задания в очереди."""

    def __init__(self, root):
        self.root = root
        root.title(TITLE)
        root.protocol("WM_DELETE_WINDOW", self.close)
        if os.name == "nt":
            root.bind_all("<Control-KeyPress>", self.hotkey)
        root.report_callback_exception = lambda *error: self.log("Ошибка в программе:\n" + "".join(traceback.format_exception(*error)))
        try:
            root.iconbitmap(default=str(WEB / "favicon.ico"))
        except tk.TclError:
            pass

        self.profile = json.loads(PROFILE.read_text(encoding="utf-8-sig"))
        self.new, removed, errors = scan_modules(self.profile)
        self.setting_vars, self.module_vars = {}, {}
        self.tasks = queue.Queue()
        self.process = None   # запущенная программа: PrepareProject.py или PlatformIO
        self.port = ""        # порт, на котором прошивали в последний раз
        self.busy = False     # рабочий поток занят
        self.stopped = False  # сборку остановили кнопкой
        self.stage, self.started, self.result = "", 0, ""  # что происходит сейчас, с какого времени и чем кончилось

        font = tkinter.font.nametofont("TkDefaultFont")
        em = font.measure("0")  # размеры считаем в буквах, они растут вместе с масштабом экрана
        bold = font.copy()
        bold.configure(weight="bold")
        ttk.Style().configure("Main.TButton", font=bold)
        root.bold = bold  # без ссылки шрифт пропадёт

        top = ttk.Frame(root, padding=em)
        top.pack(fill="x")
        ttk.Label(top, text="Плата:").pack(side="left")
        platformio = self.profile["projectProp"]["platformio"]
        self.board = tk.StringVar(value=platformio["default_envs"])
        self.boards = ttk.Combobox(top, textvariable=self.board, state="readonly", width=18,
                                   values=[e["name"] for e in platformio.get("envs", [])])
        self.boards.pack(side="left", padx=em)
        self.boards.bind("<<ComboboxSelected>>", lambda event: self.refresh())
        self.boards.bind("<MouseWheel>", lambda event: "break")  # плату не должно менять случайное движение колёсика
        self.more = ttk.Menubutton(top, text="Дополнительно")
        self.more.pack(side="right")
        self.ready = ttk.Label(top)  # размещаем после кнопки: если места мало, обрежется эта подпись
        self.ready.pack(side="left", padx=em)

        menu = tk.Menu(self.more, tearoff=False)
        menu.add_command(label="Добавить модуль из папки…", command=self.add_module)
        menu.add_command(label="Обновить список модулей", command=self.rescan)
        menu.add_separator()
        menu.add_command(label="Только сохранить", command=self.save)
        menu.add_command(label="Сохранить и подготовить проект для VS Code", command=self.prepare)
        menu.add_separator()
        menu.add_command(label="Открыть папку с прошивками", command=self.open_ready)
        menu.add_command(label="Открыть журнал сборки", command=self.open_log)
        self.more["menu"] = menu

        # нижние панели размещаем раньше вкладок: если окно уменьшить, сожмутся они, а не кнопки
        frame = ttk.Frame(root, padding=(em, 0, em, em))
        frame.pack(side="bottom", fill="x")
        self.log_box = tk.Text(frame, height=10, wrap="word", state="disabled", font=font, relief="solid",
                               borderwidth=1, padx=em, pady=em // 2)
        bar = ttk.Scrollbar(frame, command=self.log_box.yview)
        bar.pack(side="right", fill="y")
        self.log_box.configure(yscrollcommand=bar.set)
        self.log_box.pack(side="left", fill="both", expand=True)

        state = ttk.Frame(root, padding=(em, 0, em, em // 2))  # своя строка: рядом с кнопками подпись не помещается
        state.pack(side="bottom", fill="x")
        self.progress = ttk.Progressbar(state, mode="indeterminate", length=16 * em)
        self.status = ttk.Label(state)
        self.status.pack(side="left")

        bottom = ttk.Frame(root, padding=em)
        bottom.pack(side="bottom", fill="x")
        self.build_button = ttk.Button(bottom, text="Собрать прошивку", style="Main.TButton", width=22, command=self.build)
        self.build_button.pack(side="left")
        self.update_button = ttk.Button(bottom, text="Обновить устройства по Wi-Fi…", command=self.open_updater)
        self.update_button.pack(side="left", padx=em)
        self.wire_button = ttk.Button(bottom, text="Прошить по проводу…", command=self.wire)
        self.wire_button.pack(side="left")
        self.carry_button = ttk.Button(bottom, text="Папка для флешки…", command=self.carry)
        self.carry_button.pack(side="left", padx=(em, 0))

        self.notebook = ttk.Notebook(root)
        self.notebook.pack(fill="both", expand=True, padx=em)
        self.build_tabs()
        self.notebook.select(1 if self.module_vars else 0)  # сначала модули: настройки нужны только новой плате

        root.geometry("%dx%d" % (110 * em, 108 * em))
        root.minsize(110 * em, 72 * em)
        self.log("Выберите плату, отметьте модули и нажмите «Собрать прошивку».")
        self.report(self.new, removed, errors)
        self.refresh()
        self.poll()

    # --- окно --------------------------------------------------------------
    def post(self, task, *values):
        self.tasks.put((task, values))

    def poll(self):
        try:
            for _ in range(self.tasks.qsize()):
                task, values = self.tasks.get()
                task(*values)
            if self.busy:
                self.status.configure(text="%s… %d:%02d" % (self.stage, *divmod(int(time.monotonic() - self.started), 60)))
        finally:
            self.root.after(100, self.poll)

    def log(self, text):
        self.log_box.configure(state="normal")
        self.log_box.insert("end", text.rstrip() + "\n")
        self.log_box.configure(state="disabled")
        self.log_box.see("end")

    def say(self, text):
        """То же, что log, но из рабочего потока"""
        self.post(self.log, text)

    def report(self, new, removed, errors):
        for path in new:
            self.log("Новый модуль: " + path)
        for path in removed:
            self.log("Модуля больше нет в проекте: " + path)
        for text in errors:
            self.log("ОШИБКА: " + text)

    def hotkey(self, event):
        """В русской раскладке Tk сам не узнаёт Ctrl+C и Ctrl+V: ему приходит русская буква"""
        if event.keycode in KEYS and event.keysym.lower() not in ("a", "c", "v", "x"):
            event.widget.event_generate(KEYS[event.keycode])

    def refresh(self):
        """Привести кнопки и подписи в соответствие с тем, что сейчас можно делать"""
        for widget in (self.more, self.update_button, self.wire_button, self.carry_button):
            widget.configure(state="disabled" if self.busy else "normal")
        self.boards.configure(state="disabled" if self.busy else "readonly")
        self.build_button.configure(text="Остановить" if self.busy else "Собрать прошивку")
        self.ready.configure(text=self.describe())

    def describe(self):
        """Есть ли готовая прошивка для выбранной платы и не устарела ли она"""
        folder = READY / self.board.get()
        try:
            built = (folder / "firmware.bin").stat().st_mtime
        except OSError:
            return "Готовой прошивки для неё ещё нет"
        text, ticked = "Прошивка от " + date(built), {path for path, var in self.module_vars.items() if var.get()}
        try:
            modules = json.loads((folder / "flashProfile.json").read_text(encoding="utf-8-sig"))["modules"]
            if ticked != {m["path"] for items in modules.values() for m in items if m["active"]}:
                return text + ", модули в ней другие"
        except (OSError, ValueError, KeyError):
            pass
        return text + (", код с тех пор изменился" if self.outdated(built, ticked) else "")

    @staticmethod
    def outdated(built, modules):
        """Менялся ли после сборки код ядра или этих модулей"""
        code = [BASE / "include", BASE / "lib", *(p for p in (BASE / "src").iterdir() if p != MODULES), *(BASE / path for path in modules)]
        return any(changed(path) > built for path in code if path.exists())

    def add_tab(self, title):
        outer = ttk.Frame(self.notebook)
        self.notebook.add(outer, text=title)
        canvas = tk.Canvas(outer, highlightthickness=0)
        bar = ttk.Scrollbar(outer, orient="vertical", command=canvas.yview)
        inner = ttk.Frame(canvas, padding=8)
        window = canvas.create_window((0, 0), window=inner, anchor="nw")
        inner.bind("<Configure>", lambda e: canvas.configure(scrollregion=canvas.bbox("all")))
        canvas.bind("<Configure>", lambda e: canvas.itemconfigure(window, width=e.width))
        canvas.configure(yscrollcommand=bar.set)
        canvas.pack(side="left", fill="both", expand=True)
        bar.pack(side="right", fill="y")

        def wheel(event):
            if inner.winfo_reqheight() > canvas.winfo_height():
                canvas.yview_scroll(-1 if event.delta > 0 else 1, "units")

        outer.bind("<Enter>", lambda e: canvas.bind_all("<MouseWheel>", wheel))
        return inner

    def build_tabs(self):
        for tab in self.notebook.tabs():
            self.root.nametowidget(tab).destroy()
        self.setting_vars, self.module_vars = {}, {}

        frame = self.add_tab("Настройки")
        frame.columnconfigure(1, weight=1)
        ttk.Label(frame, text="Эти настройки попадут только на новую плату, когда файлы загружают в неё по проводу.\n"
                              "У работающих устройств настройки останутся прежними.").grid(row=0, column=0, columnspan=2, sticky="w", pady=(0, 8))
        for row, (key, value) in enumerate(self.profile["iotmSettings"].items(), 1):
            text = str(value).lower() if isinstance(value, bool) else str(value)
            var = tk.StringVar(value=text)
            self.setting_vars[key] = var
            ttk.Label(frame, text=key).grid(row=row, column=0, sticky="w", padx=(0, 12))
            ttk.Entry(frame, textvariable=var).grid(row=row, column=1, sticky="ew", pady=1)

        for section, modules in self.profile["modules"].items():
            frame = self.add_tab(TITLES.get(section, section))
            for i, module in enumerate(modules):
                path = module["path"]
                var = tk.BooleanVar(value=module["active"])
                self.module_vars[path] = var
                mark = "   (новый)" if path in self.new else ""
                ttk.Checkbutton(frame, text=path.split("/")[-1] + mark, variable=var, command=self.refresh).grid(
                    row=i // 3, column=i % 3, sticky="w", padx=8, pady=2)

    # --- профиль и список модулей --------------------------------------------
    def collect(self):
        """Перенести значения из окна в профиль."""
        settings = self.profile["iotmSettings"]
        values = {}
        for key, var in self.setting_vars.items():
            try:
                values[key] = convert(var.get(), settings[key])
            except ValueError:
                raise ValueError(f"Неверное значение в поле {key}: {var.get()!r}")
        settings.update(values)
        for modules in self.profile["modules"].values():
            for module in modules:
                module["active"] = self.module_vars[module["path"]].get()
        self.profile["projectProp"]["platformio"]["default_envs"] = self.board.get()

    def save(self):
        try:
            self.collect()
            text = json.dumps(self.profile, ensure_ascii=False, indent=4)
            if text != PROFILE.read_text(encoding="utf-8-sig"):  # иначе в .bak попал бы тот же самый профиль
                shutil.copy(PROFILE, str(PROFILE) + ".bak")
                PROFILE.write_text(text, encoding="utf-8")
        except (OSError, ValueError) as e:
            messagebox.showerror("Не сохранено", str(e))
            return False
        self.log("Плата и модули сохранены")
        return True

    def rescan(self):
        try:
            self.collect()
        except ValueError as e:
            messagebox.showerror("Ошибка", str(e))
            return
        new, removed, errors = scan_modules(self.profile)
        self.new = self.new + new
        self.build_tabs()
        self.report(new, removed, errors)
        if not (new or removed or errors):
            self.log("Новых модулей нет")
        self.refresh()

    def add_module(self):
        chosen = filedialog.askdirectory(title="Папка модуля (внутри должен быть modinfo.json)")
        if not chosen:
            return
        source = Path(chosen).resolve()
        if not (source / "modinfo.json").is_file():
            messagebox.showerror("Это не модуль", "В папке нет файла modinfo.json")
            return
        if MODULES not in source.parents:
            try:
                info = json.loads((source / "modinfo.json").read_text(encoding="utf-8-sig"))
                folder = {"virtual_elments": "virtual", "sensors": "sensors",
                          "executive_devices": "exec", "screens": "display"}[info["menuSection"]]
                target = MODULES / folder / source.name
                if target.exists():
                    messagebox.showerror("Уже есть", f"Папка уже существует:\n{target}")
                    return
                shutil.copytree(source, target)
                self.log(f"Модуль скопирован в {target.relative_to(BASE).as_posix()}")
            except (OSError, ValueError, KeyError) as e:
                messagebox.showerror("Не удалось добавить", repr(e))
                return
        self.rescan()

    # --- сборка ------------------------------------------------------------
    def work(self, job, *values, log=LOG):
        """Выполнить job в рабочем потоке"""
        def run():
            try:
                with open(log, "w", encoding="utf-8") as self.file:
                    self.result = job(*values)
            except Trouble as e:
                self.result = "Остановлено" if self.stopped else "Не получилось"
                if not self.stopped:
                    self.say("ОШИБКА. " + str(e).split("\n\n")[0])
                    self.post(self.warn, str(e))
            except Exception as e:
                self.result = "Ошибка в программе"
                self.say("Ошибка в программе:\n" + traceback.format_exc())
                self.post(self.warn, f"Ошибка в программе: {e!r}")
            self.post(self.rest)

        READY.mkdir(exist_ok=True)
        self.busy, self.stopped, self.stage, self.started = True, False, "Готовлю проект", time.monotonic()
        self.progress.pack(side="right")
        self.progress.start(15)
        self.refresh()
        threading.Thread(target=run, daemon=True).start()

    def rest(self):
        self.busy = False
        self.progress.stop()
        self.progress.pack_forget()
        self.status.configure(text=self.result)
        self.refresh()
        self.root.bell()

    def warn(self, text):
        messagebox.showerror(TITLE, text, parent=self.root)

    def run(self, command, watch=lambda line: None, **env):
        """Запустить программу и прочитать всё, что она печатает. Вернуть код завершения."""
        if self.stopped:
            raise Trouble("Сборка остановлена")
        more = {"creationflags": NO_WINDOW} if os.name == "nt" else {"start_new_session": True}
        self.process = subprocess.Popen(command, cwd=BASE, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                        encoding="utf-8", errors="replace",
                                        env={**os.environ, "PYTHONIOENCODING": "utf-8", "PYTHONUNBUFFERED": "1", **env}, **more)
        if self.stopped:  # кнопку нажали, пока программа запускалась
            self.kill()
        for line in self.process.stdout:
            line = re.sub(r"\x1b\[[0-9;]*m", "", line.rstrip())
            self.file.write(line + "\n")
            watch(line)
        code = self.process.wait()
        if self.stopped:
            raise Trouble("Сборка остановлена")
        return code

    def generate(self, board):
        """Подготовить файлы проекта для выбранной платы"""
        lines = []
        if self.run([sys.executable, str(GENERATOR), "-p", PROFILE.name], lines.append):
            raise Trouble("Не удалось подготовить проект:\n" + "\n".join(lines[-3:]))
        lost = left_out(self.profile, board)
        if lost:
            self.say("На этой плате не работают и в прошивку не войдут: " + ", ".join(lost))

    def prepare(self):
        """Для тех, кто собирает в VS Code"""
        if self.save():
            self.work(self.prepare_job, self.board.get())

    def prepare_job(self, board):
        self.generate(board)
        self.say(f"Проект подготовлен для {board}. Теперь его можно собирать и прошивать в VS Code.")
        return "Проект подготовлен"

    def build(self):
        if self.busy:
            self.stop()
        elif self.save():
            self.log(f"\n--- Сборка для {self.board.get()} ---")
            self.work(self.build_job, self.board.get())

    def build_job(self, board):
        pio = find_pio()
        if not pio:
            raise Trouble("Не найден PlatformIO. Установите VS Code и в нём расширение PlatformIO IDE, "
                          "откройте в нём папку проекта и дождитесь конца установки.")
        self.generate(board)
        # список элементов и профиль подходят именно к этой прошивке, поэтому хранятся вместе с ней
        lists = {name: (WEB / name).read_bytes() for name in ("items.json", "flashProfile.json")}
        (WORK / board / board / "src" / "Main.cpp.o").unlink(missing_ok=True)  # в нём дата сборки, она должна быть новой

        steps, sizes = [0], {}
        errors, reasons, last = [], [], collections.deque(maxlen=4)  # строки с ошибками, известные причины и последние строки

        def watch(line):
            word = line.split(" ", 1)[0]
            if word in ("Compiling", "Archiving", "Indexing", "Linking", "Building"):
                steps[0] += 1
                self.stage = f"Собираю, шаг {steps[0]}"
            elif "Manager: Installing " in line:
                self.stage = "Скачиваю библиотеки"
                self.say("Скачиваю " + line.split("Installing ", 1)[1])
            elif word in ("RAM:", "Flash:"):
                sizes[word] = re.search(r"([\d.]+)%", line).group(1)
            elif line and not line.startswith("***") and "Main.cpp.o" not in line:  # эти строки сами ничего не объясняют
                reasons.extend(text for key, text in REASONS if key in line)
                wrong = re.search(r"\berror\b|\w+Error:|\w+Exception:|undefined reference|overflowed by", line, re.I)
                (errors if wrong else last).append(line.strip())

        self.stage = "Запускаю PlatformIO"
        if self.run([pio, "run", "-e", board], watch, PLATFORMIO_BUILD_DIR=str(WORK / board)):
            if not str(BASE).isascii():  # инструменты сборки часто не понимают такие пути и пишут непонятную ошибку
                reasons.insert(0, "В пути к папке проекта есть русские буквы или другие не латинские знаки:\n%s\n"
                                  "PlatformIO с такими путями часто не собирает. Перенесите папку, например, в C:\\iotmanager и соберите снова." % BASE)
            if not reasons:
                self.say("\n".join(errors[:8] or last))
                reasons.append("Прошивка не собрана.\n\n" + "\n".join(errors[:1] or last))
            raise Trouble(reasons[0] + "\n\nВсё, что напечатал PlatformIO: «Дополнительно» → «Открыть журнал сборки».")

        target = self.store(board, WORK / board / board / "firmware.bin", lists)
        self.say("Прошивка занимает %s%% отведённого ей места, переменные – %s%% оперативной памяти" % (sizes.get("Flash:", "?"), sizes.get("RAM:", "?")))
        self.say(f"ГОТОВО. {target.relative_to(BASE)}, {target.stat().st_size // 1024} КБ")
        return "Готово за %d:%02d" % divmod(int(time.monotonic() - self.started), 60)

    def store(self, board, built, lists):
        """Положить прошивку в папку firmware. Прежняя остаётся в old: к ней можно вернуться."""
        if not built.is_file():
            raise Trouble("PlatformIO не сообщил об ошибках, но файла firmware.bin нет. Такую плату эта программа собирать не умеет.")
        folder = READY / board
        target = folder / "firmware.bin"
        (folder / "old").mkdir(parents=True, exist_ok=True)
        if target.is_file():
            shutil.copy2(target, folder / "old" / date(target.stat().st_mtime, "%Y-%m-%d_%H-%M-%S.bin"))
        temp = folder / "new.tmp"
        for name, data in lists.items():
            temp.write_bytes(data)
            replace(temp, folder / name)
        shutil.copy2(built, temp)
        replace(temp, target)
        self.store_map(folder, built.with_suffix(".elf"), target)
        return target

    @staticmethod
    def store_map(folder, elf, target):
        """Сохранить firmware.elf: по нему адреса сбоя из журнала платы переводятся в строки программы.
        Плата может работать и на прежней сборке, поэтому храним пять последних"""
        if not elf.is_file():
            return
        shutil.copy2(elf, folder / "old" / date(target.stat().st_mtime, "%Y-%m-%d_%H-%M-%S.elf"))
        for extra in sorted((folder / "old").glob("*.elf"))[:-5]:
            extra.unlink()

    # --- прошивка по проводу -------------------------------------------------
    def wire(self):
        """Окно: порт и что записывать. Потом сборка и прошивка в рабочем потоке"""
        pio = find_pio()
        if not pio:
            self.warn("Не найден PlatformIO. Установите VS Code и в нём расширение PlatformIO IDE.")
            return
        if not self.save():
            return
        board = self.board.get()
        em = tkinter.font.nametofont("TkDefaultFont").measure("0")
        window = tk.Toplevel(self.root, padx=2 * em, pady=em)
        window.title("Прошить по проводу")
        window.transient(self.root)
        window.resizable(False, False)

        ttk.Label(window, text="Плата: " + board, font=self.root.bold).grid(row=0, column=0, columnspan=3, sticky="w", pady=(0, em))
        ttk.Label(window, text="Порт:").grid(row=1, column=0, sticky="w")
        port = tk.StringVar()
        box = ttk.Combobox(window, textvariable=port, state="readonly", width=52)
        box.grid(row=1, column=1, sticky="we", padx=em)
        note = ttk.Label(window, foreground="#b00020", wraplength=60 * em)
        note.grid(row=2, column=1, columnspan=2, sticky="w")
        found = []

        def scan():
            window.configure(cursor="watch")
            window.update()
            found[:] = serial_ports(pio)
            window.configure(cursor="")
            box["values"] = ["%s  %s" % p for p in found]
            names = [p[0] for p in found]
            box.current(names.index(self.port) if self.port in names else 0) if found else port.set("")
            note.configure(text="" if found else "Плата не найдена. Подключите её кабелем USB. Если подключена, "
                                                  "Windows может не знать её: поставьте драйвер CH340 или CP210x.")
            go.configure(state="normal" if found else "disabled")

        ttk.Button(window, text="Обновить список", command=scan).grid(row=1, column=2)
        files = tk.BooleanVar(value=True)
        texts = ((True, "Новая плата: прошивка и файлы интерфейса",
                  "Всё, что было на плате, стирается. Записываются интерфейс, настройки и конфигурация из папки "
                  "data_svelte, в том числе ваша сеть Wi-Fi."),
                 (False, "Только прошивка",
                  "Настройки, конфигурация, сценарии и интерфейс на плате остаются прежними."))
        for row, (value, title, tip) in enumerate(texts, 3):
            choice = ttk.Frame(window)
            choice.grid(row=row, column=0, columnspan=3, sticky="w", pady=(em, 0))
            ttk.Radiobutton(choice, text=title, variable=files, value=value).pack(anchor="w")
            ttk.Label(choice, text=tip, foreground="#666", wraplength=70 * em).pack(anchor="w", padx=(3 * em, 0))

        def start():
            if not found:
                return
            name = found[box.current()][0]
            if files.get() and not messagebox.askyesno(
                    "Прошить по проводу", "Всё, что сейчас записано на плате на %s, будет стёрто: настройки, "
                    "конфигурация и сценарии.\n\nПрошить?" % name, icon="warning", parent=window):
                return
            self.port = name
            window.destroy()
            self.log(f"\n--- Прошивка по проводу: {board}, порт {name} ---")
            self.work(self.wire_job, board, name, files.get())

        buttons = ttk.Frame(window)
        buttons.grid(row=5, column=0, columnspan=3, sticky="e", pady=(2 * em, 0))
        go = ttk.Button(buttons, text="Прошить", style="Main.TButton", command=start)
        go.pack(side="left", padx=em)
        ttk.Button(buttons, text="Отмена", command=window.destroy).pack(side="left")
        window.bind("<Escape>", lambda event: window.destroy())
        window.after(10, scan)
        window.update_idletasks()
        try:
            window.grab_set()  # пока окно открыто, главное не нажимается
        except tk.TclError:
            pass

    def wire_job(self, board, port, files):
        pio = find_pio()
        self.check_chip(pio, board, port)  # до сборки: если плата не та или порт занят, ждать сборку незачем
        self.build_job(board)
        self.upload(pio, board, port, "upload", "Записываю прошивку", "Прошивка записана")
        if files:
            self.upload(pio, board, port, "uploadfs", "Записываю файлы интерфейса", "Файлы интерфейса записаны")
        self.say("ПРОШИТО. Нажмите на плате RESET или отключите и включите питание: без этого обновление по Wi-Fi не начнётся.")
        if files:
            try:
                settings = json.loads((WEB / "settings.json").read_text(encoding="utf-8-sig"))
            except (OSError, ValueError):
                settings = {}
            if settings.get("routerssid"):
                self.say("Плата подключится к сети Wi-Fi «%s». Её имя «%s»: если так уже зовут другую плату, "
                         "смените имя в разделе «Системные»." % (settings["routerssid"], settings.get("name", "")))
            else:
                self.say("Плата создаст точку доступа Wi-Fi. Подключитесь к ней, откройте http://192.168.4.1 "
                         "и укажите свою сеть в разделе «Подключение».")
        return "Прошито за %d:%02d" % divmod(int(time.monotonic() - self.started), 60)

    def check_chip(self, pio, board, port):
        """Подключена ли плата и подходит ли ей сборка. Ничего не записывает"""
        tool = find_esptool(pio, board) if board.startswith("esp") else None
        if not tool:
            return
        self.stage = "Проверяю плату"
        lines = []
        if self.run(tool + ["--port", port, "flash_id"], lines.append):
            raise Trouble(wire_reason(lines, port))
        text = "\n".join(lines)
        chip = re.search(r"Chip is (\S+)", text)
        size = re.search(r"Detected flash size: (\d+)MB", text)
        chip, size = chip.group(1) if chip else "", int(size.group(1)) if size else 0
        self.say("На порту %s плата %s, память %s" % (port, chip or "?", "%d МБ" % size if size else "не определилась"))
        family = "ESP8266" if board.startswith(("esp8266", "esp8285")) else "ESP32"
        if chip and (("ESP32" in chip) != (family == "ESP32")):
            raise Trouble(f"Подключена плата {chip}, а выбрана сборка {board}. Выберите вверху окна подходящую плату.")
        need = re.search(r"_(\d+)mb", board)
        if size and need and size < int(need.group(1)):
            raise Trouble(f"На плате память {size} МБ, а сборка {board} рассчитана на {need.group(1)} МБ. "
                          f"Выберите вверху окна сборку на {size} МБ и прошейте снова.")
        if size and need and size > int(need.group(1)):
            self.say(f"Сборка рассчитана на {need.group(1)} МБ, остальная память платы не будет использоваться.")

    def upload(self, pio, board, port, target, stage, done_text):
        self.stage = stage
        lines = collections.deque(maxlen=40)

        def watch(line):
            lines.append(line)
            done = re.search(r"\((\d+) ?%\)", line)
            if done:
                self.stage = f"{stage}, {done.group(1)} %"

        if self.run([pio, "run", "-e", board, "-t", target, "--upload-port", port], watch, PLATFORMIO_BUILD_DIR=str(WORK / board)):
            raise Trouble(wire_reason(list(lines), port))
        self.say(done_text)

    # --- папка для другого компьютера ------------------------------------------
    def carry(self):
        """Собрать папку, из которой устройства обновляют на компьютере без этого проекта"""
        if not any(READY.glob("*/firmware.bin")):
            self.warn("Готовых прошивок ещё нет. Выберите плату и нажмите «Собрать прошивку».")
            return
        chosen = filedialog.askdirectory(title="Куда положить папку " + CARRY + " (например, флешка)", parent=self.root)
        if not chosen:
            return
        target = Path(chosen).resolve()
        if target.name != CARRY:  # могли выбрать саму папку, сделанную в прошлый раз
            target /= CARRY
        if target == BASE:
            self.warn("Это папка самого проекта. Выберите другое место.")
            return
        self.log("\n--- Папка для флешки ---")
        self.work(self.carry_job, target, log=os.devnull)

    def carry_job(self, target):
        self.stage = "Копирую"
        files = {name: BASE / name for name in ("UpdateDevices.py", "UpdateDevices.bat")}  # путь в папке -> откуда
        for path in WEB.rglob("*"):
            name = path.relative_to(WEB).as_posix()
            if path.is_file() and name not in PRIVATE:
                files["data_svelte/" + name] = path
        for path in MODULES.rglob("modinfo.json"):  # по ним программа обновления узнаёт, какие модули выключены
            files[path.relative_to(BASE).as_posix()] = path
        lines = []
        for path in sorted(READY.glob("*/firmware.bin")):
            board, built = path.parent.name, path.stat().st_mtime
            for name in ("firmware.bin", "items.json", "flashProfile.json"):
                if (path.parent / name).is_file():
                    files[f"firmware/{board}/{name}"] = path.parent / name
            try:
                modules = json.loads((path.parent / "flashProfile.json").read_text(encoding="utf-8-sig"))["modules"]
                active = [m["path"] for items in modules.values() for m in items if m["active"]]
            except (OSError, ValueError, KeyError):
                active = []
            lines.append(f"{board} от {date(built)}")
            self.say(lines[-1] + (". Код с тех пор изменился: лучше собрать её заново" if self.outdated(built, active) else ""))
            lines.append("    модули: " + ", ".join(sorted(path.split("/")[-1] for path in active)))

        temp = target / "new.tmp"
        try:
            target.mkdir(parents=True, exist_ok=True)
            # всё из data_svelte уходит на платы, поэтому лишнее от прошлого раза убираем. device_backups не трогаем
            for folder in ("data_svelte", "firmware"):
                for path in list((target / folder).rglob("*")):
                    if path.is_file() and path.relative_to(target).as_posix() not in files:
                        path.unlink()
            for name, source in files.items():
                if self.stopped:
                    raise Trouble("Копирование остановлено")
                (target / name).parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(source, temp)
                shutil.copystat(source, temp)  # по времени файла программа показывает, когда собрана прошивка
                replace(temp, target / name)
            (target / "Как обновить.txt").write_text(CARRY_HELP + "\n".join(lines) + "\n", encoding="utf-8-sig")
        except OSError as e:
            raise Trouble(f"Не удалось записать папку {target}.\n\n{e.strerror or e}")
        self.say(f"ГОТОВО. {target}\nНа другом компьютере нужен только Python 3. Что делать, написано в файле «Как обновить.txt».")
        self.post(open_path, target)
        return "Папка готова"

    def stop(self):
        self.stopped = True
        self.stage = "Останавливаю"
        self.log("Останавливаю. Прежняя готовая прошивка остаётся на месте." +
                 (" Если плата уже прошивалась, прошейте её снова." if self.stage.startswith("Записыва") else ""))
        self.kill()

    def kill(self):
        """Остановить запущенную программу вместе с компиляторами, которые она запустила"""
        process = self.process
        if not process or process.poll() is not None:
            return
        if os.name == "nt":
            subprocess.run(["taskkill", "/F", "/T", "/PID", str(process.pid)], capture_output=True, creationflags=NO_WINDOW)
        else:
            os.killpg(process.pid, signal.SIGKILL)

    # --- остальное -----------------------------------------------------------
    def open_updater(self):
        """Программа обновления по Wi-Fi. Если она уже открыта, появится её окно"""
        python = Path(sys.executable)
        windowed = python.with_name("pythonw.exe")  # без чёрного окна
        subprocess.Popen([str(windowed if windowed.is_file() else python), str(UPDATER)], cwd=BASE)

    def open_ready(self):
        READY.mkdir(exist_ok=True)
        open_path(READY)

    def open_log(self):
        if LOG.is_file():
            open_path(LOG)
        else:
            self.log("Журнала ещё нет: он появится после первой сборки")

    def close(self):
        if self.busy:
            if not messagebox.askyesno(TITLE, "Идёт сборка. Остановить её и закрыть окно?", icon="warning", default="no", parent=self.root):
                return
            self.stopped = True
            self.kill()
        self.root.destroy()


def main():
    if os.name == "nt":
        opened = ctypes.windll.user32.FindWindowW(None, TITLE)
        if opened:  # программу запустили второй раз
            ctypes.windll.user32.ShowWindow(opened, 9)
            ctypes.windll.user32.SetForegroundWindow(opened)
            return 0
        ctypes.windll.user32.SetProcessDPIAware()  # иначе при масштабе экрана больше 100 % буквы размыты
    root = tk.Tk()
    try:
        App(root)
    except Exception as e:  # терминала может не быть, и другого места увидеть причину нет
        messagebox.showerror("Не удалось открыть проект", f"{PROFILE}\n\n{e!r}")
        return 1
    root.mainloop()
    return 0


if __name__ == "__main__":
    sys.exit(main())
