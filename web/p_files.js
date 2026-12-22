/* Страница «Файлы»: файлы на флеш-памяти платы, загрузка, правка текстовых файлов */
"use strict";
(function () {
const { $, h, ico, note, ask, word, pj, req, http, allowed, S } = IOT;

function icons() {
  const sp = $("body>svg");
  if (!sp || $("#i-fm-file", sp)) return;
  sp.insertAdjacentHTML("beforeend",
    '<symbol id="i-fm-file" viewBox="0 0 24 24"><path d="M6 3h8l4 4v14H6zM14 3v4h4"/></symbol>' +
    '<symbol id="i-fm-del" viewBox="0 0 24 24"><path d="M4 7h16M10 11v6M14 11v6M6 7l1 13h10l1-13M9 7V4h6v3"/></symbol>' +
    '<symbol id="i-fm-ren" viewBox="0 0 24 24"><path d="M4 20h4L19 9l-4-4L4 16zM13 7l4 4"/></symbol>' +
    '<symbol id="i-fm-dirp" viewBox="0 0 24 24"><path d="M3 6h6l2 2h10v11H3zM12 11v5M9.5 13.5h5"/></symbol>' +
    '<symbol id="i-fm-up" viewBox="0 0 24 24"><path d="M15 6l-6 6 6 6"/></symbol>');
}

/* Файлы, без которых плата работает не так. Значение - что сказать перед удалением или заменой */
const IMPORTANT = {
  "/settings.json": "Это настройки платы: сеть, MQTT, пароль. Без них плата запустится с заводскими и может пропасть из сети.",
  "/config.json": "Это список элементов (датчики, реле и т. д.). Без него плата ничем не управляет.",
  "/scenario.txt": "Это сценарий. Без него автоматика перестанет работать.",
  "/layout.json": "Это раскладка виджетов. Без неё раздел «Управление» будет пустым.",
  "/values.json": "Здесь сохранённые значения элементов (уставки, счётчики). Они сбросятся.",
  "/values/values.json": "Здесь сохранённые значения элементов (уставки, счётчики). Они сбросятся.",
  "/index.html": "Это страница веб-интерфейса. Без неё интерфейс платы не откроется.",
  "/build": "Это файлы веб-интерфейса. Без них интерфейс платы не откроется."
};
const important = p => IMPORTANT[p] || (/^\/build\//.test(p) ? IMPORTANT["/build"] : null);
const APPLY = /^\/(config\.json|scenario\.txt|values\.json|values\/values\.json)$/;  // работают только после «Применить»
const TEXT = /\.(json|txt|html?|js|css|csv|md|svg|xml|ini|log)$/i, IMG = /\.(png|jpe?g|gif|svg|ico|bmp|webp)$/i;
const MAXED = 200 * 1024;
const ERR = [  // ответы платы
  [/^NO SPACE/, "Мало места на плате, файл не заменён. Удалите ненужные файлы (картинки, старые графики)"],
  [/^BAD SETTINGS/, "Плата не приняла настройки: это не объект JSON или файл больше 4 КБ. Прежние настройки сохранены"],
  [/^CREATE FAILED/, "Плата не смогла создать файл. Проверьте имя и место на плате"],
  [/^WRITE FAILED/, "Ошибка записи на флеш-память. Возможно, кончилось место"],
  [/^ABORTED/, "Передача прервалась"],
  [/^PATH FILE EXISTS/, "Файл или папка с таким именем уже есть"],
  [/^(BAD PATH|BAD SRC|PATH ARG MISSING|DIR ARG MISSING)/, "Плата не поняла путь. Папки, возможно, уже нет"],
  [/^SRC FILE NOT FOUND|^FileNotFound|^Error: File not found/, "Файла уже нет на плате"],
  [/^MKDIR FAILED/, "Плата не смогла создать папку"],
  [/^RENAME FAILED/, "Плата не смогла переименовать"]];
async function fail(r) {
  const t = (await r.text().catch(() => "")).trim();
  const m = ERR.find(e => e[0].test(t));
  return new Error(m ? m[1] : r.status == 404 ? "Файла нет на плате" : "Плата ответила ошибкой " + r.status + (t ? ": " + t.slice(0, 80) : ""));
}

/* Плата обслуживает одно соединение за раз: все запросы этой страницы идут по очереди */
let q = Promise.resolve();
function one(f) { const p = q.then(() => f()); q = p.catch(() => {}); return p; }
const enc = p => p.split("/").map(encodeURIComponent).join("/");
const join = (d, n) => (d == "/" ? "" : d) + "/" + n;
const bytes = s => new Blob([s]).size;
const kb = n => n < 1024 ? n + " Б" : n < 1048576 ? (n / 1024).toFixed(n < 10240 ? 1 : 0) + " КБ" : (n / 1048576).toFixed(1) + " МБ";
/* Имя части пути: не больше 31 байта (ограничение LittleFS), без "/" и ".." в начале */
function badName(n) {
  if (!n) return "Введите имя";
  if (/^\.\.|^\.$/.test(n)) return "Имя не может начинаться с «..»";
  if (/[\\"]/.test(n)) return "Нельзя использовать \\ и \"";
  if (bytes(n) > 31) return "Слишком длинное имя: плата принимает до 31 байта (латиница 31 знак, кириллица 15)";
  return "";
}

let el, dir = "/", items = [], fs = null, ed = null, busy = 0, loaded = false;

/* ---------- разметка ---------- */
function build() {
  el.textContent = "";
  el.append(h("div.head", null, h("h1", { text: "Файлы" }), h("p", { text: "Флеш-память платы" }), h("span.sp"),
    h("button.btn", { type: "button", onclick: () => load() }, ico("rbt"), h("span", { text: "Обновить" }))));
  const lst = h("section.card.fm-list#fmList", null,
    h("header", null, h("nav.fm-path#fmPath", { "aria-label": "Папка" }),
      h("button.ib", { type: "button", title: "Новая папка", "aria-label": "Новая папка", onclick: mkdir }, ico("fm-dirp")),
      h("button.ib", { type: "button", title: "Новый текстовый файл", "aria-label": "Новый файл", onclick: mkfile }, ico("plus")),
      h("button.btn.pri", { type: "button", onclick: () => { const f = $("#fmFile"); f.value = ""; f.click(); } }, ico("ul"), h("span", { text: "Загрузить" })),
      h("input#fmFile", { type: "file", multiple: true, hidden: true, onchange: e => upload([...e.target.files]) })),
    h("div#fmRows", null, h("p.empty", { text: "Загрузка…" })),
    h("div.fm-drop", { text: "Отпустите, чтобы загрузить в эту папку" }));
  const side = h("div.fm-side#fmSide", null,
    h("section.card", null, h("header", null, ico("box"), h("h2", { text: "Память платы" }), h("span.pill.mu#fmFree")),
      h("div.bd", null, h("div.fm-bar", null, h("i#fmUsed")), h("p.hint#fmFs", { text: "—" }))),
    h("section.card#fmUp", { hidden: true }, h("header", null, ico("ul"), h("h2", { text: "Загрузка" }), h("span.pill.mu#fmUpN")),
      h("div.bd#fmUpL")),
    h("section.card", null, h("header", null, ico("shield"), h("h2", { text: "Важные файлы" })),
      h("div.bd", null,
        h("p.hint", null, h("b", { text: "settings.json" }), " — настройки, ", h("b", { text: "config.json" }), " — элементы, ",
          h("b", { text: "scenario.txt" }), " — сценарий, ", h("b", { text: "layout.json" }), " — виджеты, ", h("b", { text: "values/values.json" }),
          " — сохранённые значения. ", h("b", { text: "index.html" }), " и папка ", h("b", { text: "build" }), " — сам интерфейс."),
        h("p.hint", { text: "Новые config.json, scenario.txt и values.json начинают работать после кнопки «Применить», которая появится после записи. Настройки settings.json плата перечитывает сразу." }),
        h("p.hint", { text: "Перед правкой важных файлов полезно сделать резервную копию в разделе «Подключение»." }))));
  const edc = h("section.card.fm-ed#fmEd", { hidden: true },
    h("header", null, ico("fm-file"), h("h2#fmEdT"), h("span.pill.mu#fmEdS"), h("span.sp"),
      h("button.btn.lnk#fmFmt", { type: "button", onclick: () => fmt(1), title: "Разложить JSON по строкам" }, "Выровнять"),
      h("button.btn.lnk#fmZip", { type: "button", onclick: () => fmt(0), title: "JSON в одну строку: меньше места" }, "Сжать"),
      h("button.ib", { type: "button", title: "Закрыть", "aria-label": "Закрыть файл", onclick: () => close() }, ico("x"))),
    h("div.bd", null, h("p.warn#fmEdW", { hidden: true }),
      h("textarea.in.fm-ta#fmTa", { spellcheck: "false", autocomplete: "off", wrap: "off", "aria-label": "Содержимое файла",
        oninput: edUpd, onkeyup: pos, onclick: pos, onkeydown: edKey })),
    h("div.fm-edb", null, h("span.hint#fmPos"), h("span.msg#fmEdE"), h("span.sp"),
      h("button.btn.lnk#fmUndo", { type: "button", onclick: revert, hidden: true }, ico("x"), "Отменить"),
      h("button.btn.pri#fmSave", { type: "button", onclick: saveEd, disabled: true, title: "Ctrl+S" }, "Сохранить")));
  el.append(h("div.fm", null, lst, h("div.fm-right", null, edc, side)));
  /* перетаскивание файлов из проводника */
  let depth = 0;
  lst.addEventListener("dragenter", e => { if (hasFiles(e)) { depth++; lst.classList.add("drag"); } });
  lst.addEventListener("dragleave", () => { if (--depth <= 0) { depth = 0; lst.classList.remove("drag"); } });
  lst.addEventListener("dragover", e => { if (hasFiles(e)) e.preventDefault(); });
  lst.addEventListener("drop", e => { e.preventDefault(); depth = 0; lst.classList.remove("drag"); if (e.dataTransfer.files.length) upload([...e.dataTransfer.files]); });
}
const hasFiles = e => [...(e.dataTransfer.types || [])].includes("Files");

function crumbs() {
  const p = $("#fmPath");
  p.textContent = "";
  const parts = dir.split("/").filter(Boolean);
  if (parts.length) p.append(h("button.ib", { type: "button", title: "Вверх", "aria-label": "Папка выше", onclick: () => go("/" + parts.slice(0, -1).join("/")) }, ico("fm-up")));
  p.append(h("button.fm-cr", { type: "button", onclick: () => go("/"), "aria-current": parts.length ? null : "true" }, ico("dir"), "Плата"));
  parts.forEach((n, i) => p.append(h("span.fm-sep", { text: "/" }),
    h("button.fm-cr", { type: "button", text: n, "aria-current": i == parts.length - 1 ? "true" : null, onclick: () => go("/" + parts.slice(0, i + 1).join("/")) })));
}

function draw() {
  const w = $("#fmRows");
  if (!w) return;
  crumbs();
  w.textContent = "";
  if (!loaded) { w.append(h("p.empty", { text: IOT.isOpen() ? "Загрузка…" : "Нет связи с платой" })); return; }
  if (!items.length) { w.append(h("p.empty", { text: "Папка пуста. Перетащите сюда файлы или нажмите «Загрузить»." })); return; }
  items.forEach(f => {
    const p = join(dir, f.name), imp = important(p), isDir = f.type == "dir";
    w.append(h("div.fm-row" + (ed && ed.path == p ? ".on" : ""), null,
      h("button.fm-nm", { type: "button", onclick: () => isDir ? go(p) : pick(f), title: isDir ? "Открыть папку" : TEXT.test(f.name) ? "Открыть для правки" : IMG.test(f.name) ? "Посмотреть" : "Скачать" },
        ico(isDir ? "dir" : "fm-file"), h("span", { text: f.name }), imp ? h("small.fm-imp", { text: "важный", title: imp }) : null),
      h("span.fm-sz", { text: isDir ? "папка" : kb(f.size) }),
      h("span.fm-act", null,
        isDir ? null : h("button.ib", { type: "button", title: "Скачать", "aria-label": "Скачать " + f.name, onclick: () => download(p) }, ico("dl")),
        h("button.ib", { type: "button", title: "Переименовать или переместить", "aria-label": "Переименовать " + f.name, onclick: () => rename(f) }, ico("fm-ren")),
        h("button.ib.fm-del", { type: "button", title: "Удалить", "aria-label": "Удалить " + f.name, onclick: () => remove(f) }, ico("fm-del")))));
  });
}

function fsDraw() {
  if (!$("#fmFs")) return;
  if (!fs) { $("#fmFs").textContent = "—"; return; }
  const free = Math.max(0, fs.total - fs.used), pc = fs.total ? Math.round(fs.used * 100 / fs.total) : 0;
  $("#fmUsed").style.width = pc + "%";
  $("#fmUsed").className = pc > 90 ? "er" : pc > 75 ? "wa" : "";
  $("#fmFs").textContent = "Занято " + kb(fs.used) + " из " + kb(fs.total) + " (" + pc + " %)";
  const p = $("#fmFree");
  p.className = "pill " + (free < 65536 ? "er" : free < fs.total / 10 ? "wa" : "ok");
  p.textContent = "свободно " + kb(free);
}

/* ---------- чтение с платы ---------- */
async function getList(d) {
  const r = await http("/list?dir=" + encodeURIComponent(d));
  if (!r.ok) throw await fail(r);
  const t = (await r.text()).trim();
  if (t == "]" || t == "") return [];  // пустую папку плата отдаёт как "]"
  const a = pj(t);
  if (!Array.isArray(a)) throw new Error("Список файлов не разобран: в каком-то имени есть кавычки");
  return a.map(x => ({ type: x.type, name: x.name, size: +x.size || 0 }))
    .sort((a, b) => (a.type == "dir" ? 0 : 1) - (b.type == "dir" ? 0 : 1) || a.name.localeCompare(b.name));
}
async function getFs() {
  const r = await http("/status");
  const j = r.ok ? pj(await r.text()) : null;
  fs = j && +j.totalBytes ? { total: +j.totalBytes, used: +j.usedBytes } : null;
  fsDraw();
}
async function load(d) {
  if (!$("#fmRows")) return;
  if (d != null) dir = d;
  try {
    await allowed();
    const a = await one(() => getList(dir));
    items = a; loaded = true;
  } catch (e) {
    if (dir != "/" && /путь|папк/i.test(e.message)) { dir = "/"; return load(); }  // папки больше нет
    loaded = true; items = [];
    note(e.message, "er", 6000);
  }
  draw();
  one(getFs).catch(() => {});
}
function go(d) { load(d || "/"); }

/* ---------- скачать и посмотреть ---------- */
async function blobOf(p) {
  await allowed();
  return one(async () => {
    const r = await http(enc(p) + "?download=1");
    if (!r.ok) throw await fail(r);
    return r.blob();
  });
}
async function download(p) {
  try {
    const b = await blobOf(p);
    const a = h("a", { download: p.slice(p.lastIndexOf("/") + 1), href: URL.createObjectURL(b) });
    document.body.append(a);
    a.click();
    setTimeout(() => { URL.revokeObjectURL(a.href); a.remove(); }, 1000);
  } catch (e) { note("Не скачано: " + e.message, "er"); }
}
async function pick(f) {
  const p = join(dir, f.name);
  if (TEXT.test(f.name) && !/\.gz$/i.test(f.name)) {
    if (f.size > MAXED) {
      if (await ask("Файл большой (" + kb(f.size) + "), в окне правки он будет тормозить. Скачать его?", { ok: "Скачать" })) download(p);
      return;
    }
    return edit(p);
  }
  if (IMG.test(f.name)) return preview(p);
  download(p);
}
async function preview(p) {
  let b;
  try { b = await blobOf(p); } catch (e) { return note(e.message, "er"); }
  const u = URL.createObjectURL(b);
  await ask([h("img.fm-img", { src: u, alt: p })], { title: p, ok: "Закрыть", cancel: false });
  URL.revokeObjectURL(u);
}

/* ---------- окно правки ---------- */
async function edit(p, isNew) {
  if (ed && ed.path == p) return;
  if (!(await closeOk())) return;
  let t = "";
  if (!isNew) {
    try { t = await (await blobOf(p)).text(); } catch (e) { return note("Не открыт: " + e.message, "er"); }
  }
  ed = { path: p, orig: t, isNew: !!isNew };
  const json = /\.json$/i.test(p), imp = important(p);
  $("#fmEdT").textContent = p;
  $("#fmTa").value = t;
  $("#fmFmt").hidden = $("#fmZip").hidden = !json;
  const w = $("#fmEdW");
  w.hidden = !imp && !APPLY.test(p);
  w.textContent = [imp, APPLY.test(p) ? "После записи нужно нажать «Применить»." : "", p == "/settings.json" ? "Плата перечитает настройки сразу после записи." : ""].filter(Boolean).join(" ");
  $("#fmEd").hidden = false;
  edUpd();
  pos();
  draw();
  if (innerWidth < 1180) $("#fmEd").scrollIntoView({ behavior: "smooth", block: "start" });
  $("#fmTa").focus();
  $("#fmTa").setSelectionRange(0, 0);
  $("#fmTa").scrollTop = 0;
}
const edDirty = () => !!ed && (ed.isNew || $("#fmTa").value != ed.orig);
async function closeOk() {
  if (!edDirty()) return true;
  return ask("Файл " + ed.path + " изменён и не сохранён. Закрыть без сохранения?", { ok: "Закрыть", danger: true });
}
async function close(force) {
  if (!force && !(await closeOk())) return;
  ed = null;
  $("#fmEd").hidden = true;
  draw();
}
function revert() { if (!ed) return; $("#fmTa").value = ed.orig; edUpd(); pos(); }
function check() {  // ошибка JSON с номером строки
  const t = $("#fmTa").value;
  if (!/\.json$/i.test(ed.path) || !t.trim()) return null;
  try { JSON.parse(t); return null; } catch (e) {
    const m = /position (\d+)/.exec(e.message), lc = /line (\d+) column (\d+)/.exec(e.message);
    let at = m ? +m[1] : -1, line = lc ? +lc[1] : 0;
    if (at >= 0 && !line) line = t.slice(0, at).split("\n").length;
    if (at < 0 && lc) at = t.split("\n").slice(0, line - 1).join("\n").length + (+lc[2]);
    return { text: "Ошибка в JSON" + (line ? ", строка " + line : ""), at };
  }
}
function edUpd() {
  if (!ed) return;
  const d = edDirty(), t = $("#fmTa").value;
  $("#fmEdS").className = "pill " + (d ? "wa" : "mu");
  $("#fmEdS").textContent = (d ? "изменён · " : "") + kb(bytes(t));
  $("#fmSave").disabled = !d || busy > 0;
  $("#fmUndo").hidden = !d || ed.isNew;
  const c = check();
  $("#fmEdE").textContent = c ? c.text : "";
}
function pos() {
  const ta = $("#fmTa");
  if (!ta || !ed) return;
  const b = ta.value.slice(0, ta.selectionStart).split("\n");
  $("#fmPos").textContent = "Строка " + b.length + ", знак " + (b[b.length - 1].length + 1);
}
function edKey(e) {
  if ((e.ctrlKey || e.metaKey) && e.key.toLowerCase() == "s") { e.preventDefault(); saveEd(); }
}
function fmt(pretty) {
  try {
    const v = JSON.parse($("#fmTa").value);
    $("#fmTa").value = pretty ? JSON.stringify(v, null, 2) : JSON.stringify(v);
    edUpd();
  } catch (e) { note("Сначала исправьте ошибку в JSON", "er", 4000); }
}
async function saveEd() {
  if (!ed || busy || !edDirty()) return;
  const t = $("#fmTa").value, p = ed.path, c = check();
  if (c) {
    const ta = $("#fmTa");
    if (c.at >= 0) { ta.focus(); ta.setSelectionRange(c.at, c.at + 1); pos(); }
    return note(c.text + ". Файл не сохранён.", "er", 6000);
  }
  if (p == "/settings.json") {
    const j = pj(t);
    if (!j || typeof j != "object" || Array.isArray(j)) return note("settings.json должен быть объектом JSON { … }", "er", 6000);
    if (bytes(t) >= 4096) return note("settings.json больше 4 КБ, плата его не примет. Нажмите «Сжать».", "er", 6000);
    if (!("weblogin" in j) || !("webpass" in j)) {
      if (!(await ask("В настройках нет weblogin или webpass: вход станет admin / admin. Сохранить?", { ok: "Сохранить", danger: true }))) return;
    }
  }
  busy++; edUpd();
  try {
    await send(p, new Blob([t]), null);
    ed.orig = t; ed.isNew = false;
    edUpd();
    after([p]);
    load();
  } catch (e) { note("Не сохранено: " + e.message, "er"); }
  busy--; edUpd();
}

/* ---------- запись файлов ---------- */
/* Как IOT.upload, но с ходом передачи (fetch его не даёт) */
function xhr(path, blob, prog) {
  return new Promise((res, rej) => {
    const x = new XMLHttpRequest(), c = IOT.B.cred;
    x.open("POST", "/edit");
    if (c) x.setRequestHeader("Authorization", "Basic " + btoa(unescape(encodeURIComponent(c.u + ":" + c.p))));
    if (prog) x.upload.onprogress = e => { if (e.lengthComputable) prog(e.loaded / e.total); };
    x.onload = () => res(x);
    x.onerror = () => rej(new Error("Связь с платой прервалась"));
    x.ontimeout = () => rej(new Error("Плата не ответила"));
    x.timeout = 120000;
    const f = new FormData();
    f.append("data", blob, path);  // имя части формы = путь на плате
    x.send(f);
  });
}
async function send(path, blob, prog) {
  await allowed();
  let x = await one(() => xhr(path, blob, prog));
  if (x.status == 401) { await IOT.login(); x = await one(() => xhr(path, blob, prog)); }
  if (x.status != 200) throw await fail({ status: x.status, text: async () => x.responseText });
}

/* Что делать после записи важных файлов */
function after(paths) {
  const ap = paths.filter(p => APPLY.test(p)), ui = paths.some(p => p == "/index.html" || /^\/build\//.test(p));
  if (paths.includes("/settings.json")) req("/list|").then(() => IOT.emit("set"), () => {});
  if (ap.length) note("Записано: " + ap.map(p => p.slice(1)).join(", ") + ". Изменения заработают после «Применить».", "ok", 0, ["Применить", apply]);
  else if (ui) note("Файлы интерфейса записаны. Обновите страницу, чтобы увидеть изменения.", "ok", 0, ["Обновить страницу", () => location.reload()]);
  else note(paths.length == 1 ? "Сохранено: " + paths[0] : "Загружено файлов: " + paths.length, "ok", 4000);
}
async function apply() {
  note("Применяю конфигурацию…");
  try {
    const r = await req("/apply|", { t: 60000 }), e = r.json("errors") || S.err;
    note(e && e.scn ? "Применено, но в сценарии ошибка: " + e.scn : "Применено", e && e.scn ? "er" : "ok", e && e.scn ? 0 : 4000);
  } catch (e) { note("Не применено: " + e.message, "er"); }
}

async function upload(files) {
  if (!files.length || busy) return;
  const names = files.map(f => f.name), bad = names.map(badName).find(Boolean);
  if (bad) return note(bad + ": " + names.find(n => badName(n)), "er", 8000);
  const ex = files.filter(f => items.some(i => i.name == f.name));
  const dirs = ex.filter(f => items.find(i => i.name == f.name).type == "dir");
  if (dirs.length) return note("В папке уже есть папка «" + dirs[0].name + "»", "er", 6000);
  const total = files.reduce((s, f) => s + f.size, 0);
  const msg = [];
  if (ex.length) msg.push("Заменить " + (ex.length == 1 ? "файл «" + ex[0].name + "»" : ex.length + " " + word(ex.length, "файл", "файла", "файлов") + ": " + ex.map(f => f.name).join(", ")) + "?");
  files.forEach(f => { const w = important(join(dir, f.name)); if (w) msg.push(h("p.warn", { text: f.name + ": " + w })); });
  if (fs && total + 16384 > fs.total - fs.used) msg.push(h("p.warn", { text: "Места может не хватить: нужно " + kb(total) + ", свободно " + kb(Math.max(0, fs.total - fs.used)) + "." }));
  if (msg.length && !(await ask(msg, { title: "Загрузка в " + (dir == "/" ? "корень платы" : dir), ok: ex.length ? "Заменить" : "Загрузить" }))) return;
  const L = $("#fmUpL"), done = [];
  $("#fmUp").hidden = false;
  L.textContent = "";
  const rows = files.map(f => {
    const st = h("span.hint", { text: "ждёт" }), bar = h("i");
    L.append(h("div.fm-up", null, h("span.fm-upn", { text: f.name }), st, h("div.fm-bar", null, bar)));
    return { st, bar };
  });
  busy++;
  let errs = 0;
  for (let i = 0; i < files.length; i++) {
    const f = files[i], r = rows[i], p = join(dir, f.name);
    $("#fmUpN").textContent = (i + 1) + " из " + files.length;
    r.st.textContent = "0 %";
    try {
      await send(p, f, x => { r.bar.style.width = Math.round(x * 100) + "%"; r.st.textContent = Math.round(x * 99) + " %"; });
      r.bar.style.width = "100%"; r.st.textContent = "готово"; r.st.className = "fm-ok";
      done.push(p);
    } catch (e) {
      errs++;
      r.bar.className = "er"; r.st.textContent = e.message; r.st.className = "fm-er";
    }
  }
  busy--;
  $("#fmUpN").textContent = errs ? "ошибок: " + errs : "готово";
  if (done.length) after(done);
  if (errs) note(errs == files.length ? "Ничего не загружено, причина в списке «Загрузка»" : "Загружено не всё: " + errs + " " + word(errs, "файл", "файла", "файлов") + " с ошибкой", "er", 0);
  if (ed && done.includes(ed.path) && !edDirty()) { ed = null; $("#fmEd").hidden = true; }
  load();
}

/* ---------- папки, имена, удаление ---------- */
function askName(title, label, val, ok, hint) {
  return new Promise(res => {
    const i = h("input.in#fmNm", { value: val || "", autocomplete: "off", spellcheck: "false" }), m = h("p.msg");
    const f = h("form", null, h("h2", { text: title }), h("div.f", null, h("label", { for: "fmNm", text: label }), i, m),
      hint ? h("p.hint", { text: hint }) : null,
      h("div.row", null, h("span.sp"), h("button.btn", { type: "button", text: "Отмена", onclick: () => d.close() }), h("button.btn.pri", { type: "submit", text: ok })));
    const d = h("dialog", null, f);
    let v = null;
    f.onsubmit = e => {
      e.preventDefault();
      const t = i.value.trim(), err = t.split("/").filter(Boolean).map(badName).find(Boolean) || (t.replace(/\//g, "") ? "" : "Введите имя");
      if (err) { m.textContent = err; i.classList.add("bad"); i.focus(); return; }
      v = t; d.close();
    };
    d.onclose = () => { d.remove(); res(v); };
    document.body.append(d);
    d.showModal();
    i.focus();
    const dot = (val || "").lastIndexOf(".");
    i.setSelectionRange(0, dot > 0 ? dot : (val || "").length);
  });
}
async function put(args) {
  await allowed();
  return one(async () => {
    const r = await http("/edit?" + new URLSearchParams(args), { method: "PUT" });
    if (!r.ok) throw await fail(r);
  });
}
async function mkdir() {
  const n = await askName("Новая папка", "Название", "", "Создать");
  if (!n) return;
  if (n.includes("/")) return note("Название папки без «/»", "er", 4000);
  try { await put({ path: join(dir, n) + "/" }); await load(join(dir, n)); note("Папка создана. Пустая папка исчезнет, если в ней удалить последний файл.", "", 5000); }
  catch (e) { note("Папка не создана: " + e.message, "er"); }
}
async function mkfile() {
  const n = await askName("Новый файл", "Название", "", "Создать", "Например notes.txt или dash_x.html. Файл появится на плате после «Сохранить».");
  if (!n) return;
  if (n.includes("/")) return note("Название файла без «/»", "er", 4000);
  if (items.some(i => i.name == n)) return note("Такое имя уже есть", "er", 4000);
  if (!TEXT.test(n)) return note("Так можно создать только текстовый файл (.txt, .json, .html, .js, .css …)", "er", 6000);
  edit(join(dir, n), true);
}
async function rename(f) {
  const src = join(dir, f.name), isDir = f.type == "dir";
  const n = await askName(isDir ? "Переименовать папку" : "Переименовать файл", "Новое имя", f.name, "Переименовать",
    "Чтобы переместить, укажите путь от корня, например /img/" + f.name);
  if (!n || n == f.name) return;
  const path = n[0] == "/" ? n.replace(/\/+$/, "") : join(dir, n.replace(/\/+$/, ""));
  if (path == src) return;
  const w = important(src);
  if (w && !(await ask([src + " будет называться " + path + ".", h("p.warn", { text: w })], { ok: "Переименовать", danger: true }))) return;
  if (ed && (ed.path == src || ed.path.startsWith(src + "/")) && edDirty()) return note("Сначала сохраните или закройте открытый файл", "er", 5000);
  try {
    await put({ path, src });
    if (ed && ed.path == src) close(true);
    note("Переименовано: " + path, "ok", 4000);
  } catch (e) { note("Не переименовано: " + e.message, "er"); }
  load();
}
async function remove(f) {
  const p = join(dir, f.name), isDir = f.type == "dir", w = important(p) || (isDir && p == "/build" ? IMPORTANT["/build"] : null);
  const txt = [isDir ? "Удалить папку «" + f.name + "» со всем содержимым?" : "Удалить файл «" + f.name + "»" + (f.size ? " (" + kb(f.size) + ")" : "") + "?"];
  if (w) txt.push(h("p.warn", { text: w }));
  txt.push("Вернуть его будет нельзя.");
  if (!(await ask(txt, { title: "Удаление", ok: "Удалить", danger: true }))) return;
  try {
    await allowed();
    await one(async () => {
      const r = await http("/edit?path=" + encodeURIComponent(p), { method: "DELETE" });
      if (!r.ok) throw await fail(r);
    });
    if (ed && (ed.path == p || ed.path.startsWith(p + "/"))) { ed = null; $("#fmEd").hidden = true; }
    note("Удалено: " + p, "ok", 4000);
  } catch (e) { note("Не удалено: " + e.message, "er"); }
  load();
}

IOT.page({
  n: 31, id: "files", title: "Файлы", icon: "dir", group: "Сервис",
  show(m) {
    el = m; ed = null; busy = 0; loaded = false; items = []; fs = null;
    icons();
    build();
    draw();
    if (IOT.isOpen()) load();
  },
  reload() { if (!busy) load(); },
  dirty: edDirty,
  leave() { ed = null; }
});
})();
