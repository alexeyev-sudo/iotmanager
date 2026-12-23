# IoTManager firmware <-> web UI protocol (env `esp8266_16mb`)

Source: `c:\iotmanager\plat\IoTManager-ver5dev_biveraxe`, read-only analysis 2026-12-16. All paths relative to it.
Firmware version 500 (`include/Const.h:6`). ESP8266 core 3.0.2 (`platformio.ini:196` espressif8266@4.0.1).

## 0. Active build branches (esp8266_16mb)

| Switch | State | Where |
|---|---|---|
| `STANDARD_WEB_SERVER`, `STANDARD_WEB_SOCKETS` | on (async server off) | `include/Const.h:92-93` |
| `WIFI_BACKGROUND` | on (ESP8266 only) | `include/Const.h:130-132` |
| `WIFI_ASYNC` | off (ESP32 only) | `include/Const.h:125-127` |
| `UDP_ENABLED` | on | `include/Const.h:96` |
| Modules built | Cron, Loging, Math, Runtime, Timer, Variable, VButton, Dht1122, Ds18b20, Pressure, BurstFireSSR, ButtonIn, ButtonOut, Dimmer8266, TelegramLT, Thermostat. **No LogingDaily** | `platformio.ini:868-889` |
| HTTP server | `IoTWebServer HTTP(80)` (ESP8266WebServer subclass) | `src/Global.cpp:19`, `include/Global.h:95-105` |
| WS server | `WebSocketsServer(81)`, local patched lib `lib/WebSockets` | `src/Global.cpp:30` |

---

## 1. WebSocket connection

| Item | Value | Cite |
|---|---|---|
| URL | `ws://<ip>:81/` any path accepted (only non-empty URL, key, version 13 checked). No Origin check, no subprotocol, no handshake auth | `src/Global.cpp:30`; `lib/WebSockets/src/WebSocketsServer.cpp:846-866` |
| Library slots | 5 TCP clients (`WEBSOCKETS_SERVER_CLIENT_MAX`). 6th TCP connection is dropped before handshake | `lib/WebSockets/src/WebSocketsServer.h:30-31`; `WebSocketsServer.cpp:667-687` |
| One page rule (2026-12-16) | open command `/page|`: every other client that sent `/page|` gets TEXT `/away|` and is dropped; requester gets TEXT `/pageok|`. Clients without `/page|` (UpdateDevices, other boards) are not affected | `src/WsServer.cpp` (`wsIsPage`) |
| Page limit | 3 handshaken pages (`WS_PAGES_MAX`). On the 4th: firmware sends TEXT `/full|`, sets `errors.wse1=1`, drops the connection. Counts *ready* clients other than itself, so also UpdateDevices and the extra sockets that the new UI's «Управление» page on another board opens (one per page, open commands only, no `/page|`) | `include/Const.h:108`; `src/WsServer.cpp:125-137` |
| First message | Firmware sends nothing on connect (except `/full|`). Client must ask | `src/WsServer.cpp:119-141` |
| Keepalive | Every 3 s (`ts PiWS`) per client: counter (start 3) decremented and a WS **ping** sent; at 0 the client is dropped. Reset to 3 by: any TEXT message, WS pong, or the TX buffer fully acked after sending. Browser auto-answers ping, so a silent but alive tab survives. Dead client dropped after ~9-12 s | `src/Main.cpp:264-267`; `src/WsServer.cpp:14-38,144,539-541`; `src/WsSender.cpp:84-86,111-115` |
| App ping | TEXT `/pi|` -> TEXT `/po|`; TEXT `/tst|` -> TEXT `/tstr|` (both open, no auth) | `src/WsServer.cpp:197-200,487-489` |
| Max incoming payload | 15 KB (`WEBSOCKETS_MAX_DATA_SIZE`), over -> close code **1009** | `lib/WebSockets/src/WebSockets.h:66`; `WebSockets.cpp:444-448` |
| Free-heap check (patched) | if `ESP.getMaxFreeBlockSize() < len + 1 + 4096` -> close code **1011** (practical limit a few KB on a busy board) | `lib/WebSockets/src/WebSockets.cpp:459-468` |
| Whole message in RAM | payload malloc'ed whole before the handler; handler runs synchronously in `loop()` | `WebSockets.cpp:470-477`; `src/Main.cpp:329` |
| Client -> FW frames | Only unfragmented TEXT frames are processed. BIN and fragmented messages are only logged | `src/WsServer.cpp:143,513-533` |
| FW -> client frames | Short replies = TEXT frames. All data (`header|NNNN|...`) = BINARY messages, possibly split into several WS frames (binary+continuation, browser reassembles into one message) | `src/WsSender.cpp:133,185,260,384,490` |
| Send on broken write | partial frame write -> TCP closed immediately (patched) | `lib/WebSockets/src/WebSockets.cpp:320-324` |
| Auth state | per connection, reset on connect/disconnect | `src/WsServer.cpp:109-121` |

### 1.1 Auth (weblogin/webpass)

- Credentials: `settings.weblogin` / `settings.webpass`; **if a key is missing the default is `admin`/`admin`**; if either is the empty string, auth is off everywhere (`src/StandWebServer.cpp:108-125`).
- Open WS commands (no auth): `/pi|`, `/tst|`, `/|`, `/params|`, `/charts|`, `/control|`, `/devlist|`, `/auth|`. Any other command without auth -> TEXT `/authreq|`, command ignored (`src/WsServer.cpp:167-174`).
- `/auth|<user>:<pass>` (split at first `:`) or `/auth|<token>` (token from HTTP `GET /login`, >=16 chars). Reply TEXT `/authok|` or `/authfail|` (`src/WsServer.cpp:177-195`).
- Token: 32 hex chars, valid 1 h, max 4 stored (oldest evicted), **reusable** within TTL (not one-time) (`src/StandWebServer.cpp:25-26,128-161`).

---

## 2. Binary data message format (FW -> client)

```
bytes 0..5   header, exactly 6 ASCII chars (e.g. "params")
byte  6      '|'
bytes 7..10  4 decimal digits N = offset of payload (= 12 + length of meta JSON)
byte  11     '|'
bytes 12..N-1  meta JSON (only for files sent with json, i.e. "charta"); empty otherwise (N = 0012)
bytes N..end   payload (file content or JSON string), UTF-8
```
- Writer: `snprintf("%s|%04u|", header, prefix)` + meta + data (`src/WsSender.cpp:139-190`); immediate small sends use fixed `"|0012|"` (`src/WsSender.cpp:374-388`). Header must be 6 chars or the send is refused (`src/WsSender.cpp:415-418,511-514`).
- One logical message = one WS message. End of message = WS FIN (browser delivers whole). WS frame payload <= `min(tcp room, 1024)` bytes (`src/WsSender.cpp:160`, `include/Const.h:85`).
- There is no "end of a group of messages" marker except where stated (`/parend|`). Use `/tst|` -> `/tstr|` as a barrier: replies to one client are queued FIFO, so `/tstr|` arrives after all previously queued replies (`src/WsSender.cpp:485-499`). Existing client uses exactly this (`web_dash/connect.js` save(), `IOTM_TXT`).
- Reference client parser: `web_dash/dash.html:184-199` (`h = bytes[0..6]`, `n = parseInt(bytes[7..11])`, meta = `[12..n]`, body = `[n..]`).

Missing file: the job is dropped silently, **no message at all**, except header `scenar` which is always sent (empty payload) (`src/WsSender.cpp:147-151`).

---

## 3. Incoming WS commands (client -> FW)

Header = text up to and including the first `|`, searched in the first 16 bytes; exact string match. Payload = everything after it. All commands are independent `if`s (not else-if), evaluated in source order (`src/WsServer.cpp:143-510`).

Legend: Auth = needs auth when enabled. Reply goes to the **requester only** unless "broadcast".

| Command | Auth | Payload | Action | Reply (in order) | Cite |
|---|---|---|---|---|---|
| `/auth|` | no | `user:pass` or token | authenticate this connection | TEXT `/authok|` / `/authfail|` | `WsServer.cpp:177-195` |
| `/pi|` | no | - | ping | TEXT `/po|` | `:197-200` |
| `/tst|` | no | - | barrier/ping | TEXT `/tstr|` (queued after pending data) | `:487-489` |
| `/|` | no | - | dashboard layout | BIN `layout` = /layout.json | `:202-204` |
| `/params|` | no | - | all current values | 1..n BIN `params` (each a complete JSON object <= 1000 B), then TEXT `/parend|`; then calls `onMqttWsAppConnectEvent()` of local items (no-op in this build) | `:206-217`; `WsSender.cpp:220-264,502-508` |
| `/charts|` | no | - | chart history | per Loging item: 0..n BIN `charta` (requester); if no file in date range: BIN `chartb` empty **broadcast** (see 5) | `:220-233` |
| `/control|` | no | `id/value` split at FIRST `/` (value may contain `/`); id must be non-empty | `generateOrder(id,value)` -> executed in a later loop pass | no direct reply; the item then broadcasts `status` (echo forced by `forgetSentStatus`) | `:478-485`; `EventsAndOrders.cpp:65-100` |
| `/devlist|` | no | - | device list | BIN `devlis` (RAM list if `udps!=0`, else file /devlist.json; missing file -> nothing) | `:361-364,583-594` |
| `/config|` | yes | - | configurator page data | BIN `itemsj`, `widget`, `config`, `scenar`, `errors`, `settin` | `:240-247` |
| `/gifnoc|` | yes | config.json text | write /config.json (atomic temp+rename). **Not applied** | BIN `issave` `{"what":"config","ok":1/0}` | `:250-252`; `WsServer.cpp:65-68` |
| `/tuoyal|` | yes | layout.json text | write /layout.json | BIN `issave` `{"what":"layout",...}` | `:253-255` |
| `/oiranecs|` | yes | scenario text | write /scenario.txt **and** schedule reconfigure (matched by two `if`s, both run) | BIN `issave` `{"what":"scenario",...}`; after the handler (same loop): reconfigure, then BIN `errors` to requester | `:256-263,79-101` |
| `/apply|` | yes | - | reconfigure from files already on flash (after `/edit` upload) | after reconfigure: BIN `errors` | `:259-263,79-101` |
| `/connection|` | yes | - | connection page data | BIN `widget`, `config`, `scenar`, `settin`, `ssidli`, `errors` (WIFI_ASYNC branch inactive: list not reset) | `:270-284` |
| `/sgnittes|` | yes | settings JSON object | validate (JSON object, 2..4095 bytes) -> replace RAM settings wholesale, refresh sysConfig, write /settings.json, re-add this device to list, `wifiSettingsChanged()` | invalid: `issave {"what":"settings","ok":0}` and stop. Valid: `issave {"what":"settings","ok":1/0}` then `errors` | `:287-312`; `WsServer.cpp:71-77` |
| `/mqtt|` | yes | - (payload ignored) | apply MQTT settings already in RAM: status=`e13`, reconnect (blocking connect) | `errors` **broadcast** (from handleMqttStatus), then to requester `settin`, `errors`, `ssidli` | `:315-323`; `MqttClient.cpp:477-485,147-151` |
| `/scan|` | yes | - | WIFI_BACKGROUND branch: send current list now, request a scan | BIN `ssidli` (current, may be stale/`{}`); later, if a scan actually runs, `ssidli` **broadcast** | `:327-330`; `WiFiBackground.cpp:187-209,470-474` |
| `/list|` | yes | - | | BIN `settin` | `:353-357` |
| `/tsil|` | yes | devlist JSON | write /devlist.json | none | `:367-369` |
| `/system|` | yes | - | | BIN `errors`, `settin` | `:376-379` |
| `/localt|` | yes | unix seconds, fraction allowed (`1734300000.123`) | `settimeofday` (UTC); makes time "synced" -> charts start logging | none | `:381-423`; `NTP.cpp:27-62` |
| `/dev|` | yes | - | | BIN `errors`, `settin`, `config`, `itemsj` | `:428-435` |
| `/profile|` | yes | - | | BIN `otaupd` (/ota.json), then `prfile` (/myProfile.json, else /flashProfile.json) | `:440-449` |
| `/rorre|` | yes | JSON object | merged into errors JSON (e.g. clear `{"wse1":0}`, set `{"chver":500}`) | none | `:456-458`; `JsonUtils.cpp:186-217` |
| `/reboot|` | yes | - | save values, `delay(1000)`, restart | none | `:461-464`; `UpgradeFirm.cpp:511-516` |
| `/clean|` | yes | - | delete /db/* and all chart files | none | `:467-469`; `FileUtils.cpp:263-273` |
| `/update|` | yes | server base URL or empty | after handler: OTA from server (littlefs.bin then firmware.bin); empty -> URL from settings + `errors.chver` | none; on success reboot; result in /ota.json (read via `/profile|`) | `:472-475,80-86`; `UpgradeFirm.cpp:43-104,518-546` |
| `/order|` | yes | `{"id","key","value"}` | `onModuleOrder` of item (no built module implements it) | none | `:492-508` |

Duplicates / overlaps:
- `/oiranecs|` appears in two `if`s; both run: write then reconfigure (`WsServer.cpp:256-263`).
- `/scan|`, `/connection|`, `/sgnittes|` have `#ifdef` branches; active for ESP8266 = WIFI_BACKGROUND (`WsServer.cpp:275-278,294-311,328-344`).
- `/list|` (WS, settings) vs HTTP `GET /list` (file list); `/update|` (WS, server OTA) vs HTTP `/update` (file upload) are different things.
- Unknown header / no `|` in first 16 bytes: logged, nothing sent (if auth required, `/authreq|` is sent first) (`WsServer.cpp:159-174`).

### 3.1 Reconfigure sequence (`/oiranecs|`, `/apply|`)
`saveValuesNow` -> clear scenario -> delete all items (incl. network items) -> reload settings + values.json from flash -> `configure("/config.json")` -> load scenario -> leave safe mode (`errors.safe=0`) -> `onStart` event -> `errors` to requester (`src/WsServer.cpp:87-101`). Items created with `val` or restored `needSave` values broadcast `status` during this (`src/classes/IoTItem.cpp:31-46`). Re-request `/params|` (and `/charts|`) afterwards.

---

## 4. Messages the firmware sends on its own

| Header | Trigger | Payload | Recipients | Frequency | Cite |
|---|---|---|---|---|---|
| `status` | item value registered (`regEvent`) and (value hash changed OR first time OR >=300 s since last send) | `{"status":"<value>","topic":"<mqttRootDevice>/<id>"}` value always a JSON string | all ready clients | per change; slow client: changes coalesced, only latest value per item, sent when its queue is empty | `IoTItem.cpp:112-123`; `WsSender.cpp:434-483`; `Const.h:110` |
| `status` (forced) | `/control|` order executed (always echoed even if unchanged); empty order value `null`/`undefined`/`NaN` -> current value re-sent | same | all | per order | `EventsAndOrders.cpp:65-91` |
| `errors` | every 60 s (`PTASK`, also at boot) | errors JSON (see 6.6) | all | 60 s | `PeriodicTasks.cpp:5-47`; `WsServer.cpp:558-565` |
| `ssidli` | every 60 s; after each completed Wi-Fi scan | `{"0":"ssid","1":"ssid2",...}` | all | 60 s + scans | `WsServer.cpp:559`; `WiFiBackground.cpp:187-207` |
| `devlis` | every 60 s if `udps!=0` | device array (6.8) | all | 60 s | `WsServer.cpp:562-564` |
| `errors` | MQTT status change detected in mqttLoop; `/mqtt|` | errors JSON | all | on change | `MqttClient.cpp:41,46,477-485` |
| `corelg` | every log line (`SerialPrint`) when `settings.log != 0` and >=1 WS client | text `"<hh:mm:ss or Nd hh:mm> [<level>] [<module>] <msg>"` (not JSON) | all; **dropped** (not queued) for a client that is busy | per line | `utils/SerialPrint.cpp:9-24`; `WsSender.cpp:390-392` |
| `chartb` | new Loging point while its `<id>-date` == today | `{"maxCount":86400,"topic":"<root>/<id>","status":[{"x":<unix>,"y1":<raw value>}]}` | all | per point | `Loging.cpp:362-367,469-482` |
| `chartb` (empty) | chart publish found no file in range | `{"maxCount":0,"topic":"<root>/<id>","status":[]}` | all | per request/date change | `Loging.cpp:349-352,369-374` |
| `charta` | `<id>-date` item value set (time first synced, or client sends `/control|<id>-date/dd.mm.yyyy`) | see 5 | **all** clients (+MQTT) | per date change | `Loging.cpp:529-545` |

Notes:
- `status` is also sent for non-local items (other devices' MQTT events, `onInit`, `onStart`, `onWifi`, `<id>_onError`); they are not in `params`. Ignore unknown ids (`IoTItem.cpp:368-401`; `SerialPrint.cpp:29-39`; `Main.cpp:180,305`).
- Network down (no AP client and STA not connected): `sendStringToWs`/`sendCharsToWs` drop everything (`WsSender.cpp:411-414`).

---

## 5. Charts (Loging module)

Config item: `{"subtype":"Loging","id":"tlog","logid":"<item to log>","int":<minutes, 0 = log only on setValue>,"points":<=300,"daysSave":N,"daysShow":N, ...}` (`Loging.cpp:32-56`). `points>300` clamped.

| Aspect | Detail | Cite |
|---|---|---|
| Companion item | constructor creates item `<id>-date` (subtype `date`, local, string). Value `""` until time sync, then today `dd.mm.yyyy` (zero-padded, 4-digit year). Appears in `params`/`status` | `Loging.cpp:53-54,553-563`; `NTP.cpp:213-217` |
| Choose day | send `/control|<id>-date/dd.mm.yyyy` (open command). Parsed as `day.month.year`; ISO `yyyy-mm-dd` parses wrong. Changes the date **for all clients** and triggers `charta` to all | `NTP.cpp:219-245`; `Loging.cpp:529-545` |
| Initial history | `/charts|` after `/parend|`; sends to requester only | `WsServer.cpp:206-233`; `web_dash/dash.html:186` |
| File selection | files of `/lg/<id>/` with local file time `t` where `reqDate - daysShow*86400 < t < reqDate + 86400` (`daysShow=0` -> only that day) | `Loging.cpp:282-353,488` |
| `charta` message | meta JSON `{"maxCount":86400,"topic":"<root>/<id>"}`, payload = raw file content. One message per file, any number of files, **no end marker** | `Loging.cpp:307-319,355-360` |
| File content | `{"x":1797263312,"y1":-127},{"x":...,"y1":...},` (comma after every point, no brackets, no newlines). Client: `JSON.parse("[" + body.trim().replace(/,$/,"") + "]")` | `Loging.cpp:97-100,214-257`; real file `device_backups/.../lg/tlog/135272912.txt`; `web_dash/dash.html:188-190` |
| x | UTC unix seconds (`unixTime`) | `NTP.cpp:28`; `Loging.cpp:99` |
| y1 | written by ArduinoJson from float; `nan`/`inf` points skipped | `Loging.cpp:87-100` |
| New point | `chartb` with one point, broadcast, only if `<id>-date` == today | `Loging.cpp:469-482` |
| Manual point | `/control|<id>/<number>` adds a point (Loging overrides setValue); sends `chartb` **twice** with same x | `Loging.cpp:143-213,489-495` |
| File layout | `/lg/<id>/<unixTimeShort>.txt` (`unix - 1661990400` at creation, UTC); `/db/<id>.txt` holds path of current file. New file when `points` exceeded or day changed | `Loging.cpp:103-140,214-242`; `FileUtils.cpp:253-261`; `Const.h:116` |
| Retention | files older than `daysSave` days or 60 days deleted at day change/first point; oldest deleted when FS free < 10 % (checked <= once/min) | `Loging.cpp:84-85,382-446` |
| Clear | `/clean|` deletes `/db/*` and every `/lg/<id>/*` | `FileUtils.cpp:263-273` |
| No range query | client cannot ask for an arbitrary range; only via `<id>-date` + configured `daysShow` | - |

---

## 6. HTTP endpoints (port 80)

Auth: when enabled, protected handlers need `Authorization: Basic base64(user:pass)` else **401** `Unauthorized` + `WWW-Authenticate: Basic realm="IoT Manager Login"` (`src/StandWebServer.cpp:181-206`). Any URL containing `/..` -> connection closed (ESP8266 hook) (`:218-223`). Server handles one connection at a time; idle pre-connections dropped after 300 ms (`include/Global.h:93-104`).

| Path | Method | Auth | Params | Response | Cite |
|---|---|---|---|---|---|
| `/`, `/index.html` | GET | open | - | file (see serving rules) | `StandWebServer.cpp:383-389,638-681` |
| `/dash*` (root, no further `/`, no `%`) | GET | open | - | file | `:208-212,386` |
| `/build/...` | GET | open | - | static dir, `Cache-Control: max-age=31536000`, `.gz` fallback, **no ETag** -> must cache-bust (`?hash`) | `:232`; core `RequestHandlersImpl.h:108-165` |
| `/favicon.ico` | GET | open | - | static file, 1 year cache, ETag = MD5 computed at boot | `:233`; core `RequestHandlersImpl.h:176-221` |
| `/ui` | GET | open | - | `{"hide":0|1,"apply":1[,"safe":1]}` no-store. `hide` from `settings.hidemenu` (1/true) | `:363-379` |
| `/login` | GET | Basic | - | `{"token":"<32 hex>"}` no-store (also when auth off) | `:355-359` |
| `/list` | GET | yes | `dir` | 200 `text/json` chunked `[{"type":"file","size":"123","name":"config.json"},{"type":"dir","name":"lg"}]`; size is a string; names without leading `/`. 400 `DIR ARG MISSING\r\n` / `BAD PATH\r\n`. **Empty dir returns `]`** | `:298-302,988-1052` |
| `/status` | GET | yes | - | `{"type":"LittleFS_8266", "isOk":"true", "totalBytes":"N", "usedBytes":"N","unsupportedFiles":""}` numbers as strings | `:293-296,420-452`; `include/EspFileSystem.h:37` |
| `/edit` | GET | yes | - | /edit.htm(.gz) or 404 `FileNotFound` | `:305-308,1220-1231` |
| `/edit` | PUT | yes | `path` [, `src`] | create file (`path`), folder (`path/`), or rename `src`->`path`. 200 text = parent dir. 400 `PATH ARG MISSING`/`BAD PATH`/`PATH FILE EXISTS`/`BAD SRC`/`SRC FILE NOT FOUND`; 500 `MKDIR FAILED`/`CREATE FAILED`/`RENAME FAILED` | `:311-314,899-982` |
| `/edit` | DELETE | yes | first arg (any name, e.g. `?path=/x`) | recursive delete. 200 text = remaining parent; 400 `BAD PATH`; 404 `FileNotFound` | `:317-320,866-886` |
| `/edit` | POST multipart | yes | file part; **target path = part filename** (`/` prepended if missing) | 200 empty body; 500 `<error>\r\n` (see below) | `:325-330,753-798` |
| `/update` | GET | yes | - | built-in HTML update page (PROGMEM) | `:343-346,495-533` |
| `/update?info=1` | GET | yes | - | `{"board":"esp8266_16mb","id":"<chipId>","ver":500,"build":"<bt>","md5":"<sketch md5>","safe":0,"up":<s>,"heap":<bytes>,"fchip":<bytes>,"fbuild":<bytes>,"net":true}` no-store (`fchip` ESP8266 only, `fbuild` ESP8266/ESP32) | `:534-555` |
| `/update` | POST multipart | yes | file = firmware.bin (0xE9/0x1F) or littlefs.bin (detected by content); optional `md5` arg | 200 `Файл записан, устройство перезагружается` then reboot; 500 error text (Russian). `Access-Control-Allow-Origin: *` | `:347-350,464-492`; `UpgradeFirm.cpp:277-395` |
| `/update` | OPTIONS | open | - | 200 + CORS `*` | `:351,459-462` |
| `/set` | GET | yes | `routerssid`, `routerpass` | only while STA not connected: writes them (as strings) and saves -> 200 `ok`; else 409 Russian text | `:262-279` |
| `/localota` | GET | yes | - | HTML form | `:332-335,454-456` |
| `/localota_handler` | GET | yes | `server` | OTA from `<server>/littlefs.bin` + `/firmware.bin`; HTML reply only on error; success = reboot without reply | `:337-340,557-560`; `UpgradeFirm.cpp:37-104` |
| any other path | GET | yes | `download` (any value) -> `application/octet-stream` | file from FS or 404 debug text `Error: File not found...` | `:383-389,1175-1212` |

### 6.1 File serving rules (`handleFileRead`)
- `/x/` -> `/x/index.html`; if file missing, `<path>.gz` is served with `Content-Encoding: gzip` and content type of the original name (`StandWebServer.cpp:638-662`; core `ESP8266WebServer-impl.h:534-543`).
- ETag only for `/index.html` and `/dash*` files up to 300 000 bytes: `ETag: "<fnv1a32 hex>-<size hex>"`, `Cache-Control: no-cache`, `If-None-Match` equal -> 304. Tags cached for 3 paths, cleared on any `/edit` upload/delete (`:598-681,780,867`).
- Other files: no cache headers.

### 6.2 Upload (`POST /edit`) rules
- Written to `<dir>/~tmp`, renamed over the target only when complete and size == received size (`StandWebServer.cpp:751-798`; `FileUtils.cpp:7-31`).
- Space check: needs `total > used + contentLength + 16384`. If not: precious files refused with 500 `NO SPACE: ...`; other files written in place (`:707-726,768-775`).
- Precious: `/settings.json`, `/config.json`, `/scenario.txt`, `/layout.json`, `/values.json`, `/dash*.json` (`:723-726`).
- `/settings.json`: must be a JSON object < 4096 bytes (UTF-8 BOM allowed), else 500 `BAD SETTINGS: ...`; on success settings reloaded into RAM + Wi-Fi re-check (`:728-743,783-794`).
- Other errors: `CREATE FAILED`, `WRITE FAILED`, `ABORTED` (`:745-797`).
- Uploading config.json/scenario.txt does **not** apply them: send WS `/apply|` (`WsServer.cpp:259-263`). `/ui` reports `"apply":1` as feature flag (`StandWebServer.cpp:376`).
- No CORS on `/edit`: a page served by board A cannot upload to board B (only WS works cross-board).

---

## 7. Files and JSON shapes

### 7.1 settings.json (RAM copy `settingsFlashJson`, max 4095 bytes)
Read at boot (max 4096, BOM/whitespace tolerated; if unreadable, RAM keeps defaults and the file is never overwritten until a valid save) (`EspFileSystem.cpp:21-66,84-91`).

| Key | Type | Meaning / default | Cite |
|---|---|---|---|
| `name` | str | device name (devlist, MQTT name if `HOMEd_names`) | `DeviceList.cpp:9`; `MqttClient.cpp:163-164` |
| `apssid` / `appass` | str | own AP; default name `IoTManager` if empty/`null`/>32; pass <8 or >64 -> open AP; channel 6 | `WiFiBackground.cpp:146-168` |
| `routerssid` / `routerpass` | str **or** array of str | networks tried in order; missing passwords = "" | `utils/WiFiUtils.cpp:47-56` |
| `timezone` | int hours | added to UTC (integer only) | `utils/SysConfig.cpp:8`; `NTP.cpp:131-133` |
| `ntp` | str | default `pool.ntp.org` | `NTP.cpp:86-89` |
| `weblogin` / `webpass` | str | web auth; missing -> `admin`; empty -> auth off | `StandWebServer.cpp:108-125` |
| `hidemenu` | 1/true | hide menu except dashboard (via `/ui`) | `StandWebServer.cpp:363-373` |
| `mqttServer`, `mqttPort`(int), `mqttPrefix`, `mqttUser`, `mqttPass` | | applied at boot or on WS `/mqtt|`; `mqttPrefix` also builds topic root | `MqttClient.cpp:157-167`; `EspFileSystem.cpp:52-55` |
| `HOMEd_names` | int | MQTT client name = `name` | `MqttClient.cpp:163` |
| `mqttin` | 0/1 | accept events/orders from other devices via MQTT | `MqttClient.cpp:176-180,303,318` |
| `serverip` / `serverlocal` | str URL | OTA base: `<serverip>/iotm/<board>/<errors.chver>/` or `<serverlocal>/iotm/<board>/400/` | `UpgradeFirm.cpp:518-546` |
| `log` | int | !=0 -> stream log lines (`corelg`) | `SerialPrint.cpp:11` |
| `serlog` | int | 0 all to Serial, 1 errors only, other none | `SerialPrint.cpp:10` |
| `udps` | int | UDP discovery on (RAM list + periodic `devlis`) / off (file list) | `DeviceList.cpp:19-31,51-54`; `WsServer.cpp:562,585` |
| `wg` | str | discovery workgroup | `DeviceList.cpp:6,62` |
| `stat` | int | send reboot stats to iotmanager.org | `utils/Statistic.cpp:18-22` |
| `i2c`, `pinSCL`, `pinSDA`, `i2cFreq` | int | I2C pin override at boot if `i2c!=0` | `Main.cpp:149-164` |
| `safePins` | str | safe-mode output levels `"12=1, 13=0"` (separators `, ; space`); ESP8266 pins 0-16 except 6-11 | `utils/SafeStart.cpp:179-210` |
| `debugTraceMsgTlgrm` | int | used only in WIFI_ASYNC (ESP32) path | `utils/WiFiUtils.cpp:131-133` |
| `id`, `ip`, `root` | str | **written by firmware into RAM** (chipId, current IP, topic root). Read-only for UI; re-added only at boot/IP change | `EspFileSystem.cpp:53-64`; `WiFiBackground.cpp:134-141` |
| `wifirep_*` | | only `esp32_wifirep` build | - |

Example (placeholders): `{"name":"Dev1","apssid":"IoTmanager","appass":"","routerssid":["Home","Dacha"],"routerpass":["pw1","pw2"],"timezone":3,"ntp":"pool.ntp.org","weblogin":"admin","webpass":"admin","mqttServer":"","mqttPort":1883,"mqttPrefix":"/c001","mqttUser":"","mqttPass":"","serverip":"","serverlocal":"","log":0,"serlog":0,"mqttin":0,"udps":1,"wg":"group1","i2c":0,"pinSCL":0,"pinSDA":0,"i2cFreq":100000,"safePins":"12=1","hidemenu":0,"id":"1234567-7654321","ip":"192.168.1.50","root":"/c001/1234567-7654321"}`

### 7.2 config.json
Array of item objects. Parsed element by element (`{...}` balanced, strings respected); invalid element skipped; element without built module logged and skipped (`ESPConfiguration.cpp:12-90`). Keys used by core (`IoTItem.cpp:8-54`): `subtype` (required), `id` (required), `int` (s; negative = ms; 0 = no periodic; Loging: minutes), `multiply`, `plus`, `round` (0-6), `numDigits` (min width, zero-padded), `global`, `map` (`"a,b,c,d"`), `val` (initial), `needSave`, `trackingID`. UI-only keys ignored: `type`, `widget`, `page`, `descr`, `order`, `moduleName`. Numbers may be strings (`"int":"0"` in real configs).
Example: `[{"global":0,"type":"Reading","subtype":"Ds18b20","id":"temp","widget":"anydataTmp","page":"Main","descr":"Temp","int":10,"pin":14,"index":0,"addr":"","errVal":"-127","round":1,"order":2,"moduleName":"Ds18b20"}]` (from `configs/termostat.json`).

### 7.3 layout.json
Array; one widget per item = widgets.json entry + `page`, `descr`, `topic` (`<mqttRootDevice>/<id>`), `order`, `w`. Firmware only stores/sends it, and streams it entry by entry to MQTT (each entry must fit a 2048-byte JSON doc, else `errors.jse3=1`) (`MqttClient.cpp:405-428`).
Example: `[{"name":"toggle","label":"Switch","widget":"toggle","page":"P1","descr":"Auto","w":1,"topic":"/c001/1234567-7654321/auto","order":0},{"name":"chart1","widget":"chart","dateFormat":"HH:mm","maxCount":86400,"page":"P1","descr":"T","topic":"/c001/.../tlog","order":11},{"name":"inputDate","widget":"input","type":"date","page":"P1","topic":"/c001/.../tlog-date","order":12}]` (real backup).

### 7.4 widgets.json / items.json (read-only templates, generated by PrepareProject.py)
- widgets: `[{"name":"anydataDef","label":"Текст","widget":"anydata","after":"","icon":""}, ...]` (`data_svelte/widgets.json`).
- items: `[{"name":"Выберите элемент","num":0},{"header":"virtual_elments"},{"global":0,"name":"2. График","type":"Writing","subtype":"Loging","id":"log","widget":"chart2","page":"Графики","descr":"Температура","num":2,"int":5,"logid":"t","daysSave":5,"daysShow":0,"points":300,"moduleName":"Loging"}, ...]` (`data_svelte/items.json`).

### 7.5 values.json
`{"<id>":"<value string>", "rt_<id>":"..."}` saved values of `needSave` items (Runtime uses `rt_`). Max 4096 read; written <= every 10 s and before reboot/reconfigure/OTA; pruned near 3 KB (`EspFileSystem.cpp:94-186`; `Const.h:104`). Example `{"auto":"0","notify":"0"}`.

### 7.6 errors JSON (RAM only, `errorsHeapJson`)
| Key | Type | Meaning | Cite |
|---|---|---|---|
| `bt` | str | build time `d.m.yyyy h:m:s` (no zero pad) | `Main.cpp:131-133` |
| `safe` | int | 1 safe start active, 0 after reconfigure | `Main.cpp:167-169`; `SafeStart.cpp:125-128` |
| `heap`, `heapblk` | str | e.g. `"23.45kB"` | `PeriodicTasks.cpp:17,23-27`; `StringUtils.cpp:197-206` |
| `heapmin`, `loopm`, `loopx` | str | text with units/names (Russian) | `PeriodicTasks.cpp:24-29`; `LoopStat.cpp:104-135` |
| `rssi` | int | 0 (no STA) .. 6 excellent | `WiFiUtils.cpp:687-718` |
| `upt`, `uptm`, `uptw` | str | uptime board/MQTT/Wi-Fi `hh:mm:ss` or `Nd hh:mm` | `PeriodicTasks.cpp:32-34`; `TimeUtils.cpp:5-31` |
| `fl` | int | flash writes this session | `PeriodicTasks.cpp:36` |
| `fchip`, `fbuild` | int | flash size in bytes: real chip size (`ESP.getFlashChipRealSize`, ESP8266 only) and the size the build expects (`ESP.getFlashChipSize`). «Системные» shows them as «Память flash», UpdateDevices as the «Flash» column | `PeriodicTasks.cpp:37-43` |
| `bver`, `bn`, `wver` | str | `"500"`, board name, web version (last word of index.html `<title>`: the date of the newest web/ source, stamped by web/pack.py; the firmware reads only the first 512 bytes) | `PeriodicTasks.cpp:38-40`; `EspFileSystem.cpp:204-214` |
| `rst` | str | reset reason | `PeriodicTasks.cpp:42` |
| `freeBytes` | str | `"93.10% (13.03MB)"` every 10 min | `FileUtils.cpp:339-357`; `PeriodicTasks.cpp:11-15` |
| `mqtt` | str | `e1`..`e13`, `unk` (e5 connected, e13 connecting, e11 server empty) | `MqttClient.cpp:477-531` |
| `tme1` | int | 1 time not synced | `NTP.cpp:11-21,39,62` |
| `timenow` | str | `dd.mm.yy hh:mm` local | `NTP.cpp:66-72,207-211` |
| `passer` | int | 1 wrong Wi-Fi password | `WiFiBackground.cpp:123-127` |
| `wse1` | int | 1 a page was refused (never auto-cleared) | `WsServer.cpp:134` |
| `jse1`, `jse3` | int | JSON buffer / layout-to-MQTT error | `PeriodicTasks.cpp:69`; `MqttClient.cpp:422` |
| `scn` | str | scenario parse error text, `""` when OK | `IoTScenario.cpp:1286-1296` |
| `chver` | int | written by UI, target OTA version | `UpgradeFirm.cpp:522` |

### 7.7 Other files
| File | Shape | Notes / cite |
|---|---|---|
| scenario.txt | plain text scenario language | streamed by parser; empty save via WS writes a single space (`FileUtils.cpp:43,56`) |
| devlist.json | same array as 7.8 | written by `/tsil|`; created with this device if missing (`DeviceList.cpp:26-28`) |
| ota.json | `{"fs":0,"build":0}` 0 ok, 1 failed, 2 no server path | reset to `{}` at OTA start (`UpgradeFirm.cpp:65,594-599`; `Const.h:160`) |
| flashProfile.json / myProfile.json | build profile `{"projectProp":{"platformio":{"default_envs":"esp8266_16mb"}},"modules":{"virtual_elments":[{"path":"src/modules/virtual/Benchmark","active":false},...]}}` | sent as `prfile` |
| dash*.json, dash.html(.gz) | UI-only (custom dashboard), e.g. `{"v":2,"cols":24,"pages":[{"id":"1","items":[...]}]}` | open GET, precious; only `dash.json` survives FS OTA (`UpgradeFirm.cpp:571-592`) |
| wifi_last.json | `{"ssid":"..","pass":".."}` last working network (firmware-only) | `WiFiBackground.cpp:33,95-108` |
| /lg/, /db/ | charts (5) | |
| syslog.txt | text lines `dd.mm.yy hh:mm:ss \| uptime \| message` (`--.--.-- --:--:--` when time is unknown), max 4096 bytes, trimmed to the last 2048 | always written by the firmware: one line per boot (reset reason, exception address, previous uptime and lowest heap, loop stage at crash or loop-watch restart, last alive mark), "Время получено", low memory once per boot (`utils/SysLog.cpp`). Read with GET (login), cleared with DELETE `/edit?path=/syslog.txt`; erased by FS OTA |
| alive.txt | one line: time, uptime, free and lowest heap | rewritten 5 min after boot, then every 30 min; read into the next boot line and removed (`utils/SysLog.cpp`) |
| `~tmp` | temp file per folder during writes | `FileUtils.cpp:7` |

Survive FS OTA (kept in RAM and rewritten): config.json, settings.json, layout.json, scenario.txt, values.json, dash.json (`UpgradeFirm.cpp:571-592`). Everything else (widgets/items/index/build, charts) is replaced/erased.

### 7.8 devlis payload
`[{"wg":"group1","ip":"192.168.1.50","id":"1234567-7654321","name":"Dev1","status":false,"fv":500}, ...]` (`DeviceList.cpp:3-16`). Max ~3500 bytes, merged by id/ip (`DeviceList.cpp:40,121-159`). May be empty string payload if list empty.

---

## 8. Limits and timing

| Limit | Value | Cite |
|---|---|---|
| Free heap | ~40 KB at runtime (static RAM 37 KB) | `lib/WebSockets/src/WebSockets.cpp:461`; `docs/numbers_and_strings.md:66` |
| Incoming WS message | hard 15 KB; practical ~4 KB (needs contiguous block len+4 KB). Bigger files -> `POST /edit` + `/apply|` | `WebSockets.cpp:444-468`; `web_dash/connect.js` `wsLimit()` uses 4000 |
| settings | < 4096 bytes, JSON object | `Const.h:106`; `WsServer.cpp:71-77` |
| Per-client send queue | 12 jobs; when full or heap < 8000 B the firmware **blocks loop** draining (up to 3 s without progress / 10 s total), then drops the client | `WsSender.cpp:26-31,313-327,353-357` |
| Send pacing | 1 WS frame per client per loop pass; max 4 frames in flight; <=1024 B per frame; `params` chunk needs >=1000 B free TCP buffer | `WsSender.cpp:17-31,62-100,337-342` |
| Order queue | 16 orders, 1 executed per loop; overflow executed immediately | `EventsAndOrders.cpp:16-17,95-107` |
| Event processing | <= 20 ms per loop | `EventsAndOrders.cpp:18,130-153` |
| Status resend | unchanged value re-sent at most every 300 s | `Const.h:110` |
| Pages | 3 simultaneous; close/hide tabs (existing client hangs up after 30 s hidden) | `Const.h:108`; `web_dash/dash.html:173-178` |
| Board blocking commands | `/reboot|` (1 s), `/mqtt|` (synchronous MQTT connect), `/update|`, reconfigure | `UpgradeFirm.cpp:511-516`; `MqttClient.cpp:147-151` |
| Wi-Fi scan | only when online or in AP-waiting phase, at most every 10 s, <=30 SSIDs, hidden/duplicates removed | `WiFiBackground.cpp:28-31,186-207,470-474` |
| Loop watchdog | loop silent 180 s -> restart | `SafeStart.h:15`; `SafeStart.cpp:80-92` |
| Safe start | after 5 failed boots; config+scenario not loaded; auto-retry after 10 min without pages (60 min max) | `SafeStart.h:11-14`; `SafeStart.cpp:95-162` |

What breaks if a page sends too much: big message -> socket closed 1009/1011; rapid page-data requests (`/config|`, `/connection|` each queue 6 jobs incl. files) fill the 12-job queue -> loop blocks, relays/sensors stall, client may be dropped; out-of-memory enqueue fails silently (`WsSender.cpp:358-362,399-404`).

Recommended client behaviour: one request at a time, wait for its last reply or `/tstr|` barrier; send `/charts|` only after `/parend|`; keep WS text messages <= 4 KB.

---

## 9. Quirks and traps

1. **Reversed names**: `/gifnoc|` config, `/tuoyal|` layout, `/oiranecs|` scenario, `/sgnittes|` settings, `/tsil|` list, `/rorre|` errors.
2. Two framing styles: TEXT replies start with `/` and end with `|` (`/parend|`); BINARY data use `header|NNNN|` with header **without** `/`.
3. Header names are truncated 6-char words: `settin`, `ssidli`, `devlis`, `itemsj`, `widget`, `scenar`, `prfile`, `otaupd`, `corelg`, `charta`, `chartb`, `issave`.
4. All item values are JSON **strings** (`"23.5"`, `"1"`); numbers with `round` + `numDigits` are zero-padded (`"%0*.*f"`, e.g. `"07.5"`). `nan` is sent as the string `"nan"` (`IoTItem.cpp:141-156`; `StringUtils.cpp:168-173`).
5. Empty `/control|id/` value becomes number `0` (empty string counts as a number) (`StringUtils.cpp:175-195`; `IoTItem.cpp:82-92`). Values `null`/`undefined`/`NaN` are ignored and the old value is re-sent.
6. `chartb` inserts the value **unquoted**: zero-padded (`07.5`) or non-numeric logged values give invalid JSON (`Loging.cpp:365`). Wrap `JSON.parse` in try/catch.
7. `/control|` of a Loging id sends the same point twice (`Loging.cpp:489-495`). Dedupe by `x`.
8. `topic` = `mqttPrefix + "/" + chipId + "/" + id`; prefix can be empty (`"/<chip>/<id>"`) and changes after `/mqtt|`/reboot. Take the id as the part after the last `/` (`WsSender.cpp:434-443`; `MqttClient.cpp:166`).
9. `params` is split into several messages; merge them. Only local, non-Loging items. `status` also arrives for unknown/network ids.
10. Shared messages (`errors`, `settin`, `ssidli`, `devlis`) are deduplicated while queued: their order relative to other replies is not guaranteed (`WsSender.cpp:364-369`).
11. Missing file = no message (except `scenar`). Don't wait for `layout` if layout.json is absent; use `/tst|`.
12. `/gifnoc|` alone does not apply config; `/oiranecs|` (or `/apply|`) does, so send config **before** scenario.
13. `/sgnittes|` replaces the whole RAM settings: send the full object received in `settin` (incl. `id`, `ip`, `root`). Omitting `weblogin`/`webpass` silently turns auth to `admin`/`admin`. MQTT changes need a following `/mqtt|`.
14. Settings numeric fields read with `jsonReadInt`: `timezone` 3.5 -> 3.
15. `routerssid`/`routerpass` may be a string or an array; `/set` writes strings.
16. `/list` (HTTP): sizes are strings; empty directory returns `]` (invalid JSON).
17. `/status` numbers are strings `"true"`, `"123"`.
18. Date for charts must be `dd.mm.yyyy`; the date is global for all pages; changing it stops live `chartb` points for everyone unless it is today.
19. `chartb` with empty `status` after `/charts|` is broadcast to every page, not only the requester.
20. `charta` has no end marker and no count.
21. `/build/*` is cached for a year with no ETag; new UI files need new names or query hashes (`StandWebServer.cpp:232`).
22. Dashboard-only (unauthenticated) page can control items but cannot send `/localt|`, `/scan|`, settings, etc.
23. `errors.wse1` stays 1 forever unless cleared with `/rorre|{"wse1":0}`.
24. Condition `getSubtype() == "Loging" || "LogingDaily"` is always true (`WsServer.cpp:228`, `FileUtils.cpp:269`): `/charts|` and `/clean|` call chart methods on every item; harmless in this build (base methods are empty, `IoTItem.cpp:234-238`).
25. `/scan|` replies with the old list immediately; a new list comes later only if a scan was allowed (online/AP-waiting, >10 s since last). Don't block the UI waiting for it.
26. Text `/full|` is written just before the socket is dropped; it can be lost.
27. `/update|` empty payload: URL from `errors.chver` (set via `/rorre|`) + `settings.serverip`, else `serverlocal` + version 400.
28. A WS binary frame from the client is ignored (only TEXT).
29. Uploading via `/edit` uses the multipart **filename** as path, so `new Blob([...])` must be appended with name `"/config.json"`.

---

## 10. ESP32 differences (same source)

| Area | ESP32 | Cite |
|---|---|---|
| Wi-Fi | `WIFI_ASYNC`: `/connection|` resets `ssidli` to `{"0":"Scanning..."}`; `/scan|` starts ScanAsync only when list equals that; `/sgnittes|` reconnects if networks changed | `Const.h:125-127`; `WsServer.cpp:275-278,294-311,336-344` |
| TX back-pressure | none: room always 1024, sends may block | `WsSender.cpp:20-24,81-93` |
| Incoming payload heap check | ESP8266 only | `WebSockets.cpp:459-468` |
| `/..` URL hook | ESP8266 only (ESP32 path traversal not blocked) | `StandWebServer.cpp:215-224` |
| `If-None-Match` | collected explicitly | `StandWebServer.cpp:225-228` |
| `/list` | non-chunked; missing dir -> 500 `BAD ARGS` | `StandWebServer.cpp:1055-1106` |
| Content types | own table | `StandWebServer.cpp:562-593` |
| `/update` | size unknown at start | `StandWebServer.cpp:469-473` |
| FS name | `LittleFS_32` | `include/EspFileSystem.h:8` |
| Modules | LogingDaily present in ESP32 builds | `platformio.ini:892-901` |

---

## Uncertain

- Exact `TCP_SND_BUF` (assumed lwIP2 low-memory, 1072 B -> max room ~1068 B per frame); not set in `platformio.ini`.
- Whether TEXT `/full|` reaches the browser before `stop(1)` closes the socket (`WebSocketsServer.cpp:429-442`).
- `y1` precision in chart files: ArduinoJson 6.18 float serialization may produce values like `23.39999962`; real sample only had integers.
- ArduinoJson converting string numbers (`"int":"0"`) to integers: relied on library behaviour (`asIntegral` parses strings), confirmed only indirectly by real configs that work.
- Duration of the blocking MQTT connect on `/mqtt|` (PubSubClient/WiFiClient timeouts not checked).
- `strDateToUnix("")` result when `<id>-date` is empty before time sync (file filter then effectively arbitrary).
- Behaviour of `ESP8266WebServer` for `DELETE /edit` with multipart body vs query: code uses `HTTP.arg(0)`; query `?path=` is the safe choice.
- Whether the old Svelte UI sends `/localt|` automatically (UI source absent).
