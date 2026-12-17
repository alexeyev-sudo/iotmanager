# Сборка нового интерфейса: web/*.js и *.css -> <папка>/index.html, <папка>/build/app.js.gz, app.css.gz
# py pack.py [папка] [--only p_a.js,p_b.js]
#   без папки: data_full (оттуда интерфейс берёт сборка прошивки, PrepareProject.py) и data_svelte (оттуда UpdateDevices)
# Порядок: core.js, p_stub.js (заглушки), потом страницы p_*.js по алфавиту: страница заменяет заглушку с тем же id.
# Стили: app.css, потом p_*.css. Метки ?crc в index.html меняются вместе с содержимым: /build/ браузер кэширует на год
import gzip, os, sys, time, zlib, glob

W = os.path.dirname(os.path.abspath(__file__))
args = sys.argv[1:]
only = None
if "--only" in args:
    i = args.index("--only")
    only = [x.strip() for x in args[i + 1].split(",") if x.strip()]
    del args[i:i + 2]
OUTS = [os.path.abspath(args[0])] if args else [os.path.join(os.path.dirname(W), d) for d in ("data_full", "data_svelte")]

def read(n):
    return open(os.path.join(W, n), encoding="utf-8").read()

pages = sorted(os.path.basename(p) for p in glob.glob(os.path.join(W, "p_*.js")) if os.path.basename(p) != "p_stub.js")
if only is not None:
    pages = [p for p in pages if p in only]
styles = sorted(os.path.basename(p) for p in glob.glob(os.path.join(W, "p_*.css")))
if only is not None:
    styles = [s for s in styles if s[:-4] + ".js" in only]
js = "\n".join(read(n) for n in ["core.js", "p_stub.js"] + pages) + "\nIOT.start();\n"
css = "\n".join(read(n) for n in ["app.css"] + styles)
# Версия интерфейса - дата последнего изменения его исходников. Прошивка показывает последнее слово <title>
# в «Системные» → «Веб-интерфейс». От даты сборки не зависит: повторная упаковка без правок даёт те же файлы
SOURCES = ["index.html", "core.js", "p_stub.js", "app.css"] + pages + styles
WEB_DATE = time.strftime("%d.%m.%Y", time.localtime(max(os.path.getmtime(os.path.join(W, n)) for n in SOURCES)))

def put(out, name, text):
    data = text.encode("utf-8")
    gz = gzip.compress(data, 9, mtime=0)
    open(os.path.join(out, "build", name + ".gz"), "wb").write(gz)
    return "%08x" % zlib.crc32(data), len(data), len(gz)

for OUT in OUTS:
    os.makedirs(os.path.join(OUT, "build"), exist_ok=True)
    # Несжатый файл с тем же именем сервер отдал бы вместо свежего .gz
    for n in ("app.js", "app.css"):
        if os.path.isfile(os.path.join(OUT, "build", n)):
            os.remove(os.path.join(OUT, "build", n))
    jh, jn, jg = put(OUT, "app.js", js)
    ch, cn, cg = put(OUT, "app.css", css)
    html = read("index.html").replace("JS_HASH", jh).replace("CSS_HASH", ch).replace("WEB_DATE", WEB_DATE)
    assert "JS_HASH" not in html and "CSS_HASH" not in html and "WEB_DATE" not in html
    open(os.path.join(OUT, "index.html"), "w", encoding="utf-8", newline="\n").write(html)
print("страницы:", ", ".join(pages) or "-")
print("app.js  %d -> %d gz" % (jn, jg))
print("app.css %d -> %d gz" % (cn, cg))
print("->", ", ".join(OUTS))
