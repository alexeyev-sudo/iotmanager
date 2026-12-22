/* Страница «Конфигуратор»: список элементов (config.json) и сценарий (scenario.txt) на одной странице, сохранение одно на оба:
   layout.json, config.json, затем сценарий (он и применяет конфигурацию). Данные модулей - window.IOT_CFG (p_config_data.js, gen_config.py).
   Проверка сценария повторяет src/classes/IoTScenario.cpp: если язык в прошивке меняется, меняйте и здесь */
"use strict";
(function () {
const { $, $$, h, ico, note, ask, word, pj, req, upload, S } = IOT;
const DATA = () => window.IOT_CFG || { MODS: {}, PROPS: {}, INFO: {}, DRV: [] };
const CAT = { virtual_elments: "Виртуальные", sensors: "Датчики", executive_devices: "Исполнительные устройства", screens: "Экраны" };
const CORE = ["subtype", "id", "widget", "page", "descr"];
const HIDE = new Set(["type", "subtype", "id", "widget", "page", "descr", "show", "customModifiers", "options", "num", "name", "moduleName"]);
/* Сообщение WebSocket плата держит в памяти целиком и требует ещё 4 КБ свободных сверху: больше этого - загрузкой файла */
const LIM = 3500;
const PUT = { layout: ["/tuoyal|", "/layout.json", "виджеты"], config: ["/gifnoc|", "/config.json", "элементы"], scenario: ["/oiranecs|", "/scenario.txt", "сценарий"] };

/* ---------- значки, которых нет в index.html ---------- */
const SYM = { del: "M4 7h16M9 7V4h6v3M6 7l1 13h10l1-13M10 11v6M14 11v6", dup: "M8 8h12v12H8zM4 16V4h12", undo: "M9 14 4 9l5-5M4 9h10a6 6 0 0 1 0 12h-3",
  grip: "M9 6h.01M15 6h.01M9 12h.01M15 12h.01M9 18h.01M15 18h.01", code: "M8 8l-4 4 4 4M16 8l4 4-4 4", list: "M9 6h11M9 12h11M9 18h11M4 6h.01M4 12h.01M4 18h.01",
  fmt: "M4 6h16M8 12h12M8 18h12M4 12h.01M4 18h.01" };
function icons() {
  const s = document.querySelector("body > svg"), NS = "http://www.w3.org/2000/svg";
  if (!s || document.getElementById("i-grip")) return;
  for (const n in SYM) {
    const y = document.createElementNS(NS, "symbol"), p = document.createElementNS(NS, "path");
    y.id = "i-" + n; y.setAttribute("viewBox", "0 0 24 24");
    p.setAttribute("d", SYM[n]);
    if (n == "grip") p.setAttribute("stroke-width", "3.2");
    y.append(p); s.append(y);
  }
}

/* ======================================================================================================
   Язык сценариев (перенесено из web_dash/scenario.js)
   ====================================================================================================== */
const SYS = {
  reboot: ["", "перезагрузить устройство"], digitalRead: ["пин", "прочитать цифровой вход, 0 или 1"], analogRead: ["пин", "прочитать аналоговый вход"],
  digitalWrite: ["пин, значение", "установить выход в 0 или 1"], digitalInvert: ["пин", "переключить выход"], deepSleep: ["секунды", "уснуть на указанное время"],
  getHours: ["", "текущий час"], getMinutes: ["", "текущая минута"], getSeconds: ["", "текущая секунда"], getMonth: ["", "текущий месяц"], getDay: ["", "число месяца"],
  gethhmm: ["", "время строкой, например \"07:30\". Можно сравнивать: gethhmm() >= \"07:30\""], gethhmmss: ["", "время строкой с секундами, например \"07:30:00\". Можно сравнивать"],
  getTime: ["", "дата и время строкой"], getRSSI: ["", "уровень сигнала Wi-Fi, dBm"], getIP: ["", "IP адрес устройства"], mqttPub: ["топик, значение", "отправить сообщение в MQTT"],
  getUptime: ["", "время работы с включения"], mqttIsConnect: ["", "1, если есть связь с MQTT"], wifiIsConnect: ["", "1, если есть сеть"],
  exit: ["причина", "прекратить выполнение сценария для этого события, причина попадёт в лог"], addPortMap: ["протокол, адрес, порт, адрес, порт", "проброс порта"]
};
const ANY = {  // есть у каждого элемента
  age: ["", "сколько секунд назад пришло последнее значение: if t1.age() > 60 then …"], setInterval: ["секунды", "изменить интервал элемента"],
  doByInterval: ["", "выполнить работу элемента сейчас, не дожидаясь интервала"], getIntFromNet: ["", "сколько секунд ещё доверять значению из сети, -1 если время вышло"],
  exit: ["", "прекратить выполнение сценария для этого события"]
};
const OPS = "= := += -= *= /= | & == != <= >= < > + - * /".split(" ");
const TWO = ["==", ":=", "!=", "<=", ">=", "++", "+=", "--", "-=", "*=", "/="];
const isOp = t => t.t === "op" && OPS.includes(t.v);

function lex(s) {
  const r = [], n = s.length;
  let i = 0, b, m;
  const put = t => r.push({ t, v: s.slice(b, i), s: b, e: i });
  while (i < n) {
    b = i; const c = s[i];
    if (/\s/.test(c)) { i++; continue; }
    if (c === ";") { i++; put("sep"); continue; }
    if (/[A-Za-z_]/.test(c)) { while (i < n && /[A-Za-z0-9_]/.test(s[i])) i++; m = s.slice(b, i); put(m === "if" || m === "then" || m === "else" ? "kw" : "id"); continue; }
    if (/[0-9]/.test(c)) { while (i < n && /[0-9.]/.test(s[i])) i++; put("num"); continue; }
    if (c === "#") { while (i < n && s[i] !== "\n" && s[i] !== "\r") i++; put("com"); continue; }
    if (c === "\"") {
      i++; while (i < n && s[i] !== "\"") i += s[i] === "\\" ? 2 : 1;
      const ok = i < n; i = Math.min(n, i + 1); put("str"); r[r.length - 1].open = !ok; continue;
    }
    if (TWO.includes(s.substr(i, 2))) { i += 2; put("op"); continue; }
    i++;
    if (/[^\x00-\x7f]/.test(c)) { while (i < n && /[^\x00-\x7f]/.test(s[i])) i++; put("bad"); } else put("op");
  }
  return r;
}

function moduleOf(it) { const M = DATA().MODS; for (const k in M) if (M[k].s.includes(it.subtype)) return M[k]; return null; }
/* items: {id: элемент}. Ответ [{s, e, level: err|warn|info, m}] */
function check(tokens, items) {
  const T = tokens.filter(t => t.t !== "com" && t.t !== "sep"), out = [], EOF = { t: "eof", v: "", s: -1, e: -1 };
  let p = 0, ids = null;
  const cur = () => T[p] || EOF, is = v => cur().t === "op" && cur().v === v;
  function say(t, level, m) { if (t === EOF) t = T[T.length - 1]; out.push({ s: t.s, e: t.e, level, m }); }
  function fail(t, m) { say(t, "err", m); throw out; }
  function expr(cond) {
    primary(cond);
    while (isOp(cur())) {
      const o = cur(); p++;
      if (cond && o.v === "=") say(o, "warn", "Одиночное = присваивает значение. Для сравнения нужно ==");
      primary(cond);
    }
  }
  function primary(cond) {
    const t = cur();
    if (t.t === "id") return ident(cond);
    if (t.t === "num") { p++; return; }
    if (t.t === "str") { if (t.open) fail(t, "Не закрыта кавычка"); p++; return; }
    if (t.v === "if" && t.t === "kw") return iff();
    if (is("-") || is("!")) { p++; return primary(cond); }
    if (is("(")) { p++; expr(cond); if (!is(")")) fail(cur() === EOF ? t : cur(), cur() === EOF ? "Не закрыта скобка (" : "Здесь ожидается )"); p++; return; }
    if (is("{")) { p++; while (!is("}")) { if (cur() === EOF) fail(t, "Не закрыта скобка {"); expr(cond); } p++; return; }
    if (t === EOF) fail(t, "Выражение не закончено");
    if (t.t === "bad") fail(t, "Русские буквы можно писать только в кавычках и после #");
    if (t.t === "kw") fail(t, t.v === "else" ? "Лишнее else: перед ним нет команды или блока if" : "Лишнее then");
    if (t.v === "++" || t.v === "--") fail(t, t.v + " ставится после переменной: a" + t.v);
    fail(t, "Здесь не ожидается " + t.v);
  }
  function ident(cond) {
    const t = cur(), it = items[t.v];
    let cmd = null; p++;
    if (is(".")) { p++; cmd = cur(); if (cmd.t !== "id") fail(cmd === EOF ? t : cmd, "После точки нужно имя функции"); p++; }
    if (!is("(")) {
      if (cmd) say(cmd, "warn", "После имени функции нужны скобки: " + t.v + "." + cmd.v + "()");
      t.k = it ? "var" : "unk"; if (cond) ids.push(t.v);
      if (!it) unknown(t);
      if (is("++") || is("--")) p++;
      return;
    }
    if (cmd) {
      t.k = it ? "var" : "unk"; cmd.k = "fn"; if (cond) ids.push(t.v);
      if (!it) unknown(t);
      else if (!ANY[cmd.v]) { const m = moduleOf(it); if (m && Object.keys(m.f).length && !m.f[cmd.v]) say(cmd, "warn", "У элемента " + t.v + " нет функции " + cmd.v); }
    } else {
      t.k = "sys";
      if (!SYS[t.v]) say(t, "warn", "Нет такой системной функции: " + t.v);
    }
    const open = cur(); p++;
    if (!is(")")) for (;;) {
      expr(cond);
      if (is(")")) break;
      if (!is(",")) fail(cur() === EOF ? open : cur(), cur() === EOF ? "Не закрыта скобка (" : "Между параметрами нужна запятая, после последнего скобка )");
      p++;
    }
    p++;
  }
  function unknown(t) { if (!/^on(Start|Init|Wifi)$|_onError$/.test(t.v)) say(t, "info", "Переменной " + t.v + " нет на этом устройстве. Проверьте имя, либо она приходит из сети"); else t.k = "var"; }
  function iff() {
    const t = cur(); p++; expr(true);
    if (!(cur().t === "kw" && cur().v === "then")) fail(cur() === EOF ? t : cur(), "После условия нужно then");
    p++; expr(false);
    if (cur().t === "kw" && cur().v === "else") { p++; expr(false); }
  }
  try {
    while (p < T.length) {
      const t = cur();
      if (t.t === "kw" && t.v === "if") {
        ids = []; iff();
        if (!ids.length) say(t, "warn", "В условии нет ни одной переменной, поэтому блок никогда не запустится");
      } else {
        const a = p;
        while (p < T.length && !(cur().t === "kw" && cur().v === "if")) p++;
        out.push({ s: t.s, e: T[p - 1].e, level: "warn", m: p - a === 1 && t.v === "}" ? "Лишняя скобка }" : "Это вне блока if и не выполняется" });
      }
    }
  } catch (e) { if (e !== out) throw e; }
  const w = { err: 0, warn: 1, info: 2 };
  return out.sort((x, y) => w[x.level] - w[y.level] || x.s - y.s);
}

/* Форматирование: меняются только пробелы и отступы, набор лексем сверяется */
function format(s) {
  const T = lex(s);
  let r = "", st = [], cont = 0, level = 0, closed = 0, ifLevel = 0, prev = null, un = false;
  if (!T.length || T.some(t => t.open)) return s;
  const same = T.map(t => t.t === "com" ? t.v.replace(/\s+$/, "") : t.v);
  T.forEach((t, i) => {
    const q = T[i - 1], nl = q ? s.slice(q.e, t.s).split("\n").length - 1 : 1;
    const value = prev && (prev.t === "num" || prev.t === "id" || prev.t === "str" || prev.v === ")" || prev.v === "++" || prev.v === "--" || prev.v === "}");
    if (nl) {
      const base = st.length ? st[st.length - 1] + 1 : 0;
      if (prev && prev.t === "kw" && prev.v !== "if" && t.v !== "{") cont++;
      else if (prev && (isOp(prev) || prev.v === "if" && prev.t === "kw")) cont = Math.max(cont, 1);
      else if (t.t === "kw" && t.v === "else" && prev && prev.v !== "}") cont = Math.max(0, cont - 1);
      else if (t.t !== "com") cont = 0;
      level = base + cont;
      if (t.v === "}" || t.v === ")") level = st.length ? st[st.length - 1] : 0;
      else if (t.v === "else" && prev && prev.v === "}") level = closed;
      else if (t.v === "{" && prev && prev.t === "kw") level = Math.max(base, level);
      r += (q ? "\n" + (nl > 1 ? "\n" : "") : "") + "  ".repeat(level);
    } else {
      let g = " ";
      if (t.t === "sep" || t.v === "," || t.v === ")" || t.v === "." || q.v === "." || q.v === "(" || q.v === "!" && q.t === "op") g = "";
      else if (t.v === "(" && q.t === "id") g = "";
      else if ((t.v === "++" || t.v === "--") && q.t === "id") g = "";
      else if (un && t.v !== "-" && t.v !== "--" && t.v !== "-=") g = "";
      if (t.t === "com") g = " ";
      r += g;
    }
    un = t.v === "-" && t.t === "op" && !value;
    if (t.t === "op" && (t.v === "{" || t.v === "(")) { st.push(t.v === "{" && prev && prev.v === "then" ? ifLevel : level); cont = 0; }
    if (t.t === "kw" && t.v === "if") ifLevel = level;
    if (t.t === "op" && (t.v === "}" || t.v === ")")) { if (st.length) closed = st.pop(); }
    r += same[i];
    if (t.t !== "com" && t.t !== "sep") prev = t;
  });
  r += "\n";
  const b = lex(r).map(t => t.v);
  return b.length === same.length && b.every((v, i) => v === same[i]) ? r : s;
}
const lineOf = (s, p) => s.slice(0, p).split("\n").length;

/* ======================================================================================================
   Редактор сценария: прозрачное поле поверх подсветки, номера строк, подсказки (из web_dash/scenario.js)
   ====================================================================================================== */
function editor(getItems, changed) {
  const ta = h("textarea.scn-ta#scTa", { wrap: "off", spellcheck: "false", autocapitalize: "off", autocomplete: "off", autocorrect: "off", "aria-label": "Сценарий" });
  const hl = h("pre.scn-hl", { "aria-hidden": "true" }), numIn = h("div"), num = h("div.scn-num", { "aria-hidden": "true" }, numIn);
  const box = h("div.scn-box", null, num, h("div.scn-ed", null, hl, ta));
  const info = h("div.scn-info", { "aria-live": "polite" }), list = h("div.scn-list"), unk = h("div.scn-unk", { hidden: true });
  const stat = h("span.scn-st");
  let tok = [], diag = [], items = {}, pop = null, pick = 0, opts = [], unkKey = "", last = "";

  function draw() {
    const s = ta.value;
    items = getItems(); tok = lex(s); diag = check(tok, items);
    const marks = diag.slice().reverse(), f = document.createDocumentFragment(), br = brackets();
    let at = 0;
    const gap = (a, b) => f.append(document.createTextNode(s.slice(a, b)));
    tok.forEach(t => {
      if (t.s > at) gap(at, t.s);
      let c = t.t === "id" ? "s-" + (t.k || "id") : t.t === "kw" || t.t === "num" || t.t === "str" || t.t === "com" ? "s-" + t.t : "";
      marks.forEach(d => { if (t.s >= d.s && t.e <= d.e && t.t !== "com") c += " d-" + d.level; });
      if (br.includes(t)) c += " s-br";
      f.append(c ? h("span", { class: c, text: t.v }) : document.createTextNode(t.v));
      at = t.e;
    });
    gap(at, s.length); f.append(document.createTextNode("\n "));
    hl.textContent = ""; hl.append(f);
    const n = s.split("\n").length, by = {};
    diag.forEach(d => { if (d.level !== "info") { const l = lineOf(s, d.s); if (by[l] !== "err") by[l] = d.level; } });
    numIn.textContent = "";
    for (let i = 1; i <= n; i++) numIn.append(h("div", { class: by[i] || null, text: i }));
    const bad = diag.filter(d => d.level === "err"), w = diag.filter(d => d.level === "warn");
    stat.textContent = bad.length ? "Ошибка: плата выполнит сценарий только до этого места" : w.length ? "Замечаний: " + w.length : tok.length ? "Ошибок нет" : "";
    stat.className = "scn-st " + (bad.length ? "er" : w.length ? "wa" : "ok");
    list.textContent = "";
    if (!bad.length && !w.length) list.append(h("p.hint", { text: tok.length ? "Ошибок и замечаний нет." : "Сценарий пуст." }));
    bad.concat(w).slice(0, 12).forEach(d => list.append(h("button", { type: "button", class: d.level, onclick: () => go(d.s, d.e) },
      h("b", { text: "Строка " + lineOf(s, d.s) + ". " }), d.m)));
    if (bad.length + w.length > 12) list.append(h("p.hint", { text: "и ещё " + (bad.length + w.length - 12) }));
    foreign(); sync();
  }
  /* имена, которых нет среди элементов. Слово, которое сейчас набирают, не показываем */
  function foreign() {
    const by = {}, p = document.activeElement === ta && ta.selectionStart === ta.selectionEnd ? ta.selectionStart : -1;
    diag.forEach(d => { if (d.level === "info" && d.e !== p) { const n = ta.value.slice(d.s, d.e); (by["$" + n] = by["$" + n] || []).push(d); } });
    const names = Object.keys(by), k = names.map(n => n + by[n].map(d => "," + d.s).join("")).join(" ");
    if (k === unkKey) return;
    unkKey = k;
    unk.textContent = ""; unk.hidden = !names.length;
    if (!names.length) return;
    unk.append("Нет среди элементов (" + names.length + "). Проверьте имя, либо оно приходит из сети:");
    const row = h("div");
    unk.append(row);
    names.slice(0, 20).forEach(n => {
      const at = by[n], l = at.map(d => lineOf(ta.value, d.s)).filter((x, j, a) => a.indexOf(x) === j);
      let i = 0;
      row.append(h("button", { type: "button", title: at.length > 1 ? "Перейти; следующее нажатие - к следующему месту" : "Перейти",
        onclick: () => { const d = at[i++ % at.length]; go(d.s, d.e); } }, h("b", { text: n.slice(1) }), " стр. " + l.slice(0, 6).join(", ") + (l.length > 6 ? "…" : "")));
    });
    if (names.length > 20) row.append(h("span", { text: "и ещё " + (names.length - 20) }));
  }
  function go(s, e) { ta.focus(); ta.setSelectionRange(s, e); const lh = parseFloat(getComputedStyle(ta).lineHeight) || 20; ta.scrollTop = Math.max(0, (lineOf(ta.value, s) - 4) * lh); sync(); caret(); }
  function sync() { hl.style.transform = "translate(" + -ta.scrollLeft + "px," + -ta.scrollTop + "px)"; numIn.style.transform = "translateY(" + -ta.scrollTop + "px)"; }
  function brackets() {
    if (document.activeElement !== ta || ta.selectionStart !== ta.selectionEnd) return [];
    const p = ta.selectionStart, pair = { "{": "}", "(": ")", "}": "{", ")": "(" }, i = tok.findIndex(t => t.t === "op" && pair[t.v] && (t.e === p || t.s === p));
    if (i < 0) return [];
    const a = tok[i].v, b = pair[a], d = a === "{" || a === "(" ? 1 : -1;
    let n = 0;
    for (let k = i; k >= 0 && k < tok.length; k += d) if (tok[k].t === "op") { if (tok[k].v === a) n++; if (tok[k].v === b && !--n) return [tok[i], tok[k]]; }
    return [];
  }
  /* замена через insertText: работает Ctrl+Z и приходит событие input */
  function replace(a, b, txt, caretAt) {
    ta.focus(); ta.setSelectionRange(a, b);
    let ok = false;
    try { ok = document.execCommand(txt ? "insertText" : "delete", false, txt); } catch (e) {}
    if (!ok || ta.value.substr(a, txt.length) !== txt) { if (!ok) ta.setRangeText(txt, a, b, "end"); ta.dispatchEvent(new Event("input", { bubbles: true })); }
    if (caretAt != null) ta.setSelectionRange(caretAt, caretAt);
  }
  function fmt() {
    const s = ta.value, r = format(s), top = ta.scrollTop;
    if (tok.some(t => t.open)) { stat.textContent = "Сначала закройте кавычку"; return; }
    if (r !== s) {
      const before = lex(s.slice(0, ta.selectionStart)).length;
      replace(0, s.length, r);
      const t = lex(r)[Math.max(0, before - 1)];
      ta.setSelectionRange(t ? t.e : 0, t ? t.e : 0); ta.scrollTop = top; caret();
    }
    stat.textContent = r === s ? "Уже отформатировано" : "Отформатировано. Отменить: Ctrl+Z";
  }
  /* справка о слове под курсором */
  function docFn(it, name) { const m = it && moduleOf(it); return ANY[name] || m && m.f[name] || null; }
  function caret() {
    const p = ta.selectionStart, i = tok.findIndex(t => t.s <= p && t.e >= p && t.t === "id"), t = tok[i];
    info.textContent = "";
    if (!t) return;
    const obj = tok[i - 1] && tok[i - 1].v === "." ? tok[i - 2] : null;
    const say = (b, x) => { info.append(h("b", { text: b }), x ? " - " + x : ""); };
    let d;
    if (obj) { d = docFn(items[obj.v], t.v); if (d) say(obj.v + "." + t.v + "(" + (ANY[t.v] ? d[0] : "") + ")", [d[1], ANY[t.v] ? "" : d[0]].filter(Boolean).join(". ")); }
    else if (t.k === "sys" && SYS[t.v]) say(t.v + "(" + SYS[t.v][0] + ")", SYS[t.v][1]);
    else if (items[t.v]) { d = items[t.v]; say(t.v, [d.descr, d.page, d.subtype].filter(Boolean).join(", ")); }
    const q = diag.find(g => g.level === "info" && g.s === t.s);
    if (q) info.textContent = q.m;
  }
  /* подсказки */
  function hide() { if (pop) { pop.remove(); pop = null; } }
  function suggest(force) {
    const p = ta.selectionStart, s = ta.value;
    hide();
    if (p !== ta.selectionEnd || tok.some(t => (t.t === "str" && t.s < p && (t.e > p || t.open)) || (t.t === "com" && t.s < p && t.e >= p))) return;
    let w = /[A-Za-z_][A-Za-z0-9_]*$/.exec(s.slice(0, p));
    w = w ? w[0] : "";
    if (/[0-9]$/.test(s.slice(0, p - w.length)) || /^[A-Za-z0-9_]/.test(s.slice(p))) return;
    const dot = /([A-Za-z_][A-Za-z0-9_]*)\s*\.\s*$/.exec(s.slice(0, p - w.length)), all = [];
    if (!dot && !force && !w) return;
    const fn = (n, d, par) => all.push({ n, d, ins: n + "()", back: par ? 1 : 0 });
    if (dot) {
      const it = items[dot[1]], m = it && moduleOf(it);
      if (m) Object.keys(m.f).forEach(k => fn(k, m.f[k][1], m.f[k][0]));
      Object.keys(ANY).forEach(k => { if (it && (!m || !m.f[k])) fn(k, ANY[k][1], ANY[k][0]); });
    } else {
      Object.keys(items).forEach(k => all.push({ n: k, d: items[k].descr || items[k].subtype || "", ins: k, back: 0 }));
      ["if", "then", "else"].forEach(k => all.push({ n: k, d: "", ins: k, back: 0 }));
      Object.keys(SYS).forEach(k => fn(k, SYS[k][1], SYS[k][0]));
    }
    const l = w.toLowerCase(), rank = o => o.n.toLowerCase().indexOf(l);
    /* после законченного условия первым предлагаем then */
    const pre = tok.filter(t => t.e <= p - w.length && t.t !== "com"), kw = pre.filter(t => t.t === "kw").pop(), z = pre[pre.length - 1];
    if (!dot && kw && kw.v === "if" && z !== kw && (z.t !== "op" || z.v === ")")) { all.unshift({ n: "then", d: "", ins: "then", back: 0 }); all.splice(all.findIndex((o, i) => i && o.n === "then"), 1); }
    /* по одной букве ищем только начало имени, иначе список слишком длинный */
    opts = all.filter(o => w.length === 1 && !force ? rank(o) === 0 : rank(o) >= 0).sort((a, b) => (rank(a) > 0) - (rank(b) > 0)).slice(0, 40);
    if (!opts.length || !force && opts.some(o => o.n === w)) return;
    pick = 0;
    pop = h("div.scn-pop", { role: "listbox" });
    opts.forEach((o, i) => {
      const e = h("div", { role: "option" }, o.ins, h("small", { text: o.d }));
      e.addEventListener("pointerdown", ev => ev.preventDefault());
      e.addEventListener("click", () => { pick = i; accept(); });
      pop.append(e);
    });
    pop.word = w.length;
    document.body.append(pop);
    mark();
    const r = at(p - w.length), ph = pop.offsetHeight;
    pop.style.left = Math.max(4, Math.min(r.left, innerWidth - pop.offsetWidth - 8)) + "px";
    pop.style.top = (r.bottom + ph + 6 > innerHeight && r.top > ph ? r.top - ph - 4 : r.bottom + 4) + "px";
  }
  function at(p) {
    const tw = document.createTreeWalker(hl, NodeFilter.SHOW_TEXT), r = document.createRange();
    let n;
    while ((n = tw.nextNode())) {
      if (p <= n.length) { r.setStart(n, p); r.setEnd(n, p); const q = r.getBoundingClientRect(); return q.bottom ? q : hl.getBoundingClientRect(); }
      p -= n.length;
    }
    return hl.getBoundingClientRect();
  }
  function mark() { [...pop.children].forEach((e, i) => { e.classList.toggle("on", i === pick); if (i === pick) e.scrollIntoView({ block: "nearest" }); }); }
  function accept() {
    const o = opts[pick], p = ta.selectionStart, a = p - pop.word;
    let ins = o.ins;
    hide();
    if (ins.slice(-2) === "()" && ta.value[p] === "(") ins = o.n;
    replace(a, p, ins);
    if (o.back && ins !== o.n) ta.setSelectionRange(a + ins.length - 1, a + ins.length - 1);
    caret();
  }

  ta.addEventListener("input", e => {
    changed(ta.value);
    draw(); caret();
    if (e.inputType === "insertText" || e.inputType === "insertCompositionText" || e.inputType === "deleteContentBackward" && pop) suggest(false); else hide();
  });
  ta.addEventListener("scroll", () => { sync(); hide(); });
  ta.addEventListener("blur", () => { hide(); setTimeout(foreign, 150); });
  ta.addEventListener("keydown", e => {
    if (e.isComposing) return;
    if (pop) {
      if (e.key === "ArrowDown" || e.key === "ArrowUp") { e.preventDefault(); pick = (pick + (e.key === "ArrowDown" ? 1 : opts.length - 1)) % opts.length; mark(); return; }
      if (e.key === "Enter" || e.key === "Tab") { e.preventDefault(); accept(); return; }
      if (e.key === "Escape") { e.preventDefault(); hide(); return; }
    }
    if (e.code === "Space" && e.ctrlKey) { e.preventDefault(); suggest(true); return; }
    if (e.key === "Enter" && !e.ctrlKey && !e.altKey) {
      /* новая строка с тем же отступом, после { на шаг глубже */
      const a = ta.selectionStart, b = ta.selectionEnd, s = ta.value, l = s.slice(s.lastIndexOf("\n", a - 1) + 1, a), ind = /^[ \t]*/.exec(l)[0];
      const deep = /[{(]\s*$/.test(l), close = deep && /^\s*[})]/.test(s.slice(b));
      e.preventDefault();
      replace(a, b, "\n" + ind + (deep ? "  " : "") + (close ? "\n" + ind : ""));
      const c = a + 1 + ind.length + (deep ? 2 : 0);
      ta.setSelectionRange(c, c); hide();
    }
  });
  function moved() {
    if (!document.contains(ta)) return;
    const k = ta.selectionStart + ":" + ta.selectionEnd + (document.activeElement === ta);
    if (k === last) return;
    last = k;
    if (document.activeElement === ta) { caret(); foreign(); }
    if (hl.querySelector(".s-br") || brackets().length) draw();
  }
  document.addEventListener("selectionchange", moved);
  ta.addEventListener("click", () => { hide(); moved(); });
  new ResizeObserver(sync).observe(ta);

  return {
    ta, box, info, list, unk, stat, draw, go, fmt,
    set(v) { ta.value = v; draw(); },
    insert(t) { const a = ta.selectionStart, b = ta.selectionEnd; replace(a, b, t, a + t.length); },
    off() { hide(); document.removeEventListener("selectionchange", moved); }
  };
}

/* ======================================================================================================
   Элементы
   ====================================================================================================== */
const GPIO = ["ButtonIn", "ButtonOut", "Pwm8266", "Pwm32", "Dht1122t", "Dht1122h", "Ds18b20", "Impulse", "Multitouch", "Buzzer", "IoTServo", "IoTWiegand",
  "BurstFireSSR", "Dimmer8266", "Dimmer32", "Sonar", "Encoder", "Ws2812b", "FreqMeterF", "Mhz19pwm", "DS2401", "IRremote", "RCswitch"];
const ONEPIN = ["Ds18b20", "Dht1122t", "Dht1122h", "Ds2423a", "Ds2423b"];  // на одном пине у них обычно несколько элементов
const PINK = /^(pin|pins|gatePin|zcPin|zc|triac|pinTrig|pinEcho|pinTx|pinRx|pinD0|pinD1)$/;

let el = null, base = null, cfg = [], scn = "", items = [], wids = [], hist = [], busy = false, exp = new Set(), filt = "", ed = null, prob = [], scnN = 0;
let editSnap = false, chkT = 0, uid = 0, drag = null, tab = "el";

const clone = o => JSON.parse(JSON.stringify(o));
const bytes = s => new Blob([s]).size;
const cmp = (a, b) => { a = String(a == null ? "" : a).trim(); b = String(b == null ? "" : b).trim(); return (a === "") - (b === "") || a.localeCompare(b, "ru", { numeric: true, sensitivity: "base" }); };
const isDrv = i => DATA().DRV.includes(i.subtype);
const tplOf = sub => items.find(x => x.subtype === sub) || null;
const cleanName = n => String(n || "").replace(/^\s*\d+\.\s*/, "");
function kindOf(sub) { const t = tplOf(sub); return t && t.name ? cleanName(t.name).replace(/\s*\([^)]*\)\s*$/, "") : ""; }
function propOf(sub, k) { const p = DATA().PROPS[sub]; return p && p[k] || {}; }
function valuesOf(sub, k) {
  let l = propOf(sub, k).values;
  if (!l) items.some(x => x.subtype === sub && x.options && Array.isArray(x.options[k]) && (l = x.options[k]));
  return l && l.length ? l.map(v => Array.isArray(v) ? [String(v[0]), String(v[1])] : [String(v), String(v)]) : null;
}
/* общие поля всех элементов: подсказка, если у модуля нет своей */
const COMMON = {
  round: "Знаков после запятой: 0 - целое (1.5 станет 2), 1 - одна цифра (1.5), 2 - две (1.25). -1 - не округлять",
  multiply: "Значение умножается на это число. 1 - без изменений",
  plus: "К значению прибавляется это число. 0 - без изменений",
  map: "Пересчёт диапазона: от,до,в_от,в_до, например 0,1024,0,100. Если первые два числа равны, не действует",
  needSave: "1 - помнить значение после перезагрузки, 0 - после перезагрузки брать val"
};
function hintOf(sub, k) { const i = DATA().INFO[sub]; return i && i.p[k] || COMMON[k] || ""; }
function wlabel(n) { const w = wids.find(x => x.name === n); return w ? w.label || w.name : n || ""; }
function byId(list) { const m = {}; list.forEach(i => { if (i && i.id != null && i.id !== "" && !m[i.id]) m[i.id] = i; }); return m; }
const who = (it, n) => "«" + (it.id || it.descr || "строка " + (n + 1)) + "»";

/* перед сохранением: свои модификаторы старого интерфейса в обычные поля, пустой порядок не нужен (как WM в старом) */
function clean(list) {
  return list.map(i0 => {
    const i = Object.assign({}, i0);
    (Array.isArray(i.customModifiers) ? i.customModifiers : []).forEach(m => { if (m && m.name && m.value) i[m.name] = m.value; });
    delete i.customModifiers; delete i.show;
    if (i.order == null || String(i.order).trim() === "") delete i.order;
    return i;
  });
}
function freeId(id, skip) {
  const has = new Set(cfg.filter(x => x !== skip).map(x => String(x.id))), b = String(id || "el").replace(/\d+$/, "") || "el";
  let n = 1;
  while (has.has(b + n)) n++;
  return b + n;
}

/* ---------- проверки (перенесено из web_dash/connect.js problems()) ---------- */
function gpio(i) {
  const r = {};
  if (!GPIO.includes(i.subtype)) return r;
  Object.keys(i).forEach(k => {
    if (!PINK.test(k)) return;
    String(i[k]).split(",").forEach(v => { v = v.trim(); if (/^\d+$/.test(v)) r[+v] = { k, zc: /^zc/.test(k) }; });  // датчик нуля у диммеров бывает общим
  });
  return r;
}
function problems(list, text) {
  const out = [], seen = {}, pins = {}, bn = String(S.err.bn || ""), e8 = /^esp82/.test(bn), e32 = /^esp32/.test(bn);
  const P = (i, k, lvl, m) => out.push({ i, k, lvl, m, w: i >= 0 ? who(list[i], i) : "" });
  let hi = false;
  list.forEach((it, n) => {
    const id = String(it.id == null ? "" : it.id).trim();
    if (!id) P(n, "id", "bad", "Не заполнен ID");
    else if (!/^[A-Za-z_][A-Za-z0-9_]*$/.test(id)) P(n, "id", "warn", "В ID только латинские буквы, цифры и _, первой буква. Иначе сценарий его не найдёт");
    if (id && seen[id] != null) P(n, "id", "bad", "ID «" + id + "» уже есть выше: сценарий и панель увидят только первый");
    else if (id) seen[id] = n;
    const own = gpio(it);
    Object.keys(own).map(Number).forEach(p => {
      const k = own[p].k;
      if ((e8 || e32) && p >= 6 && p <= 11 && (e32 || p !== 9 && p !== 10)) P(n, k, "bad", "Пин " + p + " занят флеш-памятью платы, с ним плата зависнет");
      if (e8 && p > 16 && p < 100) P(n, k, "bad", "Пина " + p + " у ESP8266 нет");
      if (e8 && (p === 1 || p === 3)) P(n, k, "warn", "Пин " + p + " занят портом Serial");
      if (e8 && [0, 2, 15].includes(p)) P(n, k, "warn", "Пин " + p + " участвует в запуске платы: внешняя схема может помешать ей включиться");
      if (!own[p].zc) (pins[p] = pins[p] || []).push(n);
    });
    if (isDrv(it) && hi) P(n, "", "warn", "Расширитель портов стоит ниже элементов с пинами от 100. Поднимите его выше, иначе их пины не настроятся");
    if (Object.keys(it).some(k => /pin/i.test(k) && Number(it[k]) >= 100)) hi = true;
  });
  Object.keys(pins).forEach(p => {
    const l = pins[p];
    if (l.length < 2 || l.every(n => ONEPIN.includes(list[n].subtype) && list[n].subtype.slice(0, 5) === list[l[0]].subtype.slice(0, 5))) return;
    l.forEach(n => P(n, gpio(list[n])[p].k, "warn", "Пин " + p + " есть и у " + l.filter(x => x !== n).map(x => who(list[x], x)).join(", ")));
  });
  if (String(text).trim()) check(lex(text), byId(list)).forEach(d => {
    if (d.level === "err") out.push({ i: -1, k: "", lvl: "bad", s: d.s, e: d.e, w: "", m: "Сценарий, строка " + lineOf(text, d.s) + ": " + d.m + ". Ниже этого места плата сценарий не выполнит" });
  });
  return out;
}

/* ---------- разметка ---------- */
function build() {
  el.textContent = "";
  const file = h("input#cfgFile", { type: "file", accept: ".json,.txt,application/json", hidden: true, onchange: importPick });
  ed = editor(() => byId(cfg), v => { scn = v; upd(); });
  el.append(
    h("div.head", null, h("h1", { text: "Конфигуратор" }), h("p", { text: "Элементы платы и сценарий" }), h("span.sp"),
      h("button.btn", { type: "button", title: "Загрузить элементы и сценарий из файла", onclick: () => { file.value = ""; file.click(); } }, ico("ul"), h("span", { text: "Импорт" })),
      h("button.btn", { type: "button", title: "Скачать элементы и сценарий в файл", onclick: exportFile }, ico("dl"), h("span", { text: "Экспорт" })), file),
    h("p.warn#cfgSafe", { hidden: true }),
    h("div.tabs", { role: "tablist" },
      h("button.tab#tabEl", { type: "button", role: "tab", "aria-controls": "paneEl", onclick: () => setTab("el") }, ico("list"), "Элементы", h("span.cnt#elN")),
      h("button.tab#tabSc", { type: "button", role: "tab", "aria-controls": "paneSc", onclick: () => setTab("sc") }, ico("code"), "Сценарий", h("span.cnt#scN"))),
    h("section.card#paneEl", { role: "tabpanel" },
      h("div.tool", null,
        h("div.addw", { onkeydown: catKey },
          h("button.btn.pri#addBtn", { type: "button", onclick: catalog, "aria-haspopup": "true", "aria-expanded": "false" }, ico("plus"), "Добавить элемент", ico("chev")),
          h("div.addp#addPop", { hidden: true },
            h("input.in#addFind", { type: "search", placeholder: "Найти: датчик, реле, график…", "aria-label": "Найти в списке модулей", oninput: catDraw }),
            h("div.addl#addList"))),
        h("div.srch", null, ico("find"), h("input.in#cfgFind", { type: "search", placeholder: "Найти: ID, название, вкладка, тип", "aria-label": "Найти элемент",
          oninput: e => { filt = e.target.value.trim().toLowerCase(); applyFilter(); } })),
        h("span.sp"),
        h("button.btn#cfgUndo", { type: "button", disabled: true, onclick: undo, title: "Отменить последнее действие со списком" }, ico("undo"), h("span", { text: "Шаг назад" }))),
      h("div.ch", { "aria-hidden": "true" }, h("span"),
        ...["Тип", "ID", "Виджет", "Вкладка", "Название"].map((t, n) => h("button.sh", { type: "button", tabindex: "-1", text: t, title: "Сортировать. Ещё раз - в обратном порядке", onclick: () => sort(CORE[n]) })),
        h("span")),
      h("div#cfgList"),
      h("p.hint.foot", { text: "Порядок строк - порядок, в котором плата создаёт элементы. Перетащите строку за значок слева или нажмите на заголовок столбца, чтобы отсортировать." }),
      h("datalist#cfgPages")),
    h("section.card#paneSc", { role: "tabpanel", hidden: true },
      h("div.tool", null,
        h("button.btn", { type: "button", onclick: () => ed.fmt(), title: "Расставить отступы и пробелы. Отменить: Ctrl+Z" }, ico("fmt"), "Форматировать"),
        ed.stat, h("span.sp"), h("span.hint.kbd", { text: "Ctrl+Пробел - подсказка" })),
      h("p.warn#scBoard", { hidden: true }),
      h("div.scw", null,
        h("div.scm", null, ed.box, ed.info),
        h("aside.scs", null,
          h("h3", { text: "Ошибки и замечания" }), ed.list, ed.unk,
          h("h3", null, "Элементы ", h("small", { text: "нажмите, чтобы вставить" })), h("div.sel#scEls")))),
    h("div.bar#bar", null, h("span.st#st", { text: "Загрузка…" }), h("button.btn.lnk.bad-n#prob", { type: "button", hidden: true, onclick: toBad }),
      h("span.sp"), h("button.btn.lnk#revert", { type: "button", hidden: true, onclick: revert }, ico("x"), h("span", { text: "Отменить всё" })),
      h("button.btn.pri#save", { type: "button", disabled: true, onclick: save, text: "Сохранить" })));

  const L = $("#cfgList");
  L.addEventListener("input", onEdit);
  L.addEventListener("focusin", e => { if (e.target.dataset.k != null) editSnap = false; });
  L.addEventListener("click", onClick);
  L.addEventListener("keydown", onKey);
  L.addEventListener("pointerdown", dragStart);
  L.addEventListener("pointermove", dragMove);
  L.addEventListener("pointerup", e => { if (drag && e.pointerId === drag.id) dragStop(true); });
  L.addEventListener("pointercancel", e => { if (drag && e.pointerId === drag.id) dragStop(false); });
  try { tab = sessionStorage.getItem("cfgTab") == "sc" ? "sc" : "el"; } catch (e) {}
  setTab(tab);
}

function setTab(t) {
  tab = t;
  try { sessionStorage.setItem("cfgTab", t); } catch (e) {}
  $("#tabEl").setAttribute("aria-selected", t == "el");
  $("#tabSc").setAttribute("aria-selected", t == "sc");
  $("#paneEl").hidden = t != "el";
  $("#paneSc").hidden = t != "sc";
  if (t == "sc") { elsList(); ed.draw(); }
}

function render() {
  const L = $("#cfgList");
  L.textContent = "";
  if (!base) {
    L.append(h("div.empty", null, h("p", { text: IOT.isOpen() ? "Загружаю элементы…" : "Нет связи с платой" }),
      IOT.isOpen() && $("#st") && /^Не загружено/.test($("#st").textContent) ? h("button.btn", { type: "button", onclick: load, text: "Загрузить снова" }) : null));
    return;
  }
  if (!cfg.length) L.append(h("p.empty", { text: "Элементов пока нет. Нажмите «Добавить элемент»." }));
  cfg.forEach((it, i) => L.append(row(it, i)));
  const pg = $("#cfgPages");
  pg.textContent = "";
  [...new Set(cfg.map(i => String(i.page || "")).filter(Boolean))].sort(cmp).forEach(p => pg.append(h("option", { value: p })));
  applyFilter();
  $("#elN").textContent = cfg.length;
  if (tab == "sc") elsList();
}
function inp(k, it, o) {
  return h("input.in", Object.assign({ value: it[k] == null ? "" : String(it[k]), "data-k": k, autocomplete: "off", spellcheck: "false" }, o || {}));
}
function wsel(it) {
  const s = h("select.in", { "data-k": "widget", "aria-label": "Виджет" }), v = String(it.widget == null ? "" : it.widget);
  if (!wids.some(w => w.name === v)) s.append(h("option", { value: v, text: v ? v + " (нет в списке)" : "-" }));
  wids.forEach(w => s.append(h("option", { value: w.name, text: w.name == "nil" && !w.label ? "без виджета" : w.label || w.name })));
  s.value = v;
  return s;
}
function row(it, i) {
  const k = kindOf(it.subtype), inf = DATA().INFO[it.subtype], o = exp.has(it);
  const r = h("div.ci", { "data-i": i },
    h("button.ib.grip", { type: "button", "aria-label": "Переместить " + (it.id || ""), title: "Перетащите, чтобы изменить порядок. С клавиатуры: стрелки вверх и вниз" }, ico("grip")),
    h("div.ty", { title: (inf && inf.d) || it.subtype || "" }, h("b", { text: k || it.subtype || "?" }), k ? h("small", { text: it.subtype }) : null),
    inp("id", it, { "aria-label": "ID", placeholder: "ID", maxlength: 40 }),
    wsel(it),
    inp("page", it, { "aria-label": "Вкладка", placeholder: "вкладка", list: "cfgPages" }),
    inp("descr", it, { "aria-label": "Название", placeholder: "название" }),
    h("div.act", null,
      h("button.ib.exb", { type: "button", "aria-expanded": String(o), "aria-label": "Параметры", title: "Все параметры элемента" }, ico("chev")),
      h("button.ib.dupl", { type: "button", "aria-label": "Копия", title: "Сделать копию" }, ico("dup")),
      h("button.ib.del", { type: "button", "aria-label": "Удалить", title: "Удалить элемент" }, ico("del"))),
    h("div.rm"));
  if (o) r.append(panel(it));
  return r;
}
function panel(it) {
  const sub = it.subtype, tpl = tplOf(sub) || {}, props = DATA().PROPS[sub] || {}, inf = DATA().INFO[sub], keys = [];
  const push = k => { if (!HIDE.has(k) && !keys.includes(k)) keys.push(k); };
  Object.keys(it).forEach(push); Object.keys(tpl).forEach(push); Object.keys(props).forEach(push); push("order");
  const g = h("div.fl");
  keys.forEach(k => g.append(field(it, k, tpl)));
  const nk = h("input.in.nk", { placeholder: "новое поле, например w_max", "aria-label": "Имя нового поля", autocomplete: "off", spellcheck: "false" });
  const nv = h("input.in.nv", { placeholder: "значение", "aria-label": "Значение нового поля", autocomplete: "off" });
  return h("div.pp", null, inf && inf.d ? h("p.hint", { text: inf.d }) : null, g,
    h("div.addk", null, nk, nv, h("button.btn", { type: "button", "data-addk": "" }, ico("plus"), "Добавить поле")));
}
function field(it, k, tpl) {
  const has = k in it, v = has ? it[k] : tpl[k], vals = valuesOf(it.subtype, k), nm = propOf(it.subtype, k).name || (k == "order" ? "Порядок на панели" : "");
  const id = "cf" + (++uid), hint = hintOf(it.subtype, k);
  let c;
  if (/^btn-/.test(k)) {  // кнопка модуля: команда /order| элементу на плате
    return h("div.f.fk", null, h("span.lb", { text: k.slice(4) }),
      h("div.ig", null, String(v) !== "nil" ? h("input.in", { id, "data-k": k, value: has ? String(v) : "", "aria-label": k.slice(4), autocomplete: "off" }) : null,
        h("button.btn", { type: "button", "data-order": k, text: "Выполнить" })));
  }
  if (vals) {
    const s = has ? String(v) : "";
    c = h("select.in", { id, "data-k": k, "data-v": has ? null : "" });
    if (has && !vals.some(x => x[0] === s)) c.append(h("option", { value: s, text: s === "" ? "(пусто)" : s }));
    vals.forEach(x => c.append(h("option", { value: x[0], text: x[1] == x[0] ? x[0] : x[0] + " - " + x[1] })));
    c.value = has ? s : vals[0][0];  // пустое для прошивки - то же, что первое в списке
  } else {
    c = h("input.in", { id, "data-k": k, "data-v": has ? null : "", value: has ? String(v == null ? "" : v) : "", placeholder: has || v == null ? "" : String(v),
      autocomplete: "off", spellcheck: "false" });
  }
  const rm = has && !(k in tpl) && !propOf(it.subtype, k).name && k != "order" && k != "global" ?
    h("button.ib.rmk", { type: "button", "data-rk": k, "aria-label": "Убрать поле " + k, title: "Убрать поле" }, ico("x")) : null;
  return h("div.f.fk", { "data-fk": k }, h("div.lr", null, h("label", { for: id, title: nm ? nm + " (" + k + ")" : k }, nm ? [nm, h("small", { text: " " + k })] : k), rm), c,
    hint ? h("p.hint.hn", { text: hint, title: hint }) : null);
}
const rowEl = i => $('#cfgList .ci[data-i="' + i + '"]');
function rerow(i) { const r = rowEl(i); if (r) r.replaceWith(row(cfg[i], i)); }
function focusRow(i, k) {
  const r = rowEl(i);
  if (!r) return;
  r.scrollIntoView({ block: "center" });
  const e = k ? r.querySelector('[data-k="' + k + '"]') : r.querySelector(".grip");
  if (e) { e.focus(); if (e.select && k) e.select(); }
}
function flash(i) { const r = rowEl(i); if (r) { r.classList.add("on"); setTimeout(() => r.classList.remove("on"), 800); } }

function applyFilter() {
  const L = $("#cfgList");
  if (!L) return;
  let n = 0;
  $$(".ci", L).forEach(r => {
    const it = cfg[+r.dataset.i], t = [it.id, it.descr, it.page, it.subtype, kindOf(it.subtype)].join(" ").toLowerCase();
    r.hidden = !!filt && !t.includes(filt);
    if (!r.hidden) n++;
  });
  L.classList.toggle("flt", !!filt);
  let nf = $("#cfgNf");
  if (filt && !n) { if (!nf) L.append(h("p.empty#cfgNf", { text: "Ничего не найдено" })); } else if (nf) nf.remove();
}

/* ---------- правка ---------- */
function snap() {
  hist.push({ c: JSON.stringify(cfg), x: cfg.map((it, i) => exp.has(it) ? i : -1).filter(i => i >= 0) });
  if (hist.length > 60) hist.shift();
  undoBtn();
}
function undoBtn() { const b = $("#cfgUndo"); if (b) { b.disabled = !hist.length || busy; b.title = hist.length ? "Отменить последнее действие со списком (" + hist.length + ")" : "Нечего отменять"; } }
function undo() {
  const s = hist.pop();
  if (!s) return;
  cfg = JSON.parse(s.c);
  exp = new Set(s.x.map(i => cfg[i]).filter(Boolean));
  editSnap = false;
  render(); upd(); undoBtn();
}
function onEdit(e) {
  const t = e.target, k = t.dataset.k, r = t.closest(".ci");
  if (k == null || !r) return;
  const it = cfg[+r.dataset.i];
  if (!editSnap) { snap(); editSnap = true; }
  const v = t.value;
  if (t.dataset.v != null && v === "") delete it[k];  // поля не было: пустое не записываем
  else {
    const old = k in it ? it[k] : (tplOf(it.subtype) || {})[k];
    it[k] = typeof old == "number" && /^-?\d+(\.\d+)?$/.test(v.trim()) ? Number(v) : v;
  }
  if (k == "id") r.querySelector(".grip").setAttribute("aria-label", "Переместить " + v);
  upd();
}
function onClick(e) {
  const b = e.target.closest("button");
  const r = b && b.closest(".ci");
  if (!r) return;
  const i = +r.dataset.i, it = cfg[i];
  if (b.classList.contains("exb")) {
    exp.has(it) ? exp.delete(it) : exp.add(it);
    rerow(i); marks();
    rowEl(i).querySelector(".exb").focus();
  } else if (b.classList.contains("dupl")) {
    snap();
    const c = clone(it);
    c.id = freeId(it.id);
    cfg.splice(i + 1, 0, c);
    exp.add(c);
    render(); upd();
    focusRow(i + 1, "id");
    note("Сделана копия: " + c.id, "ok", 3000);
  } else if (b.classList.contains("del")) {
    snap();
    cfg.splice(i, 1);
    render(); upd();
    note("Удалён элемент " + who(it, i), "", 7000, ["Вернуть", undo]);
  } else if (b.dataset.rk != null) {
    snap();
    delete it[b.dataset.rk];
    rerow(i); upd();
  } else if (b.dataset.addk != null) {
    const nk = r.querySelector(".nk"), nv = r.querySelector(".nv"), k = nk.value.trim();
    if (!/^[A-Za-z_][\w-]*$/.test(k)) { note("Имя поля: латинские буквы, цифры, _ и -", "er", 4000); nk.focus(); return; }
    if (k in it || HIDE.has(k)) { note("Поле " + k + " уже есть", "er", 4000); nk.focus(); return; }
    snap();
    it[k] = nv.value;
    rerow(i); upd();
    const f = rowEl(i).querySelector('[data-k="' + k + '"]');
    if (f) f.focus();
  } else if (b.dataset.order != null) {
    const k = b.dataset.order;
    if (!it.id) return;
    req("/order|" + JSON.stringify({ id: String(it.id), key: k.slice(4), value: String(it[k] == null ? "" : it[k]) }))
      .then(() => note("Команда отправлена элементу " + it.id + ". Работает, только если элемент уже сохранён на плате", "", 4000), x => note(x.message, "er", 5000));
  }
}
function onKey(e) {
  const g = e.target.closest(".grip");
  if (!g || (e.key != "ArrowUp" && e.key != "ArrowDown")) return;
  e.preventDefault();
  if (filt) return;
  const i = +g.closest(".ci").dataset.i, to = move(i, e.key == "ArrowUp" ? i - 1 : i + 2);
  if (to >= 0) focusRow(to);
}
function move(from, to) {  // to - место вставки до удаления строки
  if (to < 0 || to > cfg.length || to === from || to === from + 1) return -1;
  snap();
  const it = cfg.splice(from, 1)[0];
  if (to > from) to--;
  cfg.splice(to, 0, it);
  render(); upd(); flash(to);
  return to;
}
function sort(f) {
  if (!base || busy) return;
  const lab = it => f == "widget" ? wlabel(it.widget) : f == "subtype" ? kindOf(it.subtype) || it.subtype : it[f];
  const by = sg => cfg.slice().sort((a, b) => isDrv(b) - isDrv(a) || sg * cmp(lab(a), lab(b)) || (Number(a.order) || 0) - (Number(b.order) || 0) || cmp(a.descr, b.descr) || cmp(a.id, b.id));
  let n = by(1);
  if (n.every((x, i) => x === cfg[i])) n = by(-1);  // уже по возрастанию: наоборот
  if (n.every((x, i) => x === cfg[i])) return;
  snap();
  cfg = n;
  render(); upd();
}

/* ---------- перетаскивание (из web_dash/config.js) ---------- */
function dragStart(e) {
  const g = e.target.closest(".grip");
  if (!g || e.button || drag || filt || busy) return;
  const r = g.closest(".ci");
  drag = { id: e.pointerId, from: +r.dataset.i, to: +r.dataset.i, row: r, y: e.clientY, y0: e.clientY };
  try { g.setPointerCapture(e.pointerId); } catch (x) {}
  addEventListener("keydown", dragEsc, true);
}
function dragMove(e) {
  if (!drag || e.pointerId !== drag.id) return;
  drag.y = e.clientY;
  if (!drag.line) {
    if (Math.abs(drag.y - drag.y0) < 5) return;
    drag.line = h("div.dline");
    document.body.append(drag.line);
    drag.row.classList.add("on");
    document.documentElement.classList.add("dragging");
    dragStep();
  } else dragAim();
}
function dragAim() {
  const rs = $$("#cfgList .ci"), L = $("#cfgList").getBoundingClientRect(), y = drag.y;
  let to = rs.length;
  const last = rs.length ? rs[rs.length - 1].getBoundingClientRect().bottom : L.top;
  for (let i = 0; i < rs.length; i++) {
    const top = rs[i].getBoundingClientRect().top, end = rs[i + 1] ? rs[i + 1].getBoundingClientRect().top : last;
    if (y < (top + end) / 2) { to = i; break; }
  }
  drag.to = to;
  Object.assign(drag.line.style, { left: L.left + "px", width: L.width + "px", top: (to < rs.length ? rs[to].getBoundingClientRect().top : last) - 2 + "px" });
}
function dragStep() {
  if (!drag || !drag.line) return;
  if (!document.contains(drag.row)) { dragStop(false); return; }
  const d = drag.y < 110 ? -12 : drag.y > innerHeight - 80 ? 12 : 0;  // сверху полоса 52 px и шапка
  if (d) scrollBy(0, d);
  dragAim();
  drag.raf = requestAnimationFrame(dragStep);
}
function dragStop(ok) {
  const d = drag;
  if (!d) return;
  drag = null;
  removeEventListener("keydown", dragEsc, true);
  document.documentElement.classList.remove("dragging");
  if (!d.line) return;
  cancelAnimationFrame(d.raf);
  d.line.remove();
  d.row.classList.remove("on");
  if (ok) move(d.from, d.to);
}
function dragEsc(e) { if (e.key === "Escape") { e.preventDefault(); dragStop(false); } }

/* ---------- добавление из items.json ---------- */
/* Выбор нового элемента: выпадающий список под кнопкой, модули по группам. Группа раскрывается щелчком,
   при поиске раскрыты все группы с совпадениями */
let catOpen = new Set();
function catalog() {
  const p = $("#addPop");
  if (!p) return;
  if (!p.hidden) return catClose();
  if (!base || busy) return;
  p.hidden = false;
  $("#addBtn").setAttribute("aria-expanded", "true");
  const q = $("#addFind");
  q.value = "";
  catDraw();
  // список не уходит за нижний край окна и под полосу сохранения
  $("#addList").style.maxHeight = Math.max(180, Math.min(520, innerHeight - p.getBoundingClientRect().top - 130)) + "px";
  q.focus();
  setTimeout(() => document.addEventListener("pointerdown", catOut), 0);
}
function catClose(back) {
  const p = $("#addPop");
  document.removeEventListener("pointerdown", catOut);
  if (!p || p.hidden) return;
  p.hidden = true;
  $("#addBtn").setAttribute("aria-expanded", "false");
  if (back) $("#addBtn").focus();
}
function catOut(e) { if (!e.target.closest(".addw")) catClose(); }
function catGroups() {
  const g = [];
  let cur = null;
  items.forEach(x => {
    if (x.header) { cur = { k: x.header, t: CAT[x.header] || x.header, list: [] }; g.push(cur); return; }
    if (!x.subtype) return;
    if (!cur) { cur = { k: "", t: "Прочие", list: [] }; g.push(cur); }
    cur.list.push(x);
  });
  return g.filter(x => x.list.length);
}
function catDraw() {
  const box = $("#addList"), s = $("#addFind").value.trim().toLowerCase();
  box.textContent = "";
  let n = 0;
  catGroups().forEach(g => {
    const list = g.list.filter(x => !s || (cleanName(x.name || x.subtype) + " " + x.subtype + " " + ((DATA().INFO[x.subtype] || {}).d || "")).toLowerCase().includes(s));
    if (!list.length) return;
    const open = !!s || catOpen.has(g.k);
    const hd = h("button.cgh", { type: "button", "aria-expanded": String(open), onclick: () => {
      catOpen.has(g.k) ? catOpen.delete(g.k) : catOpen.add(g.k);
      catDraw();
      const b = $$(".cgh", box).find(x => x.dataset.k == g.k);
      if (b) b.focus();
    } }, ico("chev"), h("span", { text: g.t }), h("small", { text: String(list.length) }));
    hd.dataset.k = g.k;
    box.append(hd);
    if (!open) return;
    const gl = h("div.cgl", { role: "group" });
    list.forEach(x => gl.append(h("button.opt", { type: "button", title: (DATA().INFO[x.subtype] || {}).d || "", onclick: () => { catClose(true); addItem(x); } },
      h("span", { text: cleanName(x.name || x.subtype) }), h("small", { text: x.subtype }))));
    box.append(gl);
    n += list.length;
  });
  if (!box.firstChild) box.append(h("p.empty", { text: items.length ? "Ничего не найдено" : "Плата не прислала список модулей (items.json)" }));
}
function catKey(e) {
  const p = $("#addPop");
  if (e.key == "Escape") { e.preventDefault(); catClose(true); return; }
  if (e.key == "Enter" && e.target.id == "addFind") {
    e.preventDefault();
    const b = $(".opt", p);
    if (b && $("#addFind").value.trim()) b.click();
    return;
  }
  if (e.key != "ArrowDown" && e.key != "ArrowUp") return;
  e.preventDefault();
  const all = [$("#addFind")].concat($$(".cgh,.opt", p)), i = all.indexOf(document.activeElement);
  const k = e.key == "ArrowDown" ? Math.min(all.length - 1, i + 1) : Math.max(0, i - 1);
  all[k].focus();
}
function addItem(x) {
  snap();
  const c = clone(x);
  delete c.num; delete c.name; delete c.options;
  c.id = freeId(c.id || String(c.subtype).toLowerCase());
  cfg.push(c);
  exp.add(c);
  if (filt) { filt = ""; $("#cfgFind").value = ""; }
  render(); upd();
  focusRow(cfg.length - 1, "id");
  note("Добавлен элемент " + c.id + ". Не забудьте сохранить", "ok", 3000);
}

/* ---------- проверка на странице ---------- */
function marks() {
  if (!base) return;
  prob = problems(cfg, scn);
  $$("#cfgList .in.bad").forEach(i => { i.classList.remove("bad"); i.removeAttribute("aria-invalid"); });
  $$("#cfgList .rm").forEach(m => { m.textContent = ""; });
  prob.forEach(p => {
    if (p.i < 0) return;
    const r = rowEl(p.i);
    if (!r) return;
    const m = r.querySelector(".rm");
    if (![...m.children].some(x => x.textContent == p.m)) m.append(h("p.msg" + (p.lvl == "warn" ? ".wa" : ""), { text: p.m }));
    const f = p.k && r.querySelector('[data-k="' + p.k + '"]');
    if (f && p.lvl == "bad") { f.classList.add("bad"); f.setAttribute("aria-invalid", "true"); }
  });
  const bad = prob.filter(p => p.lvl == "bad").length, w = prob.length - bad, eb = prob.some(p => p.lvl == "bad" && p.i >= 0);
  const b = $("#prob");
  b.hidden = !prob.length;
  b.className = "btn lnk " + (bad ? "bad-n" : "wa-n");
  b.textContent = "⚠ " + [bad ? bad + " " + word(bad, "ошибка", "ошибки", "ошибок") : "", w ? w + " " + word(w, "замечание", "замечания", "замечаний") : ""].filter(Boolean).join(", ");
  $("#elN").classList.toggle("bad", eb);
  const sd = String(scn).trim() ? check(lex(scn), byId(cfg)).filter(d => d.level != "info") : [];
  scnN = sd.length;
  const sn = $("#scN");
  sn.textContent = scnN || "";
  sn.classList.toggle("bad", sd.some(d => d.level == "err"));
  if (tab == "sc") ed.draw();
}
function toBad() {
  const p = prob.find(x => x.lvl == "bad") || prob[0];
  if (!p) return;
  if (p.i < 0) { setTab("sc"); ed.go(p.s, p.e); return; }
  setTab("el");
  if (filt) { filt = ""; $("#cfgFind").value = ""; applyFilter(); }
  const it = cfg[p.i];
  if (p.k && !CORE.includes(p.k) && !exp.has(it)) { exp.add(it); rerow(p.i); marks(); }
  const r = rowEl(p.i);
  if (!r) return;
  r.scrollIntoView({ block: "center" });
  const f = r.querySelector('[data-k="' + p.k + '"]') || r.querySelector('[data-k="id"]');
  if (f) f.focus();
}
function elsList() {
  const s = $("#scEls");
  if (!s) return;
  s.textContent = "";
  const ids = cfg.filter(i => i.id);
  if (!ids.length) s.append(h("p.hint", { text: "Элементов нет." }));
  ids.forEach(i => s.append(h("button", { type: "button", title: [i.descr, i.page, i.subtype].filter(Boolean).join(", "), onclick: () => ed.insert(String(i.id)) },
    h("b", { text: i.id }), h("small", { text: i.descr || i.subtype || "" }))));
}
function boardState() {
  const e = S.err, sf = $("#cfgSafe"), sb = $("#scBoard");
  if (!sf) return;
  sf.hidden = e.safe != 1;
  sf.textContent = "Плата в безопасном режиме: элементы и сценарий сейчас не работают. Сохранение запустит их заново.";
  sb.hidden = !e.scn;
  sb.textContent = "Плата сообщает об ошибке в сохранённом сценарии: " + (e.scn || "");
}

/* ---------- состояние ---------- */
function dirty() { return !!base && (JSON.stringify(clean(cfg)) !== base.cfg || scn !== base.scn); }
function upd() {
  if (!$("#bar")) return;
  if (!base) return;
  const d = dirty();
  $("#bar").classList.toggle("dirty", d || busy);
  $("#st").textContent = busy ? "Сохраняю…" : d ? "Есть несохранённые изменения" : "Сохранено на плате";
  $("#save").disabled = !d || busy;
  $("#revert").hidden = !d || busy;
  undoBtn();
  clearTimeout(chkT);
  chkT = setTimeout(marks, 150);
}
async function revert() {
  if (!(await ask("Вернуть всё как на плате? Изменения на странице пропадут.", { ok: "Вернуть", danger: true }))) return;
  snap();
  cfg = JSON.parse(base.cfg == "broken" ? "[]" : base.cfg);
  exp = new Set();
  scn = base.scn;
  ed.set(scn);
  render(); upd();
}

/* ---------- загрузка ---------- */
async function load() {
  if (busy) return;
  const st = $("#st");
  if (st) st.textContent = "Загрузка…";
  try {
    const r = await req("/config|", { t: 30000 });  // itemsj, widget, config, scenar, errors, settin
    const it = r.json("itemsj"), wd = r.json("widget"), raw = r.get("config"), sc = r.get("scenar");
    if (raw == null && sc == null && !it) throw new Error("плата не прислала данные");
    let c = raw == null || !raw.trim() ? [] : pj(raw.replace(/^﻿/, "")), broken = false;
    if (!Array.isArray(c)) { c = []; broken = true; }
    items = Array.isArray(it) ? it : [];
    wids = Array.isArray(wd) ? wd : [];
    cfg = clean(c.filter(x => x && typeof x == "object" && !Array.isArray(x)));
    const s = String(sc || "").replace(/\r\n?/g, "\n");
    base = { cfg: broken ? "broken" : JSON.stringify(cfg), scn: s.trim() ? s : "" };
    scn = base.scn; hist = []; exp = new Set(); editSnap = false;
    if (!el || !$("#cfgList")) return;
    ed.set(scn);
    render(); upd(); boardState();
    if (broken) note("config.json на плате повреждён, список начат пустым. Сохранение запишет новый.", "er");
    if (!wids.length) note("Плата не прислала список виджетов (widgets.json)", "er", 6000);
  } catch (e) {
    if (!el || !$("#st")) return;
    $("#st").textContent = "Не загружено: " + e.message;
    render();
  }
}

/* ---------- сохранение ---------- */
/* ждём, когда ядро снова подключится (оно переподключается само) */
function reopen() {
  return new Promise((res, rej) => {
    if (IOT.isOpen()) return res();
    const t = setTimeout(() => { off(); rej(new Error("Связь с платой прервалась")); }, 20000);
    const off = IOT.on("open", () => { clearTimeout(t); off(); setTimeout(res, 300); });
  });
}
async function put(what, text) {
  const [cmd, path, title] = PUT[what];
  note("Сохраняю: " + title + "…");
  if (bytes(cmd + text) <= LIM) {
    try {
      const r = await req(cmd + text, { t: 60000 }), a = r.json("issave");
      if (!a || a.what != what) throw Object.assign(new Error("плата не подтвердила запись (" + title + ")"), { fin: 1 });
      if (!a.ok) throw Object.assign(new Error("плата не смогла записать " + title + ", возможно, не хватает места"), { fin: 1 });
      return;
    } catch (e) {
      /* крупное сообщение плата могла не принять из-за памяти и закрыть связь: тогда запишем файлом */
      if (e.fin || bytes(text) < 1500 || !/прервалась|Нет связи/.test(e.message)) throw e;
      await reopen();
    }
  }
  await upload(path, text || " ");
  if (what == "scenario") {  // загруженное само не применяется
    note("Применяю…");
    await req("/apply|", { t: 60000 });
  }
}
function lock(on) { $$(".card, .tabs, .head .btn", el).forEach(c => { c.inert = on; }); }
async function save() {
  if (busy || !base) return;
  clearTimeout(chkT);
  marks();
  const was = problems(base.cfg == "broken" ? [] : JSON.parse(base.cfg), base.scn).map(p => p.w + p.m);
  const fresh = prob.filter(p => !was.includes(p.w + p.m)), bad = fresh.filter(p => p.lvl == "bad"), warn = fresh.filter(p => p.lvl == "warn");
  if (fresh.length) {
    const li = a => h("ul.pl", null, a.slice(0, 8).map(p => h("li", { text: (p.w ? p.w + ": " : "") + p.m })), a.length > 8 ? h("li", { text: "и ещё " + (a.length - 8) }) : null);
    const body = [];
    if (bad.length) body.push(h("p.lb", { text: "Ошибки" }), li(bad));
    if (warn.length) body.push(h("p.lb", { text: "Обратите внимание" }), li(warn));
    if (!(await ask(body, { title: "Проверьте перед сохранением", ok: "Сохранить всё равно", cancel: "Исправить", danger: bad.length > 0 }))) { toBad(); return; }
  }
  if (!S.set || !S.set.id) { note("Настройки платы не получены, адреса виджетов не собрать. Обновите страницу.", "er"); return; }
  const c = clean(cfg), ct = JSON.stringify(c), st = scn, xi = cfg.map((it, i) => exp.has(it) ? i : -1).filter(i => i >= 0);
  const lay = JSON.stringify(IOT.buildLayout(c, wids, S.set));
  busy = true; lock(true); upd();
  try {
    await put("layout", lay);
    await put("config", ct);     // сначала элементы: сценарий применяет то, что уже на плате
    await put("scenario", st);
    base = { cfg: ct, scn: st };
    if (JSON.stringify(clean(cfg)) === ct) { cfg = JSON.parse(ct); exp = new Set(xi.map(i => cfg[i]).filter(Boolean)); }
    busy = false; lock(false);
    render(); upd(); boardState();
    if (S.err.scn) note("Сохранено, но плата нашла ошибку в сценарии: " + S.err.scn, "er");
    else note("Сохранено и применено", "ok", 4000);
  } catch (e) {
    busy = false; lock(false); upd();
    note("Не сохранено: " + e.message + ". Изменения остались на странице.", "er");
  }
}

/* ---------- импорт и экспорт ---------- */
/* Понимает файл экспорта, копию платы (кнопка на «Подключении»), файл старой кнопки «Экспорт конфигурации» и голый config.json */
function parse(text) {
  text = String(text).replace(/^﻿/, "");
  const i = text.indexOf("scenario=>");
  let b, r = {};
  try { b = JSON.parse(i >= 0 ? text.slice(0, i) : text); } catch (e) { throw new Error("Файл повреждён или это не файл конфигурации"); }
  if (i >= 0 && b.mark === "iotm") {
    const j = text.slice(0, i), un = x => x.replace(/&lt;/g, "<").replace(/&gt;/g, ">").replace(/&amp;/g, "&");  // старый экспорт портил знаки & < >
    let sc = text.slice(i + 10).replace(/^\s*\n/, "");
    if (/&(amp|lt|gt);/.test(j) && !/[<>]|&(?!(amp|lt|gt);)/.test(j)) b = JSON.parse(un(j));
    if (/&(amp|lt|gt);/.test(sc) && !/[<>]|&(?!(amp|lt|gt);)/.test(sc)) sc = un(sc);
    r.config = b.config; r.scenario = sc;
  } else if (b && b.mark === "iotm-backup") r = b;
  else if (Array.isArray(b) && b.length && b.every(x => x && x.subtype)) r.config = b;
  else if (b && typeof b == "object" && "mqttServer" in b) throw new Error("Это настройки платы, их восстанавливают на странице «Подключение»");
  else throw new Error("Это не файл конфигурации");
  if (!r.config) throw new Error("В файле нет списка элементов");
  if (!Array.isArray(r.config) || !r.config.every(x => x && typeof x == "object" && x.subtype)) throw new Error("Список элементов в файле повреждён");
  if (r.scenario != null && typeof r.scenario != "string") delete r.scenario;
  return r;
}
function importPick() {
  const f = $("#cfgFile").files[0];
  if (!f || !base) return;
  const rd = new FileReader();
  rd.onload = () => { let b; try { b = parse(rd.result); } catch (e) { note(e.message, "er"); return; } importAsk(b, f.name); };
  rd.readAsText(f);
}
async function importAsk(b, fname) {
  const have = new Set(items.map(x => x.subtype)), miss = items.length ? [...new Set(b.config.map(x => x.subtype).filter(s => !have.has(s)))] : [];
  const body = [(b.name ? "Плата «" + b.name + "»" : "Файл " + fname) + [b.board, b.date].filter(Boolean).map(x => ", " + x).join(""),
    "Элементов: " + b.config.length + (b.scenario != null ? ", есть сценарий." : ". Сценария в файле нет, останется нынешний."),
    "Список на странице заменится. На плату попадёт после «Сохранить»."];
  if (b.board && S.err.bn && b.board != S.err.bn) body.push(h("p.warn", { text: "Файл сделан на плате " + b.board + ", а это " + S.err.bn + ". Пины могут не подойти." }));
  if (miss.length) body.push(h("p.warn", { text: "В этой прошивке нет модулей: " + miss.join(", ") + ". Такие элементы плата не создаст." }));
  if (!(await ask(body, { title: "Импорт", ok: "Заменить" }))) return;
  snap();
  cfg = clean(b.config);
  exp = new Set();
  if (b.scenario != null) { scn = String(b.scenario).replace(/\r\n?/g, "\n"); if (!scn.trim()) scn = ""; ed.set(scn); }
  if (filt) { filt = ""; $("#cfgFind").value = ""; }
  render(); upd();
  note("Загружено из файла. Проверьте и нажмите «Сохранить».", "ok", 5000);
}
function exportFile() {
  if (!base) return;
  const d = new Date(), two = n => (n < 10 ? "0" : "") + n;
  const date = d.getFullYear() + "-" + two(d.getMonth() + 1) + "-" + two(d.getDate()) + " " + two(d.getHours()) + ":" + two(d.getMinutes());
  const b = { mark: "iotm-backup", ver: 1, name: S.set.name || "", date, board: S.err.bn || "", fw: S.err.bver || "", config: clean(cfg), scenario: scn };
  const name = ("iotm-config-" + (b.name || "плата") + "-" + date.slice(0, 10)).replace(/[\\\/:*?"<>|\s]+/g, "_") + ".json";
  const a = h("a", { download: name, href: URL.createObjectURL(new Blob([JSON.stringify(b, null, 1)], { type: "application/json" })) });
  document.body.append(a);
  a.click();
  setTimeout(() => { URL.revokeObjectURL(a.href); a.remove(); }, 1000);
  note(dirty() ? "Скачано то, что на странице, вместе с несохранённым: " + name : "Скачано: " + name, "ok", 5000);
}

IOT.page({
  n: 20, id: "config", title: "Конфигуратор", icon: "cfg", group: "Настройка",
  show(m, ctx) {
    el = m; base = null; busy = false; cfg = []; scn = ""; hist = []; exp = new Set(); filt = ""; prob = [];
    icons();
    build();
    render();
    ctx.on("err", boardState);
    ctx.on("close", () => { if (!base) render(); });
    if (IOT.isOpen()) load();
  },
  reload: load,
  dirty,
  leave() { catClose(); if (ed) ed.off(); dragStop(false); clearTimeout(chkT); el = null; }
});
/* для проверок со страницы */
IOT.cfgTest = { lex, check, format, problems, parse, clean, state: () => ({ cfg, scn, base, busy, hist: hist.length }) };
})();
