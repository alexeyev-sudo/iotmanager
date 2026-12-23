/* Страница «Системные»: сведения о плате, время, вход, журнал, обновление прошивки, редкие настройки */
"use strict";
(function () {
const { $, $$, h, ico, note, ask, word, req, http, allowed, S, B } = IOT;

/* Значки, которых нет в index.html: добавляются в общий набор один раз */
const ICONS = { clock: "M12 3a9 9 0 1 0 0 18 9 9 0 0 0 0-18zM12 7v5l3 2", term: "M3 5h18v14H3zM7 10l3 2-3 2M12 15h5",
  share: "M6 9a3 3 0 1 0 0 6 3 3 0 0 0 0-6zM18 3a3 3 0 1 0 0 6 3 3 0 0 0 0-6zM18 15a3 3 0 1 0 0 6 3 3 0 0 0 0-6zM8.6 10.7l6.8-3.4M8.6 13.3l6.8 3.4",
  more: "M5 12h.01M12 12h.01M19 12h.01", copy: "M8 8h12v12H8zM16 8V4H4v12h4", pause: "M8 5v14M16 5v14", play: "M7 5l12 7-12 7z" };
function icons() {
  const sv = $("body>svg");
  if (!sv || $("#i-term")) return;
  Object.keys(ICONS).forEach(k => sv.insertAdjacentHTML("beforeend", '<symbol id="i-' + k + '" viewBox="0 0 24 24"><path d="' + ICONS[k] + '"/></symbol>'));
}

const on = v => v === true || v === 1 || v === "1" || v === "true";
const int = (v, d) => { const n = parseInt(v, 10); return isNaN(n) ? d : n; };
const is32 = () => /^esp32/.test(S.err.bn || "");
const D1 = { 0: "D3", 1: "TX", 2: "D4", 3: "RX", 4: "D2", 5: "D1", 12: "D6", 13: "D7", 14: "D5", 15: "D8", 16: "D0" };
const pinList = () => is32() ? [0, 1, 2, 3, 4, 5, 12, 13, 14, 15, 16, 17, 18, 19, 21, 22, 23, 25, 26, 27, 32, 33] : [0, 1, 2, 3, 4, 5, 12, 13, 14, 15, 16];
const pinName = n => "GPIO" + n + (!is32() && D1[n] ? " (" + D1[n] + ")" : "");

/* Поля настроек: ключ -> вид. chk хранится 1/0 (или true/false, если так было), int - числом */
const F = { timezone: "int", ntp: "str", weblogin: "str", webpass: "str", hidemenu: "chk", log: "chk", serlog: "int",
  udps: "chk", wg: "str", mqttin: "chk", HOMEd_names: "chk", stat: "chk", serverlocal: "str",
  i2c: "chk", pinSCL: "int", pinSDA: "int", i2cFreq: "int" };
const BOOT = ["ntp", "i2c", "pinSCL", "pinSDA", "i2cFreq"];  // начинают действовать после перезагрузки
const MQ = ["mqttin", "HOMEd_names"];  // нужно переподключить MQTT

function fromSet(s) {
  const f = {};
  Object.keys(F).forEach(k => {
    const v = s[k];
    f[k] = F[k] == "chk" ? (on(v) ? "1" : "0") : F[k] == "int" ? String(int(v, 0)) : v == null ? "" : String(v);
  });
  if (!("weblogin" in s)) f.weblogin = "admin";  // нет ключа - прошивка берёт admin
  if (!("webpass" in s)) f.webpass = "admin";
  if (!("ntp" in s) || s.ntp == null) f.ntp = "";
  if (!s.i2cFreq) f.i2cFreq = "100000";
  return f;
}
function read() {
  const f = {};
  Object.keys(F).forEach(k => { const e = $("#" + k); if (e) f[k] = e.type == "checkbox" ? (e.checked ? "1" : "0") : e.value; });
  f.ntp = f.ntp.trim(); f.wg = f.wg.trim(); f.serverlocal = f.serverlocal.trim();
  return f;
}
const same = (a, b) => JSON.stringify(a) == JSON.stringify(b);
const diff = (a, b) => Object.keys(F).filter(k => a[k] !== b[k]);

/* Пишем только изменённые ключи: остальное уходит на плату ровно как было */
function toSet(f, keys) {
  const s = Object.assign({}, S.set);
  keys.forEach(k => {
    if (F[k] == "chk") s[k] = typeof S.set[k] == "boolean" ? f[k] == "1" : +f[k];
    else if (F[k] == "int") s[k] = int(f[k], 0);
    else s[k] = f[k];
  });
  return s;
}

function problems(f) {
  const r = [];
  if (f.weblogin.includes(":")) r.push(["weblogin", "В логине не может быть двоеточия."]);
  if (/\s/.test(f.ntp)) r.push(["ntp", "Адрес сервера без пробелов, например pool.ntp.org"]);
  if (f.serverlocal && !/^https?:\/\/\S+$/.test(f.serverlocal)) r.push(["serverlocal", "Адрес начинается с http://"]);
  if (f.i2c == "1" && f.pinSCL == f.pinSDA) r.push(["pinSDA", "SCL и SDA должны быть на разных выводах."]);
  return r;
}

let el, base = null, busy = false, paused = false, shown = 0, fw = null, logOnly = false, sysText = null;

/* ---------- разметка ---------- */
function inp(id, o) { return h("input.in", Object.assign({ id, type: "text", autocomplete: "off", spellcheck: "false" }, o || {})); }
function pw(id, o) {
  return h("div.ig", null, inp(id, Object.assign({ class: "in hid", autocomplete: "new-password" }, o)),
    h("button.ib.eye", { type: "button", "aria-label": "Показать пароль", "aria-pressed": "false" }, ico("eye")));
}
function fld(id, label, input, hint) {
  return h("div.f", { "data-m": "" }, h("label", { for: id, text: label }), input, h("p.msg"), hint ? h("p.hint", { text: hint }) : null);
}
function chk(id, text, hint) {
  return h("div.f", { "data-m": "" }, h("label.chk", null, h("input", { type: "checkbox", id }), text), h("p.msg"), hint ? h("p.hint.sub", { text: hint }) : null);
}
function sel(id, opts, o) { return h("select.in", Object.assign({ id }, o || {}), opts.map(x => h("option", { value: x[0], text: x[1] }))); }
function card(icon, title, pill, ...body) {
  return h("section.card", null, h("header", null, ico(icon), h("h2", { text: title }), pill), h("div.bd", null, body));
}
function det(title, ...body) { return h("details", null, h("summary", null, ico("chev"), title), h("div.dd", null, body)); }
const tzName = n => "UTC" + (n > 0 ? "+" + n : n < 0 ? "−" + -n : "");

function build() {
  el.textContent = "";
  el.append(h("div.head", null, h("h1", { text: "Системные" }), h("p", { text: "Время, вход, журнал и обновление" }), h("span.sp"),
    h("button.btn.dng", { type: "button", onclick: rebootAsk, title: "Перезагрузить плату" }, ico("rbt"), h("span", { text: "Перезагрузить" }))));

  const tz = [];
  for (let i = -12; i <= 14; i++) tz.push([i, tzName(i)]);

  const board = card("chip", "Плата", h("span.pill.mu#bst"),
    h("p.err#safe", { hidden: true, text: "Безопасный запуск: плата несколько раз подряд не смогла запуститься. Элементы и сценарий не загружены, файлы целы." }),
    h("p.warn#scn", { hidden: true }),
    h("dl.inf#inf"));

  const time = card("clock", "Время и графики", h("span.pill.mu#tst"),
    h("div.two", null,
      h("div.f", null, h("label", { for: "timezone", text: "Часовой пояс" }), sel("timezone", tz)),
      fld("ntp", "Сервер времени", inp("ntp", { placeholder: "pool.ntp.org" }))),
    h("p.hint#tzpc"),
    h("p.warn#nosync", { hidden: true, text: "Плата не получила время из интернета. Пока его нет, графики не пишутся." }),
    h("div.row", null,
      h("button.btn#localt", { type: "button", onclick: sendTime }, ico("clock"), "Время с компьютера"),
      h("span.sp"),
      h("button.btn.lnk.dng", { type: "button", onclick: cleanAsk, title: "Удалить всю историю графиков на плате" }, "Стереть графики…")));

  const login = card("lock", "Вход в настройки", h("span.pill.mu#lst"),
    h("div.two", { "data-m": "" },
      h("div.f", null, h("label", { for: "weblogin", text: "Логин" }), inp("weblogin", { maxlength: 32 })),
      h("div.f", null, h("label", { for: "webpass", text: "Пароль" }), pw("webpass", { maxlength: 32 })),
      h("p.msg")),
    h("p.warn#noauth", { hidden: true, text: "Логин или пароль пустой: вход выключен, настройки платы открыты всем в сети." }),
    h("p.hint", { text: "«Управление» и «Панель» открыты всегда, без пароля." }),
    chk("hidemenu", "Скрыть остальные разделы в меню"));

  const net = card("share", "Другие платы и MQTT", null,
    chk("udps", "Искать платы в сети", "Найденные платы своей группы видны в списке вверху."),
    fld("wg", "Группа плат", inp("wg", { maxlength: 32, placeholder: "без группы" })),
    chk("mqttin", "Принимать события и команды других плат", "Через MQTT, от плат с тем же префиксом."),
    chk("HOMEd_names", "В MQTT называться названием платы", "Вместо номера платы. Нужно для HOMEd."));

  const pins = pinList().map(n => [n, pinName(n)]);
  const rare = card("more", "Редкие настройки", null,
    chk("i2c", "Свои выводы I2C", "Начнут действовать после перезагрузки."),
    h("div.dd#i2cf", { style: "padding:0" },
      h("div.two", { "data-m": "" },
        h("div.f", null, h("label", { for: "pinSCL", text: "SCL" }), sel("pinSCL", pins)),
        h("div.f", null, h("label", { for: "pinSDA", text: "SDA" }), sel("pinSDA", pins)),
        h("p.msg")),
      h("div.f", null, h("label", { for: "i2cFreq", text: "Частота" }), sel("i2cFreq", [[100000, "100 кГц, обычная"], [400000, "400 кГц, быстрая"], [50000, "50 кГц, длинные провода"]]))),
    det("Ещё",
      chk("stat", "Статистика на iotmanager.org", "Раз в час отправлять номер, название и версию платы, причину перезагрузки и время работы."),
      fld("serverlocal", "Свой сервер обновлений", inp("serverlocal", { placeholder: "http://адрес" }), "Нужен только для обновления с сервера.")));

  rare.id = "rarec";
  const upd = card("ul", "Обновление прошивки", h("span.pill.mu#ust"),
    h("label.drop#drop", { for: "fwf" }, h("span#fwn", { text: "Перетащите сюда firmware.bin или littlefs.bin" }), h("small#fwi", { text: "или нажмите, чтобы выбрать файл" })),
    h("input#fwf", { type: "file", accept: ".bin", hidden: true, onchange: () => pickFw($("#fwf").files[0]) }),
    h("p.warn#fww", { hidden: true }),
    h("progress#fwp", { max: 1, value: 0, hidden: true }),
    h("p.hint#fws", { role: "status", text: "Настройки, элементы и сценарий сохранятся. Файл должен быть собран для этой платы." }),
    h("div.row", null, h("span.sp"), h("button.btn.pri#fwb", { type: "button", disabled: true, onclick: flash }, ico("ul"), "Обновить")));

  const log = h("section.card.logc", null,
    h("header", null, ico("term"), h("h2", { text: "Журнал" }), h("span.pill.mu#gst"), h("span.sp"),
      h("button.ib#gpause", { type: "button", onclick: pause, title: "Остановить прокрутку" }, ico("pause"), h("span", { text: "Пауза" })),
      h("button.ib", { type: "button", onclick: copyLog, title: "Скопировать журнал" }, ico("copy"), h("span", { text: "Копировать" })),
      h("button.ib", { type: "button", onclick: clearLog, title: "Очистить журнал на странице" }, ico("x"), h("span", { text: "Очистить" }))),
    h("div.bd", null,
      h("div.row.lgset", null,
        h("label.chk", null, h("input", { type: "checkbox", id: "log" }), "Присылать журнал на страницу"),
        h("label.chk", null, h("input", { type: "checkbox", id: "gerr", onchange: e => { logOnly = e.target.checked; drawLog(true); } }), "Только ошибки"),
        h("span.sp"),
        h("span.row", { style: "gap:8px" }, h("label", { for: "serlog", text: "В Serial-порт" }),
          sel("serlog", [[0, "всё"], [1, "только ошибки"], [2, "ничего"]], { style: "width:auto" }))),
      h("div.logbox#lg", { role: "log", tabindex: "0" })));

  const sysl = h("section.card.logc", null,
    h("header", null, ico("shield"), h("h2", { text: "Перезагрузки и сбои" }), h("span.pill.mu#yst"), h("span.sp"),
      h("button.ib", { type: "button", onclick: () => sysLoad(true), title: "Прочитать журнал с платы заново" }, ico("rbt"), h("span", { text: "Обновить" })),
      h("button.ib", { type: "button", onclick: sysSave, title: "Скачать журнал файлом" }, ico("dl"), h("span", { text: "Скачать" })),
      h("button.ib", { type: "button", onclick: sysClear, title: "Стереть журнал на плате" }, ico("x"), h("span", { text: "Стереть" }))),
    h("div.bd", null,
      h("p.hint", { text: "Плата пишет сюда всегда, без настройки: почему она запустилась, сколько проработала до этого и чем была занята при сбое. Раз в 30 минут плата отмечает, что работает, и при следующем запуске последняя отметка попадает в строку о запуске: после зависания видно, когда плата остановилась. Новые строки сверху." }),
      h("div.logbox.sysl#yl", { role: "log", tabindex: "0" })));

  el.append(h("div.sys", null, h("div.stk", null, board, rare), h("div.stk", null, time, login), h("div.stk.c", null, upd, net)), sysl, log,
    h("div.bar#bar", null, h("span.st#st", { text: "Загрузка…" }), h("button.btn.lnk.bad-n#prob", { type: "button", hidden: true, onclick: toBad }),
      h("span.sp"), h("button.btn.lnk#undo", { type: "button", hidden: true, onclick: () => fill(base) }, ico("x"), h("span", { text: "Отменить" })),
      h("button.btn.pri#save", { type: "button", disabled: true, onclick: save, text: "Сохранить" })));

  el.addEventListener("input", upd2);
  el.addEventListener("change", upd2);
  const d = $("#drop");
  d.ondragover = e => { e.preventDefault(); d.classList.add("over"); };
  d.ondragleave = () => d.classList.remove("over");
  d.ondrop = e => { e.preventDefault(); d.classList.remove("over"); if (e.dataTransfer.files[0]) pickFw(e.dataTransfer.files[0]); };
  $("#lg").addEventListener("scroll", () => { const g = $("#lg"); g.dataset.end = g.scrollTop + g.clientHeight >= g.scrollHeight - 8 ? "1" : ""; });
  $("#lg").dataset.end = "1";
  info(); drawLog(true); fwUi();
}

/* ---------- заполнение, проверка, полоса сохранения ---------- */
function fill(s) {
  const f = fromSet(s);
  Object.keys(F).forEach(k => {
    const e = $("#" + k);
    if (!e) return;
    if (e.type == "checkbox") e.checked = f[k] == "1";
    else {
      if (e.tagName == "SELECT" && ![...e.options].some(o => o.value == f[k]))
        e.append(h("option", { value: f[k], text: k == "i2cFreq" ? +f[k] / 1000 + " кГц" : k == "timezone" ? tzName(+f[k]) : k.slice(0, 3) == "pin" ? pinName(f[k]) : f[k] }));
      e.value = f[k];
    }
  });
  upd2();
}
function dirty() { return (!!base && !!$("#timezone") && !same(read(), fromSet(base))) || !!(fw && fw.x); }
function formDirty() { return !!base && !!$("#timezone") && !same(read(), fromSet(base)); }

function showProblems() {
  const r = problems(read());
  $$(".in.bad", el).forEach(i => { i.classList.remove("bad"); i.removeAttribute("aria-invalid"); });
  $$(".msg", el).forEach(m => { m.textContent = ""; });
  r.forEach(p => {
    const i = $("#" + p[0]);
    if (!i) return;
    const m = i.closest("[data-m]").querySelector(".msg");
    i.classList.add("bad");
    i.setAttribute("aria-invalid", "true");
    m.textContent += (m.textContent ? " " : "") + p[1];
  });
  const b = $("#prob");
  b.hidden = !r.length;
  b.textContent = "⚠ " + r.length + " " + word(r.length, "ошибка", "ошибки", "ошибок");
  return r;
}
function toBad() {
  const i = $(".in.bad", el);
  if (!i) return;
  const d = i.closest("details");
  if (d) d.open = true;
  i.focus();
}
function upd2(e) {
  if (e && e.target && e.target.id == "gerr") return;
  if (!$("#timezone")) return;
  if (e && e.target && e.target.id == "i2c" && e.target.checked && $("#pinSCL").value == $("#pinSDA").value) {
    $("#pinSCL").value = 5; $("#pinSDA").value = 4;  // обычные выводы I2C у ESP8266: D1 и D2
  }
  const f = read();
  $("#i2cf").hidden = f.i2c != "1";
  $("#noauth").hidden = !(f.weblogin === "" || f.webpass === "");
  const pcTz = -new Date().getTimezoneOffset() / 60;
  const t = $("#tzpc");
  t.textContent = "";
  if (Number.isInteger(pcTz) && String(pcTz) != f.timezone)
    t.append("На этом компьютере " + tzName(pcTz) + ". ", h("button.btn.lnk", { type: "button", style: "height:auto;padding:0", text: "Поставить так же",
      onclick: () => { $("#timezone").value = pcTz; upd2(); } }));
  t.hidden = !t.textContent;
  if (!base) return;
  const d = formDirty();
  showProblems();
  $("#bar").classList.toggle("dirty", d);
  $("#st").textContent = d ? "Есть несохранённые изменения" : "Сохранено на плате";
  $("#save").disabled = !d || busy;
  $("#undo").hidden = !d || busy;
  status();
}

/* ---------- сведения о плате (errors, приходят раз в минуту) ---------- */
const ROWS = [
  ["bn", "Плата"], ["fchip", "Память flash", "Сколько памяти на микросхеме платы и на сколько рассчитана прошивка"], ["bver", "Прошивка"], ["bt", "Собрана"], ["wver", "Веб-интерфейс"],
  ["upt", "Работает"], ["uptw", "Wi-Fi на связи"], ["uptm", "MQTT на связи"], ["rst", "Причина перезагрузки"],
  ["heap", "Свободная память"], ["heapblk", "Самый большой кусок", "Если он намного меньше свободной памяти, память раздроблена"],
  ["heapmin", "Меньше всего было", "Наименьший остаток памяти с момента включения"],
  ["loopm", "Задержка за минуту", "Самая долгая остановка основного цикла за последнюю минуту и её причина"],
  ["loopx", "Задержка с запуска", "Без первой минуты, когда плата загружается и подключается к сети"],
  ["freeBytes", "Свободно на диске"], ["fl", "Записей во flash", "С момента включения. Частая запись изнашивает память"]];
/* Память flash: fchip - на микросхеме (только ESP8266), fbuild - на сколько рассчитана сборка */
const mb = n => { const m = n / 1048576; return (m >= 1 ? +m.toFixed(m < 10 && m % 1 ? 1 : 0) + " МБ" : Math.round(n / 1024) + " КБ"); };
function flashSize(e) {
  const c = +e.fchip || 0, b = +e.fbuild || 0;
  if (!c && !b) return null;
  if (!c || !b || c == b) return { t: mb(c || b) };
  if (c > b) return { t: mb(c) + ", прошивка рассчитана на " + mb(b), w: 1,
    tip: "Остальная память не используется. Плате подходит сборка на " + mb(c) + ": переход на неё сотрёт файлы на плате, поэтому сначала сохраните их" };
  return { t: mb(c) + ", а прошивка рассчитана на " + mb(b), bad: 1, tip: "Прошивка собрана для платы с большей памятью и может работать с ошибками. Поставьте сборку на " + mb(c) };
}
function pill(id, cls, text) { const p = $("#" + id); if (p) { p.className = "pill " + cls; p.textContent = text; } }
function info() {
  const e = S.err, dl = $("#inf");
  if (!dl) return;
  dl.textContent = "";
  ROWS.forEach(r => {
    const f = r[0] == "fchip" ? flashSize(e) : null;
    let v = f ? f.t : r[0] == "fchip" ? null : e[r[0]];
    if (v == null || v === "") return;
    v = String(v);
    if (r[0] == "uptm" && (e.mqtt != "e5" || /^0?0:00:00$/.test(v))) v = "нет";
    const dd = h("dd", { text: v, title: (f && f.tip) || r[2] || null });
    if (r[0] == "rst" && /watchdog|exception/i.test(v)) dd.classList.add("bad-n");
    if (f && f.bad) dd.classList.add("bad-n");
    if (f && f.w) dd.classList.add("wa-n");
    dl.append(h("dt", { text: r[1], title: r[2] || null }), dd);
  });
  if (!dl.children.length) dl.append(h("p.hint", { text: IOT.isOpen() ? "Жду данные от платы…" : "Нет связи с платой" }));
  $("#safe").hidden = e.safe != 1;
  const sc = $("#scn");
  sc.hidden = !e.scn;
  sc.textContent = "Ошибка в сценарии: " + (e.scn || "") + ". Плата выполняет только то, что выше этой строки.";
  if (e.safe == 1) pill("bst", "er", "безопасный запуск");
  else if (e.scn) pill("bst", "wa", "ошибка в сценарии");
  else if (e.upt) pill("bst", "ok", "работает");
  else pill("bst", "mu", "");
  status();
}
function status() {
  if (!$("#tst")) return;
  const e = S.err;
  if (e.tme1 == 1) pill("tst", "wa", "время не получено");
  else if (e.timenow) pill("tst", "ok", e.timenow);
  else pill("tst", "mu", "");
  $("#nosync").hidden = e.tme1 != 1;
  $("#localt").className = "btn" + (e.tme1 == 1 ? " pri" : "");
  if (base) {
    const off = !base.weblogin && "weblogin" in base || !base.webpass && "webpass" in base;
    pill("lst", off ? "wa" : "ok", off ? "вход выключен" : "по паролю");
  }
  logPill();
}

/* ---------- журнал ---------- */
const isErr = t => /\[(E|!)\]/.test(t);
function line(t) { return h("div", { class: isErr(t) ? "e" : /\[I\]/.test(t) ? "i" : null, text: t }); }
function drawLog(all) {
  const g = $("#lg");
  if (!g || paused) return;
  const L = S.log, stick = g.dataset.end == "1";
  if (all || shown > L.length || L.length - shown > 300) {
    g.textContent = "";
    shown = 0;
  }
  if (shown < L.length) {
    const fr = document.createDocumentFragment();
    L.slice(shown).forEach(t => { if (!logOnly || isErr(t)) fr.append(line(t)); });
    g.append(fr);
    shown = L.length;
    while (g.childElementCount > 600) g.firstChild.remove();
  }
  const empty = $(".lgempty", g);
  if (!L.length) { if (!empty) g.append(h("p.lgempty", { text: logHint() })); else empty.textContent = logHint(); }
  else if (empty) empty.remove();
  if (stick) g.scrollTop = g.scrollHeight;
  logPill();
}
/* Настройки ещё не получены (например, вход не выполнен): включён ли журнал, неизвестно */
const logKnown = s => !!s && "log" in s;
function logHint() {
  const s = base || S.set;
  if (!logKnown(s)) return IOT.isOpen() ? "Жду строки журнала. Чтобы увидеть настройки журнала, войдите" : "Нет связи с платой";
  if (!on(s.log)) return "Плата не присылает журнал. Отметьте «Присылать журнал на страницу» и сохраните.";
  return IOT.isOpen() ? "Жду новые строки журнала…" : "Нет связи с платой";
}
function logPill() {
  if (!$("#gst")) return;
  const s = base || S.set, n = S.log.length;
  if (paused) pill("gst", "wa", "пауза" + (n - shown > 0 ? ", новых " + (n - shown) : ""));
  else if (logKnown(s) && !on(s.log) && !n) pill("gst", "mu", "выключен");
  else if (n) pill("gst", "ok", n + " " + word(n, "строка", "строки", "строк"));
  else pill("gst", "mu", "");
}
function pause() {
  paused = !paused;
  const b = $("#gpause");
  b.textContent = "";
  b.append(ico(paused ? "play" : "pause"), h("span", { text: paused ? "Дальше" : "Пауза" }));
  b.setAttribute("aria-pressed", paused);
  if (!paused) drawLog(false);
  logPill();
}
function clearLog() { S.log.splice(0); shown = 0; drawLog(true); }
function copyLog() {
  const t = S.log.filter(x => !logOnly || isErr(x)).join("\n");
  if (!t) return note("Журнал пуст", "", 3000);
  const done = () => note("Журнал скопирован: " + S.log.length + " " + word(S.log.length, "строка", "строки", "строк"), "ok", 3000);
  if (navigator.clipboard && window.isSecureContext) { navigator.clipboard.writeText(t).then(done, () => oldCopy(t, done)); return; }
  oldCopy(t, done);
}
function oldCopy(t, done) {  // страница платы открыта по http: новый буфер обмена браузер не даёт
  const a = h("textarea", { style: "position:fixed;left:-9999px;top:0", value: t });
  document.body.append(a);
  a.select();
  let ok = false;
  try { ok = document.execCommand("copy"); } catch (e) {}
  a.remove();
  ok ? done() : note("Браузер не дал скопировать. Выделите строки мышью", "er", 5000);
}

/* ---------- системный журнал /syslog.txt: строки "дата | время работы | текст" ---------- */
const SYSBAD = /сбой|сторож|БЕЗОПАСНЫЙ|Мало памяти/, SYSWARN = /включение питания|кнопка Reset|сведений нет/;
async function sysLoad(say) {
  try {
    const r = await http("/syslog.txt");
    if (r.status == 404) sysText = "";
    else if (!r.ok) throw new Error("ответ " + r.status);
    else sysText = await r.text();
    sysDraw();
    if (say) note("Журнал прочитан", "ok", 2500);
  } catch (e) {
    if (say || sysText == null) note("Журнал сбоев не прочитан: " + e.message, "er", 5000);
  }
}
function sysDraw() {
  const g = $("#yl");
  if (!g) return;
  g.textContent = "";
  const L = (sysText || "").split(/\r?\n/).filter(x => x.trim()).reverse();
  const boots = L.filter(x => /\| Запуск/.test(x)).length;
  pill("yst", boots ? "ok" : "mu", sysText == null ? "" : L.length ? boots + " " + word(boots, "запуск", "запуска", "запусков") : "пусто");
  if (!L.length) {
    g.append(h("p", { text: sysText == null ? "Загрузка…" : "Записей пока нет. Первая строка появится при следующем запуске платы с прошивкой, где есть этот журнал." }));
    return;
  }
  L.forEach(t => {
    const m = /^(.*?) \| (.*?) \| (.*)$/.exec(t);
    const c = SYSBAD.test(t) ? "e" : SYSWARN.test(t) ? "w" : /\| Работает\./.test(t) ? "m" : /\| Запуск/.test(t) ? "i" : null;
    g.append(m ? h("div", { class: c }, h("b", { text: m[1] }), " ", h("small", { text: m[2], title: "Сколько плата работала к этой записи" }), " " + m[3]) : h("div", { class: c, text: t }));
  });
}
function sysSave() {
  if (!sysText) return note("Журнал пуст", "", 3000);
  const a = h("a", { download: "syslog_" + (S.set.name || IOT.host).replace(/[^\w.-]+/g, "_") + ".txt", href: URL.createObjectURL(new Blob([sysText], { type: "text/plain" })) });
  document.body.append(a);
  a.click();
  setTimeout(() => { URL.revokeObjectURL(a.href); a.remove(); }, 1000);
}
async function sysClear() {
  if (!(await ask(["Стереть журнал перезагрузок и сбоев на плате?", "Вернуть стёртое нельзя. Новые записи начнутся со следующего запуска."], { title: "Стереть журнал", ok: "Стереть", danger: true }))) return;
  try {
    await allowed();
    const r = await http("/edit?path=" + encodeURIComponent("/syslog.txt"), { method: "DELETE" });
    if (!r.ok && r.status != 404) throw new Error((await r.text()).trim() || "ответ " + r.status);
    sysText = "";
    sysDraw();
    note("Журнал стёрт", "ok", 3000);
  } catch (e) { note("Не стёрто: " + e.message, "er"); }
}

/* ---------- загрузка и сохранение ---------- */
async function load() {
  if (busy) return;
  try {
    const r = await req("/system|");  // errors и settin
    if (!r.json("settin")) throw new Error("Плата не прислала настройки");
    if (formDirty()) return;
    base = JSON.parse(JSON.stringify(S.set));
    fill(base);
    info(); drawLog(true);
    sysLoad(false);
  } catch (e) {
    if ($("#st")) $("#st").textContent = e.message;
  }
  if (fw && fw.wait) back();
}

/* Новый логин и пароль: страница должна остаться в системе (как вход в core.js) */
function setCred(u, p) { IOT.setCred(u, p); }

async function save() {
  if (busy) return;
  if (showProblems().length) { note("Исправьте отмеченные поля", "er", 4000); toBad(); return; }
  const f = read(), old = base, keys = diff(f, fromSet(old));
  if (!keys.length) return;
  const authOff = f.weblogin === "" || f.webpass === "", wasOff = fromSet(old).weblogin === "" || fromSet(old).webpass === "";
  if (authOff && !wasOff && !(await ask("Вход по паролю будет выключен: настройки платы сможет менять любой в сети. Сохранить?", { ok: "Выключить пароль", danger: true }))) return;
  const s = toSet(f, keys);
  const t = JSON.stringify(s);
  if (new Blob([t]).size > 4000) { note("Не сохранено: настройки слишком большие для платы (больше 4000 байт)", "er"); return; }
  busy = true; upd2();
  try {
    note("Сохраняю настройки…");
    const r = await req("/sgnittes|" + t, { t: 30000 });
    const ok = r.json("issave");
    if (!ok || !ok.ok) throw new Error("Плата не записала настройки");
    S.set = s;
    if (keys.includes("weblogin") || keys.includes("webpass")) setCred(f.weblogin, f.webpass);
    if (MQ.some(k => keys.includes(k)) && String(s.mqttServer || "").trim()) { note("Подключаю MQTT заново…"); await req("/mqtt|", { t: 30000 }); }
    base = JSON.parse(JSON.stringify(s));
    busy = false;
    fill(base);
    drawLog(false);
    if (BOOT.some(k => keys.includes(k))) note("Сохранено. " + (keys.some(k => k != "ntp" && BOOT.includes(k)) ? "Выводы I2C" : "Сервер времени") + " начнут действовать после перезагрузки.", "ok", 0, ["Перезагрузить", rebootAsk]);
    else note("Сохранено", "ok", 4000);
    IOT.emit("set");
  } catch (e) {
    busy = false; upd2();
    note("Не сохранено: " + e.message, "er");
  }
}

async function rebootAsk() {
  if (fw && fw.x) return note("Идёт обновление прошивки, перезагружать нельзя", "er", 4000);
  if (formDirty() && !(await ask("Изменения на странице не сохранены. Всё равно перезагрузить?", { ok: "Перезагрузить", danger: true }))) return;
  if (!(await ask("Перезагрузить плату «" + (S.set.name || IOT.host) + "»?", { ok: "Перезагрузить", danger: true }))) return;
  IOT.reboot().catch(e => note(e.message, "er"));
}
async function sendTime() {
  try {
    await req("/localt|" + (Date.now() / 1000).toFixed(3));
    note("Время платы взято с этого компьютера", "ok", 4000);
    S.err.tme1 = 0;
    status();
  } catch (e) { note("Время не передано: " + e.message, "er"); }
}
async function cleanAsk() {
  if (!(await ask(["Удалить всю историю графиков на плате?", "Новые точки начнут записываться сразу. Вернуть стёртое нельзя."], { title: "Стереть графики", ok: "Стереть", danger: true }))) return;
  try { await req("/clean|", { t: 30000 }); note("История графиков стёрта", "ok", 4000); }
  catch (e) { note("Не стёрто: " + e.message, "er"); }
}

/* ---------- обновление прошивки файлом (POST /update) ---------- */
function fwUi() {
  if (!$("#fwb")) return;
  const x = fw || {};
  $("#fwn").textContent = x.file ? x.file.name : "Перетащите сюда firmware.bin или littlefs.bin";
  $("#fwi").textContent = x.file ? (x.file.size / 1024).toFixed(0) + " КБ" + (x.kind ? " · " + x.kind : "") : "или нажмите, чтобы выбрать файл";
  $("#fwb").disabled = !x.file || !!x.bad || !!x.x || !!x.wait;
  $("#drop").classList.toggle("off", !!(x.x || x.wait));
  $("#fwf").disabled = !!(x.x || x.wait);
  const w = $("#fww");
  w.hidden = !x.warn;
  w.className = x.bad ? "err" : "warn";
  w.textContent = x.warn || "";
  if (x.x) pill("ust", "wa", "идёт передача");
  else if (x.wait) pill("ust", "wa", "перезагрузка");
  else if (x.done) pill("ust", x.done[0], x.done[1]);
  else pill("ust", "mu", "");
}
function say(t, k) { const s = $("#fws"); if (s) { s.textContent = t; s.className = k == "er" ? "err" : k == "ok" ? "hint ok-t" : "hint"; } }
function pickFw(file) {
  if (!file || (fw && (fw.x || fw.wait))) return;
  fw = { file };
  fwUi();
  const rd = new FileReader();
  rd.onload = () => {
    if (!fw || fw.file !== file) return;
    const u = new Uint8Array(rd.result), tag = String.fromCharCode.apply(null, u.subarray(8, 16));
    if (u.length < 32) { fw.bad = 1; fw.warn = "Файл слишком маленький для прошивки."; }
    else if (tag == "littlefs") {
      fw.fs = 1; fw.kind = "файловая система";
      fw.warn = "Образ файловой системы заменит веб-интерфейс и сотрёт историю графиков. Настройки, элементы, сценарий, значения и панель сохранятся.";
    } else if (u[0] == 0xE9 || u[0] == 0x1F) fw.kind = u[0] == 0x1F ? "сжатая прошивка" : "прошивка";
    else { fw.bad = 1; fw.warn = "Это не прошивка и не образ файловой системы. Нужен firmware.bin или littlefs.bin."; }
    say(fw.bad ? "" : "Файл готов. Нажмите «Обновить».");
    fwUi();
  };
  rd.readAsArrayBuffer(file.slice(0, 32));
}
async function flash() {
  if (!fw || !fw.file || fw.bad || fw.x || fw.wait) return;
  if (!IOT.isOpen()) return note("Нет связи с платой", "er", 4000);
  const name = S.set.name || IOT.host;
  if (!(await ask(["Обновить плату «" + name + "» файлом " + fw.file.name + "?", "Пока идёт передача, не выключайте питание и не закрывайте страницу. Потом плата перезагрузится."],
    { title: "Обновление прошивки", ok: "Обновить" }))) return;
  fw.x = 1; fw.done = null; fwUi();
  say("Проверяю плату…");
  let inf;
  try {
    await allowed();
    const r = await http("/update?info=1")  /* без "=1" ESP32 параметр не видит */;
    if (r.status == 404) throw new Error("Эта прошивка не принимает файл здесь. Откройте http://" + IOT.host + "/update");
    if (!r.ok) throw new Error("Ошибка " + r.status + ": " + (await r.text()).slice(0, 200));
    inf = await r.json();
  } catch (e) {
    fw.x = 0; fw.done = ["er", "ошибка"]; fwUi(); say(e.message, "er"); return;
  }
  fw.bt = inf.build || S.err.bt || "";
  const x = new XMLHttpRequest(), d = new FormData(), p = $("#fwp");
  d.append("file", fw.file, fw.file.name);
  p.hidden = false; p.value = 0;
  say("Идёт передача, не выключайте питание");
  x.upload.onprogress = e => { if (!e.lengthComputable) return; p.value = e.loaded / e.total; say("Передано " + Math.round(e.loaded / e.total * 100) + " %, не выключайте питание"); };
  x.onload = () => {
    fw.x = 0; p.hidden = true;
    const t = (x.responseText || "").trim();
    if (x.status == 401) { fw.done = ["er", "ошибка"]; say("Нужен вход: войдите заново и повторите", "er"); }
    else if (x.status == 404) { fw.done = ["er", "ошибка"]; say("Эта прошивка не принимает файл здесь. Откройте http://" + IOT.host + "/update", "er"); }
    else if (x.status >= 400) { fw.done = ["er", "ошибка"]; say("Ошибка " + x.status + ": " + t.slice(0, 200), "er"); }
    else if (!t) { fw.done = ["er", "ошибка"]; say("На устройстве старая прошивка, она не умеет обновляться файлом", "er"); }
    else { say(t + ". Жду, пока плата перезагрузится…"); wait(); }
    fwUi();
  };
  x.onerror = () => { fw.x = 0; p.hidden = true; fw.done = ["er", "ошибка"]; say("Связь прервалась. Попробуйте на странице http://" + IOT.host + "/update", "er"); fwUi(); };
  x.open("POST", "/update");
  if (B.cred) x.setRequestHeader("Authorization", "Basic " + btoa(unescape(encodeURIComponent(B.cred.u + ":" + B.cred.p))));
  x.send(d);
  fwUi();
}
/* Плата перезагружается: ядро подключится само, load() или событие open вызовут back() */
function wait() {
  fw.wait = Date.now();
  IOT.setSt("boot");
  clearTimeout(fw.t);
  fw.t = setTimeout(() => { if (fw && fw.wait) { fw.wait = 0; fw.done = ["wa", "не ответила"]; say("Плата пока не отвечает. Обновите страницу через минуту", "er"); fwUi(); } }, 120000);
}
function back() {
  if (!fw || !fw.wait || Date.now() - fw.wait < 3000) return;
  fw.wait = 0;
  clearTimeout(fw.t);
  const bt = S.err.bt || "";
  if (fw.fs) {
    fw.done = ["ok", "готово"];
    say("Готово, плата перезагрузилась. Веб-интерфейс мог измениться: обновите страницу.", "ok");
    note("Файловая система обновлена", "ok", 0, ["Обновить страницу", () => location.reload()]);
  } else if (bt && bt == fw.bt) {
    fw.done = ["wa", "та же сборка"];
    say("Плата перезагрузилась, но дата сборки прежняя (" + bt + "). Возможно, это был тот же файл.", "er");
  } else {
    fw.done = ["ok", "готово"];
    say("Готово, плата перезагрузилась." + (bt ? " Прошивка собрана " + bt + "." : ""), "ok");
  }
  fw.file = null;
  const f = $("#fwf");
  if (f) f.value = "";
  fwUi();
}

IOT.page({
  n: 22, id: "system", title: "Системные", icon: "gear", group: "Настройка",
  show(m, ctx) {
    icons();
    el = m; base = null; busy = false; paused = false; shown = 0; logOnly = false; sysText = null;
    if (fw && !fw.x && !fw.wait) fw = null;
    build();
    ctx.on("err", info);
    ctx.on("log", () => drawLog(false));
    ctx.on("open", () => { if (fw && fw.wait && formDirty()) req("/system|").then(back, () => {}); });
    ctx.on("st", () => { info(); drawLog(false); });
    if (IOT.isOpen()) load();
  },
  reload: load,
  dirty,
  leave() { el = null; }
});
})();
