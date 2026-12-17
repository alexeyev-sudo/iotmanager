/* Страница «Подключение»: сеть, точка доступа, MQTT, выходы при сбое, резервная копия */
"use strict";
(function () {
const { $, $$, h, add, ico, note, ask, word, pj, req, http, upload, allowed, S } = IOT;

const GROUPS = [
  { k: "cfg", t: "Элементы, сценарий и панель" },
  { k: "net", t: "Сеть Wi-Fi и точка доступа", r: /^(routerssid|routerpass|apssid|appass|wifirep_.*)$/ },
  { k: "mqtt", t: "MQTT", r: /^mqtt(Server|Port|Prefix|User|Pass)$/ },
  { k: "etc", t: "Название, время, вход и прочее" }];
const OWN = /^(id|ip|root)$/;  // у каждой платы своё, в копию не идёт
const MQTT = ["mqttServer", "mqttPort", "mqttPrefix", "mqttUser", "mqttPass"];
const MQ = { e1: "нет ответа сервера", e2: "связь разорвана", e3: "ошибка соединения, проверьте адрес", e4: "отключено", e5: "Подключено",
  e6: "сервер не принял версию", e7: "сервер отклонил имя платы", e8: "сервер недоступен", e9: "неверный логин или пароль",
  e10: "нет прав на подключение", e11: "не используется", e12: "пустой логин или пароль", e13: "Подключение…" };
const RSSI = ["", "нет сигнала", "сигнал очень слабый", "сигнал слабый", "сигнал хороший", "сигнал очень хороший", "сигнал отличный"];
const D1 = { 0: "D3", 1: "TX", 2: "D4", 3: "RX", 4: "D2", 5: "D1", 12: "D6", 13: "D7", 14: "D5", 15: "D8", 16: "D0" };

const list = v => (Array.isArray(v) ? v : [v]).map(x => x == null ? "" : String(x));
const is32 = () => /^esp32/.test(S.err.bn || "");
const pinList = () => is32() ? [0, 1, 2, 3, 4, 5, 12, 13, 14, 15, 16, 17, 18, 19, 21, 22, 23, 25, 26, 27, 32, 33] : [0, 1, 2, 3, 4, 5, 12, 13, 14, 15, 16];
const groupOf = k => OWN.test(k) ? "" : GROUPS[1].r.test(k) ? "net" : GROUPS[2].r.test(k) ? "mqtt" : "etc";

/* Выходы при сбое: "12=1, 13=0" -> [[12,1],[13,0]], непонятные части отдельно */
function parsePins(s) {
  const ok = [], bad = [];
  String(s || "").split(/[,; ]+/).forEach(x => {
    if (!x) return;
    const m = /^(\d+)=([01])$/.exec(x);
    if (m && pinList().includes(+m[1])) ok.push([+m[1], +m[2]]); else bad.push(x);
  });
  return { ok, bad };
}
const pinsText = a => a.map(p => p[0] + "=" + p[1]).join(", ");

/* Значения формы в одном виде, и из настроек платы, и со страницы: так их можно сравнить */
function fromSet(s) {
  const ss = list(s.routerssid), pp = list(s.routerpass), nets = ss.map((x, i) => [x, pp[i] || ""]);
  if (!nets.length) nets.push(["", ""]);
  return { name: s.name || "", serverip: s.serverip || "", nets, apssid: s.apssid || "", appass: s.appass || "",
    mqttServer: s.mqttServer || "", mqttPort: s.mqttPort == null ? "" : String(s.mqttPort), mqttPrefix: s.mqttPrefix || "",
    mqttUser: s.mqttUser || "", mqttPass: s.mqttPass || "", pins: pinsText(parsePins(s.safePins).ok) };
}
const tidy = f => Object.assign({}, f, { nets: f.nets.filter((n, i) => !i || n[0] || n[1]) });
const same = (a, b) => JSON.stringify(tidy(a)) == JSON.stringify(tidy(b));

function problems(f) {
  const r = [];
  if (!f.apssid.trim()) r.push(["apssid", "У точки доступа нет названия."]);
  if (f.appass && f.appass.length < 8) r.push(["appass", "Короче 8 знаков: с таким точка включится без пароля. Удлините или очистите поле."]);
  f.nets.forEach((n, i) => { if (n[0] && n[1] && n[1].length < 8) r.push(["np" + i, "Пароль сети «" + n[0] + "» короче 8 знаков, с таким подключиться нельзя."]); });
  f.nets.forEach((n, i) => { if (i && n[1] && !n[0]) r.push(["ns" + i, "У сети нет названия."]); });
  if (f.mqttServer.trim() && !(/^\d+$/.test(f.mqttPort) && +f.mqttPort > 0 && +f.mqttPort < 65536)) r.push(["mqttPort", "Порт: число от 1 до 65535, обычно 1883."]);
  const seen = {};
  f.pinRows.forEach((p, i) => { if (seen[p[0]]) r.push(["pin" + i, "Вывод " + p[0] + " указан дважды."]); seen[p[0]] = 1; });
  return r;
}

let lastErr = "", putSent = false, unsure = false;  // putSent: настройки ушли на плату, и она могла их записать  // сообщение о прерванной записи: зелёная заметка после переподключения его не заменяет
let el, base = null, nets = [], pinRows = [], pinsBad = [], lastNet = 0, scanning = false, busy = false;

/* ---------- разметка ---------- */
function inp(id, o) { return h("input.in", Object.assign({ id, autocomplete: "off", spellcheck: "false", "data-f": "" }, o || {})); }
function pw(id, o) {
  return h("div.ig", null, inp(id, Object.assign({ class: "in hid" }, o)),
    h("button.ib.eye", { type: "button", "aria-label": "Показать пароль", "aria-pressed": "false" }, ico("eye")));
}
function fld(id, label, input, hint) {
  return h("div.f", { "data-m": "" }, h("label", { for: id, text: label }), input, h("p.msg"), hint ? h("p.hint", { text: hint }) : null);
}
function card(icon, title, pill, ...body) {
  return h("section.card", null, h("header", null, ico(icon), h("h2", { text: title }), pill), h("div.bd", null, body));
}
function det(title, cnt, wide, ...body) {
  const d = h("details", { "data-wide": wide ? "" : null }, h("summary", null, ico("chev"), title, cnt), h("div.dd", null, body));
  if (wide && innerWidth >= 1600) d.open = true;
  return d;
}

function build() {
  el.textContent = "";
  el.append(h("div.head", null, h("h1", { text: "Подключение" }), h("p", { text: "Сеть, MQTT и резервная копия" }), h("span.sp"),
    h("button.btn.dng", { type: "button", onclick: rebootAsk, title: "Перезагрузить плату" }, ico("rbt"), h("span", { text: "Перезагрузить" }))));

  const wifi = card("wifi", "Сеть Wi-Fi", h("span.pill.mu#wst"),
    h("div.f", { "data-m": "" }, h("label", { for: "ns0", text: "Название сети" }),
      h("div.combo", null, h("div.ig", null, inp("ns0", { maxlength: 32, "data-net": 0 }),
        h("button.ib#scan", { type: "button", "aria-haspopup": "listbox", "aria-expanded": "false", onclick: scan }, ico("find"), "Найти")),
        h("div.pop#pop", { hidden: true, role: "listbox" })), h("p.msg")),
    fld("np0", "Пароль", pw("np0", { maxlength: 64 })),
    det("Запасные сети ", h("span.cnt#spareN", { text: "0" }), false,
      h("p.hint", { text: "Плата подключится к той, что окажется доступна." }), h("div.dd#spare"),
      h("div", null, h("button.btn.lnk", { type: "button", onclick: addNet }, ico("plus"), "Добавить сеть"))));

  const mqtt = card("cloud", "MQTT", h("span.pill.mu#mst"),
    h("div.two.port", { "data-m": "" },
      h("div.f", null, h("label", { for: "mqttServer", text: "Сервер" }), inp("mqttServer", { placeholder: "не используется" })),
      h("div.f", null, h("label", { for: "mqttPort", text: "Порт" }), inp("mqttPort", { inputmode: "numeric", maxlength: 5, placeholder: "1883" })),
      h("p.msg")),
    fld("mqttPrefix", "Префикс", inp("mqttPrefix")),
    h("div.two", null,
      h("div.f", null, h("label", { for: "mqttUser", text: "Пользователь" }), inp("mqttUser")),
      h("div.f", null, h("label", { for: "mqttPass", text: "Пароль" }), pw("mqttPass"))),
    h("div", null, h("button.btn.lnk#mqre", { type: "button", hidden: true, onclick: mqttAgain,
      title: "Плата сразу попробует подключиться с сохранёнными настройками, без паузы между попытками. Подробности - в журнале" }, ico("rbt"), "Подключить заново")));

  const ap = card("ap", "Точка доступа", h("span.pill.mu#ast"),
    h("p.hint", { text: "Включается сама, если сеть Wi-Fi недоступна. Адрес платы тогда 192.168.4.1" }),
    fld("apssid", "Название", inp("apssid", { maxlength: 32 })),
    fld("appass", "Пароль", pw("appass", { maxlength: 63, placeholder: "без пароля" })));

  const dev = card("chip", "Устройство", null,
    fld("name", "Название", inp("name", { maxlength: 60 })),
    fld("serverip", "Сервер обновления", inp("serverip", { placeholder: "http://адрес" })),
    h("div.kv#kv"));

  const safe = card("shield", "Выходы при сбое", h("span.pill.mu#sfN"),
    h("div.dd#pins", { style: "padding:0" }),
    h("p.warn#pinBad", { hidden: true }),
    h("div", null, h("button.btn.lnk", { type: "button", onclick: addPin }, ico("plus"), "Добавить вывод")),
    det("Когда это срабатывает", null, true, h("p.hint", { text: "Если плата пять раз подряд перезагрузилась из-за сбоя, она запускается без конфигурации и сценария, и выходами никто не управляет. Эти выводы она тогда выставит сама. Например, для фазового диммера вентилятора это открытый симистор, то есть полная скорость." })));

  const parts = h("div.dd#parts", null, GROUPS.map(g => h("label.chk", null, h("input", { type: "checkbox", checked: true, value: g.k, onchange: partsN }), g.t)));
  const bk = card("box", "Резервная копия", null,
    h("p.hint", { text: "Вся плата в одном файле: для запаса или переноса на другую плату. В файле есть пароли." }),
    h("div.row", null,
      h("button.btn#dl", { type: "button", onclick: download }, ico("dl"), "Скачать"),
      h("button.btn", { type: "button", onclick: () => { const f = $("#file"); f.value = ""; f.click(); } }, ico("ul"), "Восстановить…"),
      h("input#file", { type: "file", accept: ".json,.txt,application/json", hidden: true, onchange: restorePick })),
    det("Что входит в копию ", h("span.cnt#bkN", { text: "4 из 4" }), true, parts));

  el.append(h("div.grid", null, wifi, mqtt, ap, dev, safe, bk),
    h("div.bar#bar", null, h("span.st#st", { text: "Загрузка…" }), h("button.btn.lnk.bad-n#prob", { type: "button", hidden: true, onclick: toBad }),
      h("span.sp"), h("button.btn.lnk#undo", { type: "button", hidden: true, onclick: () => fill(base) }, ico("x"), h("span", { text: "Отменить" })),
      h("button.btn.pri#save", { type: "button", disabled: true, onclick: save, text: "Сохранить" })));

  el.addEventListener("input", upd);
  el.addEventListener("change", upd);
  el.addEventListener("focusin", e => { if (e.target.dataset.net != null) lastNet = +e.target.dataset.net; });
  document.addEventListener("click", popOut);
  document.addEventListener("keydown", popKey);
}

/* ---------- запасные сети и выводы ---------- */
function drawNets() {
  const w = $("#spare");
  w.textContent = "";
  nets.slice(1).forEach((n, k) => {
    const i = k + 1;
    const row = h("div.net", { "data-m": "" },
      h("div.f", null, h("label", { for: "ns" + i, text: "Сеть " + (i + 1) }), inp("ns" + i, { maxlength: 32, "data-net": i, value: n[0] })),
      h("div.f", null, h("label", { for: "np" + i, text: "Пароль" }), pw("np" + i, { maxlength: 64, value: n[1] })),
      h("button.ib.x", { type: "button", "aria-label": "Убрать сеть " + (i + 1), onclick: () => { nets = readNets(); nets.splice(i, 1); drawNets(); upd(); } }, ico("x")),
      h("p.msg"));
    w.append(row);
  });
  $("#ns0").value = nets[0][0];
  $("#np0").value = nets[0][1];
  $("#spareN").textContent = nets.length - 1;
}
function readNets() { return nets.map((n, i) => [($("#ns" + i) || {}).value || "", ($("#np" + i) || {}).value || ""]); }
function addNet() {
  nets = readNets();
  nets.push(["", ""]);
  drawNets();
  upd();
  $("#ns" + (nets.length - 1)).focus();
}
function drawPins() {
  const w = $("#pins"), all = pinList();
  w.textContent = "";
  if (!pinRows.length) w.append(h("p.hint", { text: "Не заданы: в безопасном режиме выводы останутся как при включении платы." }));
  pinRows.forEach((p, i) => {
    const ps = h("select.in#pin" + i, { "aria-label": "Вывод", "data-f": "" }, all.concat(all.includes(p[0]) ? [] : [p[0]]).map(n =>
      h("option", { value: n, text: "GPIO" + n + (!is32() && D1[n] ? " (" + D1[n] + ")" : ""), selected: n == p[0] })));
    const lv = h("select.in", { "aria-label": "Уровень", "data-f": "" },
      h("option", { value: 1, text: "1 — высокий", selected: p[1] == 1 }), h("option", { value: 0, text: "0 — низкий", selected: p[1] == 0 }));
    ps.onchange = () => { p[0] = +ps.value; upd(); };
    lv.onchange = () => { p[1] = +lv.value; upd(); };
    w.append(h("div.pinr", { "data-m": "" }, ps, lv,
      h("button.ib.x", { type: "button", "aria-label": "Убрать вывод", onclick: () => { pinRows.splice(i, 1); drawPins(); upd(); } }, ico("x")), h("p.msg")));
  });
  const b = $("#pinBad");
  b.hidden = !pinsBad.length;
  b.textContent = "В настройках есть непонятные записи: " + pinsBad.join(", ") + ". При сохранении они будут убраны.";
}
function addPin() {
  const used = pinRows.map(p => p[0]), free = pinList().find(n => !used.includes(n) && n >= 12);
  pinRows.push([free == null ? pinList()[0] : free, 1]);
  drawPins();
  upd();
}

/* ---------- заполнение и чтение ---------- */
function fill(s) {
  const f = fromSet(s);
  ["name", "serverip", "apssid", "appass", "mqttServer", "mqttPort", "mqttPrefix", "mqttUser", "mqttPass"].forEach(k => { $("#" + k).value = f[k]; });
  nets = f.nets;
  drawNets();
  const p = parsePins(s.safePins);
  pinRows = p.ok;
  pinsBad = p.bad;
  drawPins();
  upd();
}
function read() {
  const v = k => $("#" + k).value;
  const f = { name: v("name"), serverip: v("serverip"), nets: readNets(), apssid: v("apssid"), appass: v("appass"),
    mqttServer: v("mqttServer"), mqttPort: v("mqttPort").trim(), mqttPrefix: v("mqttPrefix"), mqttUser: v("mqttUser"), mqttPass: v("mqttPass"),
    pins: pinsText(pinRows) };
  Object.defineProperty(f, "pinRows", { value: pinRows.slice() });
  return f;
}
function dirty() { return !!base && !!$("#name") && !same(read(), fromSet(base)); }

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
function upd() {
  if (!base) return;
  const d = dirty();
  showProblems();
  $("#bar").classList.toggle("dirty", d);
  $("#st").textContent = d ? "Есть несохранённые изменения" : "Сохранено на плате";
  $("#save").disabled = !d || busy;
  $("#undo").hidden = !d || busy;
  const n = pinRows.length;
  $("#sfN").textContent = n ? n + " " + word(n, "вывод", "вывода", "выводов") : "не заданы";
  status();
}
function partsN() { $("#bkN").textContent = $$("#parts input:checked").length + " из 4"; }

/* ---------- состояние в заголовках карточек ---------- */
function pill(id, cls, text) { const p = $("#" + id); if (p) { p.className = "pill " + cls; p.textContent = text; } }
function status() {
  if (!$("#wst")) return;
  const e = S.err, s = S.set;
  if (e.passer == 1) pill("wst", "er", "пароль не подошёл");
  else if (e.rssi > 0) pill("wst", "ok", "подключено, " + RSSI[e.rssi]);
  else if (e.rssi === 0) pill("wst", "wa", "не подключена");
  else pill("wst", "mu", "");
  const srv = ($("#mqttServer") || {}).value;
  const re = $("#mqre");
  if (re) re.hidden = !String(base && base.mqttServer || "").trim() || e.mqtt == "e5";
  if (!String(srv || "").trim()) pill("mst", "mu", "не используется");
  else if (e.mqtt == "e5") pill("mst", "ok", MQ.e5);
  else if (e.mqtt == "e13") pill("mst", "wa", MQ.e13);
  else if (MQ[e.mqtt]) pill("mst", "er", MQ[e.mqtt]);
  else pill("mst", "mu", "");
  pill("ast", IOT.host == "192.168.4.1" ? "ok" : "mu", IOT.host == "192.168.4.1" ? "вы подключены через неё" : "");
  const kv = $("#kv");
  kv.textContent = "";
  [["ID платы", s.id], ["Адрес", s.ip], ["Плата", e.bn], ["Прошивка", e.bver]].forEach(x => { if (x[1]) kv.append(h("span", null, x[0] + " ", h("b", { text: x[1] }))); });
}

/* ---------- поиск сетей ---------- */
function popOpen(on) { $("#pop").hidden = !on; $("#scan").setAttribute("aria-expanded", on); }
function popOut(e) { if ($("#pop") && !$("#pop").hidden && !e.target.closest(".combo")) popOpen(false); }
function popKey(e) {
  const p = $("#pop");
  if (!p || p.hidden) return;
  if (e.key == "Escape") { popOpen(false); $("#scan").focus(); }
  if (/Arrow(Down|Up)/.test(e.key)) {
    const o = $$(".opt", p), i = o.indexOf(document.activeElement);
    if (o.length) { e.preventDefault(); o[(i + (e.key == "ArrowDown" ? 1 : o.length - 1)) % o.length].focus(); }
  }
}
function drawSsid() {
  const p = $("#pop");
  if (!p || p.hidden) return;
  const names = Object.values(S.ssid || {}).filter(x => x && !/^Scan?ning/i.test(x));
  p.textContent = "";
  if (!names.length) { p.append(h("p", { text: scanning ? "Ищу сети…" : "Сетей не найдено" })); return; }
  names.forEach(n => p.append(h("button.opt", { type: "button", role: "option", onclick: () => pickNet(n) }, ico("wifi"), h("span", { text: n }))));
  if (scanning) p.append(h("p", { text: "Поиск ещё идёт, список обновится" }));
}
function pickNet(n) {
  nets = readNets();
  const i = lastNet < nets.length ? lastNet : 0;
  if (nets[i][0] != n) { nets[i] = [n, ""]; drawNets(); }
  popOpen(false);
  upd();
  $("#np" + i).focus();
}
async function scan() {
  if (!$("#pop").hidden) return popOpen(false);
  popOpen(true);
  scanning = true;
  drawSsid();
  try { await req("/scan|"); } catch (e) { note(e.message, "er", 5000); }
  drawSsid();
  setTimeout(() => { scanning = false; drawSsid(); }, 8000);  // новый список плата пришлёт сама, когда поиск закончится
}

/* ---------- загрузка и сохранение ---------- */
/* keep: на странице правки, и неизвестно, записала ли их плата. Если на плате то же самое, форма становится чистой,
   иначе правки остаются */
async function load(keep) {
  if (busy) return;
  try {
    const r = await req("/system|");  // настройки и состояние
    if (!r.json("settin")) throw new Error("Плата не прислала настройки");
    const was = keep && base ? read() : null;
    base = JSON.parse(JSON.stringify(S.set));
    if (was && !same(was, fromSet(base))) { upd(); return; }
    fill(base);
    if (was && !pending()) note("Плата успела записать настройки", "ok", 4000);
  } catch (e) {
    if ($("#st")) $("#st").textContent = e.message;
    return;
  }
  if (!pending()) return;
  busy = true; upd();
  try {
    await relayout(base); pend(false);
    if (lastErr) note(lastErr + " Адреса виджетов уже обновлены по настройкам платы.", "er");
    else note("Адреса виджетов обновлены по настройкам платы", "ok", 4000);
  } catch (e) { note((lastErr ? lastErr + " " : "") + "Адреса виджетов не обновлены: " + e.message, "er"); }
  lastErr = "";
  busy = false; upd();
}

function toSet(f) {
  const s = Object.assign({}, S.set);
  s.name = f.name; s.serverip = f.serverip;
  const n = f.nets.filter((x, i) => !i || x[0]);
  s.routerssid = n.length == 1 ? n[0][0] : n.map(x => x[0]);
  s.routerpass = n.length == 1 ? n[0][1] : n.map(x => x[1]);
  s.apssid = f.apssid; s.appass = f.appass;
  s.mqttServer = f.mqttServer.trim(); s.mqttPrefix = f.mqttPrefix; s.mqttUser = f.mqttUser; s.mqttPass = f.mqttPass;
  s.mqttPort = /^\d+$/.test(f.mqttPort) ? +f.mqttPort : f.mqttPort;
  s.safePins = f.pins;
  return s;
}
const nv = v => v == null ? "" : typeof v == "object" ? JSON.stringify(v) : String(v);
const changed = (a, b, keys) => keys.some(k => nv(a[k]) != nv(b[k]));

/* Свежие настройки с платы. Без них копия вышла бы пустой, а восстановление стёрло бы остальные настройки */
async function fresh() {
  await allowed();
  const st = (await req("/system|")).json("settin");
  if (!st || typeof st != "object" || Array.isArray(st) || !Object.keys(st).length) throw new Error("Плата не прислала настройки");
  if (!base && !busy) { base = JSON.parse(JSON.stringify(st)); fill(base); }
  return JSON.parse(JSON.stringify(st));
}

/* Адреса виджетов зависят от настроек. Если запись прервалась на полпути, отметка остаётся, и при следующей
   загрузке страницы layout.json собирается заново по тому, что записано на плате */
const PEND = "iotm_relayout_" + IOT.host;
function pend(v) { try { v ? localStorage.setItem(PEND, "1") : localStorage.removeItem(PEND); } catch (e) {} }
function pending() { try { return !!localStorage.getItem(PEND); } catch (e) { return false; } }
const NETK = ["routerssid", "routerpass", "apssid", "appass"];

async function putSettings(s) {
  const t = JSON.stringify(s);
  if (new Blob([t]).size > 4000) throw new Error("Настройки слишком большие для платы (больше 4000 байт)");
  let r;
  putSent = true;
  try { r = await req("/sgnittes|" + t, { t: 30000 }); }
  catch (e) {
    if (!/прервалась/.test(e.message) || IOT.B.st == "away") throw e;
    /* Плате не хватило памяти на большое сообщение, и она закрыла связь. Тот же файл уходит через /edit:
       плата проверит его и перечитает настройки */
    await upload("/settings.json", t);
    S.set = s;
    return;
  }
  const ok = r.json("issave");
  if (!ok || !ok.ok) throw new Error("Плата не записала настройки");
  S.set = s;
}
/* Адреса виджетов содержат префикс MQTT и ID платы: при их смене layout.json собирается заново */
async function relayout(s) {
  await allowed();
  const g = async (n, may) => { const r = await http(n); if (r.status == 404 && may) return []; if (!r.ok) throw new Error("Плата не отдала " + n); return r.json(); };
  const cfg = await g("/config.json", 1), wid = await g("/widgets.json");
  const lay = JSON.stringify(IOT.buildLayout(cfg, wid, s));
  if (new Blob([lay]).size < 3500) {
    const r = await req("/tuoyal|" + lay, { t: 30000 }), ok = r.json("issave");
    if (!ok || !ok.ok) throw new Error("Плата не записала layout.json");
  } else await upload("/layout.json", lay);
}

/* Переподключить MQTT с тем, что уже записано на плате. После неудач плата ждёт до 5 минут, а так пробует сразу */
async function mqttAgain() {
  if (busy) return;
  const b = $("#mqre");
  b.disabled = true;
  note("Подключаю MQTT заново…");
  try {
    await req("/mqtt|", { t: 30000 });
    note("Плата попробовала подключиться. Итог - в строке состояния MQTT, подробности - в журнале платы", "ok", 6000);
  } catch (e) { note("Не удалось: " + e.message, "er", 6000); }
  b.disabled = false;
}

async function save() {
  if (busy) return;
  if (showProblems().length) { note("Исправьте отмеченные поля", "er", 4000); toBad(); return; }
  const s = toSet(read()), old = base, relay = nv(s.mqttPrefix) != nv(old.mqttPrefix);
  let step = "";
  busy = true; upd();
  try {
    note("Сохраняю настройки…");
    if (relay) pend(true);
    lastErr = ""; putSent = false;
    await putSettings(s);
    if (changed(s, old, MQTT)) { step = "переподключить MQTT"; note("Подключаю MQTT заново…"); await req("/mqtt|", { t: 30000 }); }
    if (relay) { step = "обновить адреса виджетов"; note("Обновляю адреса виджетов…"); await relayout(s); pend(false); }
    base = JSON.parse(JSON.stringify(s));
    busy = false;
    fill(base);
    if (changed(s, old, NETK)) note("Сохранено. Новые настройки Wi-Fi начнут действовать после перезагрузки.", "ok", 0, ["Перезагрузить", rebootAsk]);
    else note("Сохранено", "ok", 4000);
    IOT.emit("set");
  } catch (e) {
    busy = false;
    if (!step) {
      upd();
      if (!putSent) { if (relay) pend(false); note("Не сохранено: " + e.message, "er"); return; }
      // отметка остаётся: повторная сборка адресов виджетов ничего не портит
      unsure = true;
      note("Неизвестно, записала ли плата настройки: " + e.message + ". Страница проверит, когда связь вернётся.", "er");
      return;
    }
    base = JSON.parse(JSON.stringify(s));
    fill(base);
    lastErr = "Настройки записаны, но " + step + " не удалось: " + e.message + ".";
    note(lastErr + (pending() ? " Адреса виджетов обновятся, когда эта страница снова загрузится." : ""), "er");
  }
}

async function rebootAsk() {
  if (dirty() && !(await ask("Изменения на странице не сохранены. Всё равно перезагрузить?", { ok: "Перезагрузить", danger: true }))) return;
  if (!(await ask("Перезагрузить плату «" + (S.set.name || IOT.host) + "»?", { ok: "Перезагрузить", danger: true }))) return;
  IOT.reboot().catch(e => note(e.message, "er"));
}

/* ---------- резервная копия ---------- */
function pick(set, sel) { const o = {}; Object.keys(set || {}).forEach(k => { if (sel[groupOf(k)]) o[k] = set[k]; }); return o; }
async function getText(n) { const r = await http(n); return r.ok ? r.text() : r.status == 404 ? null : Promise.reject(new Error("Плата не отдала " + n)); }

async function download() {
  const sel = {};
  $$("#parts input:checked").forEach(c => { sel[c.value] = 1; });
  if (!Object.keys(sel).length) return note("Отметьте, что сохранить в копию", "er", 4000);
  if (dirty() && !(await ask("На странице есть несохранённые изменения. В копию попадёт то, что записано на плате. Продолжить?"))) return;
  const btn = $("#dl");
  btn.disabled = true;
  try {
    const s = await fresh(), d = new Date(), two = n => (n < 10 ? "0" : "") + n;
    const b = { mark: "iotm-backup", ver: 1, name: s.name || "", date: d.getFullYear() + "-" + two(d.getMonth() + 1) + "-" + two(d.getDate()) + " " + two(d.getHours()) + ":" + two(d.getMinutes()),
      board: S.err.bn || "", fw: S.err.bver || "" };
    const set = pick(s, sel);
    if (Object.keys(set).length) b.settings = set;
    if (sel.cfg) {
      const c = await getText("/config.json");
      b.config = (c ? pj(c) : []) || [];
      b.config.forEach(i => { delete i.show; });
      const sc = await getText("/scenario.txt");
      b.scenario = sc == null ? "" : sc;
      const ds = await getText("/dash.json");
      if (ds && pj(ds)) b.dash = pj(ds);
    }
    const name = ("iotm-" + (b.name || "плата") + "-" + b.date.slice(0, 10)).replace(/[\\\/:*?"<>|\s]+/g, "_") + ".json";
    const a = h("a", { download: name, href: URL.createObjectURL(new Blob([JSON.stringify(b, null, 1)], { type: "application/json" })) });
    document.body.append(a);
    a.click();
    setTimeout(() => { URL.revokeObjectURL(a.href); a.remove(); }, 1000);
    note("Копия скачана: " + name, "ok", 5000);
  } catch (e) {
    note("Копия не сделана: " + e.message, "er");
  }
  btn.disabled = false;
}

/* Понимает копию платы, файл старой кнопки «Экспорт конфигурации» и отдельные config.json и settings.json */
function parse(text) {
  text = String(text).replace(/^﻿/, "");
  const i = text.indexOf("scenario=>");
  let b, r = {};
  try { b = JSON.parse(i >= 0 ? text.slice(0, i) : text); } catch (e) { throw new Error("Файл повреждён или это не копия платы"); }
  if (i >= 0 && b.mark === "iotm") {
    const j = text.slice(0, i);  // старый экспорт портил знаки & < >
    if (/&(amp|lt|gt);/.test(j) && !/[<>]|&(?!(amp|lt|gt);)/.test(j)) b = JSON.parse(j.replace(/&lt;/g, "<").replace(/&gt;/g, ">").replace(/&amp;/g, "&"));
    r.config = b.config; r.scenario = text.slice(i + 10);
  } else if (b && b.mark === "iotm-backup") r = b;
  else if (Array.isArray(b) && b.length && b.every(x => x && x.subtype)) r.config = b;
  else if (b && typeof b == "object" && "mqttServer" in b && "routerssid" in b) r.settings = b;
  else throw new Error("Это не копия платы");
  if (r.config && (!Array.isArray(r.config) || !r.config.every(x => x && typeof x == "object" && x.subtype))) throw new Error("Список элементов в файле повреждён");
  if (r.settings && (typeof r.settings != "object" || Array.isArray(r.settings))) throw new Error("Настройки в файле повреждены");
  if (r.dash && typeof r.dash != "object") delete r.dash;
  if (!r.config && !r.settings) throw new Error("В файле нет ни элементов, ни настроек");
  return r;
}
function inside(b) { const o = { cfg: !!b.config }; Object.keys(b.settings || {}).forEach(k => { const g = groupOf(k); if (g) o[g] = true; }); return o; }
const netsOf = v => list(v).filter(Boolean).join(", ");

function restorePick() {
  const f = $("#file").files[0];
  if (!f) return;
  const rd = new FileReader();
  rd.onload = () => { let b; try { b = parse(rd.result); } catch (e) { note(e.message, "er"); return; } restoreAsk(b, f.name); };
  rd.readAsText(f);
}
async function restoreAsk(b, fname) {
  if (dirty() && !(await ask("На странице есть несохранённые изменения, восстановление их заменит. Продолжить?", { ok: "Продолжить" }))) return;
  let now;
  try { now = await fresh(); } catch (e) { note("Восстановить нельзя: " + e.message, "er"); return; }
  const has = inside(b), s = b.settings || {}, info = [];
  info.push((b.name ? "Плата «" + b.name + "»" : "Файл " + fname) + [b.board, b.date].filter(Boolean).map(x => ", " + x).join(""));
  const sum = [];
  if (b.config) sum.push("элементов: " + b.config.length + (b.scenario != null ? ", есть сценарий" : "") + (b.dash ? ", есть панель" : ""));
  if (s.routerssid) sum.push("сеть: " + netsOf(s.routerssid));
  if (s.mqttServer) sum.push("MQTT: " + s.mqttServer);
  const boxes = GROUPS.filter(g => has[g.k]).map(g => h("label.chk", null, h("input", { type: "checkbox", checked: true, value: g.k }), g.t));
  const body = [info.join(""), sum.length ? sum.join("; ") : null];
  if (b.board && S.err.bn && b.board != S.err.bn) body.push(h("p.warn", { text: "Копия сделана с платы " + b.board + ", а это " + S.err.bn + ". Элементы и выводы могут не подойти." }));
  const box = h("div.dd", null, h("p.lb", { text: "Что восстановить" }), boxes);
  if (!(await ask(body.filter(Boolean).concat(box), { title: "Восстановить из копии", ok: "Восстановить" }))) return;
  const sel = {};
  $$("input:checked", box).forEach(c => { sel[c.value] = 1; });
  if (!Object.keys(sel).length) return;
  const picked = pick(s, sel), next = Object.assign({}, now, picked);
  const warn = [];
  if (("weblogin" in picked && picked.weblogin !== now.weblogin) || ("webpass" in picked && picked.webpass !== now.webpass))
    warn.push("Логин или пароль входа станут как в копии.");
  const pr = problems(Object.assign(fromSet(next), { pinRows: [] }));
  if (pr.length) warn.push("В настройках из копии есть ошибки: " + pr.map(p => p[1]).join(" "));
  if (warn.length && !(await ask(warn.concat("Продолжить?"), { ok: "Продолжить" }))) return;
  restore(b, sel, picked, next, now);
}
async function restore(b, sel, picked, next, now) {
  const relay = sel.cfg || (sel.mqtt && nv(next.mqttPrefix) != nv(now.mqttPrefix));
  const done = [], left = [];
  if (sel.cfg) left.push("применить элементы");
  if (Object.keys(picked).length) left.push("записать настройки");
  busy = true; upd();
  lastErr = "";
  try {
    await allowed();
    let wid = null;
    if (sel.cfg) {  // всё нужное читается до первой записи
      const wr = await http("/widgets.json");
      if (!wr.ok) throw new Error("Плата не отдала /widgets.json");
      wid = await wr.json();
      note("Записываю элементы…");
      await upload("/config.json", JSON.stringify(b.config));
      if (relay) pend(true);
      done.push("элементы записаны");
      if (b.scenario != null) await upload("/scenario.txt", b.scenario || " ");
      await upload("/layout.json", JSON.stringify(IOT.buildLayout(b.config, wid, next)));
      if (b.dash) await upload("/dash.json", JSON.stringify(b.dash));
      note("Применяю конфигурацию…");
      await req("/apply|", { t: 60000 });
      done.push("применены");
      left.shift();
    }
    if (Object.keys(picked).length) {
      note("Записываю настройки…");
      if (relay) pend(true);
      await putSettings(next);  // последним: без сети плата сразу переподключается
      done.push("настройки записаны");
      left.shift();
      if (sel.mqtt) { left.push("переподключить MQTT"); await req("/mqtt|", { t: 30000 }); left.pop(); }
      if (relay && !sel.cfg) await relayout(next);
    }
    pend(false);
    busy = false;
    base = JSON.parse(JSON.stringify(S.set));
    fill(base);
    if (sel.net || sel.etc) note("Восстановлено. Сеть и прочие настройки начнут действовать после перезагрузки.", "ok", 0, ["Перезагрузить", rebootAsk]);
    else note("Восстановлено", "ok", 5000);
  } catch (e) {
    busy = false; upd();
    lastErr = "Восстановление прервано: " + e.message + "." + (done.length
      ? " Уже сделано: " + done.join(", ") + "." + (left.length ? " Не сделано: " + left.join(", ") + ". Повторите восстановление." : "")
      : " На плате ничего не изменилось.");
    note(lastErr + (pending() ? " Адреса виджетов обновятся, когда эта страница снова загрузится." : ""), "er");
    if (!done.length) lastErr = "";
  }
}

IOT.page({
  id: "connection", title: "Подключение", icon: "link", group: "Настройка", n: 21,
  show(m, ctx) {
    el = m; base = null; busy = false; unsure = false;
    build();
    ctx.on("err", status);
    ctx.on("ssid", drawSsid);
    ctx.on("open", () => { if (unsure && dirty()) { unsure = false; load(true); } });
    if (IOT.isOpen()) load();
  },
  reload: load,
  loaded: () => !!base,
  dirty,
  leave() { document.removeEventListener("click", popOut); document.removeEventListener("keydown", popKey); }
});
})();
