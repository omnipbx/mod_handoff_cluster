# mod_handoff_cluster

**🌐 [English](README.md) | [Русский](README_ru.md)**

Кластерное ядро High Availability для группы идентичных узлов FreeSWITCH
(модель **RAID-6**): детерминированное назначение ролей без выборов лидера,
membership/quorum, fencing, обслуживание и карантин узлов, маркеры переноса
сессий. Модуль — **host-оболочка**: само ядро (wire-кодек v3, crypto,
water-filling, failure detector, handshake, роли, маркеры) вынесено в
standalone-библиотеку **libdhac** (`DHAC_1.0`).

- Версия: `1.1.0` (протокол `v3`)
- Родственный модуль: `mod_handoff_takeover` (исполнитель переноса сессий)
- Ядро: `libdhac` (Deterministic High Availability Cluster)

---

## 1. Что делает модуль

Модуль отвечает **только за оркестрацию**: кто MASTER, кто SLAVE, кто жив,
какая карта ролей признана большинством, каким узлам публикуются маркеры
переноса. Сами сессии переносит `mod_handoff_takeover` через штатный sofia
recovery (`track_calls`).

| Операция | Команда | Результат |
|---|---|---|
| Состояние кластера | `status [json]` | карта ролей, пиры, часы, счётчики, membership |
| Версия/протокол | `version` | `HC_VERSION`, `proto=v3`, `node_id` |
| Обслуживание | `maintenance status\|on [reason]\|off\|reinit [reason]` | парковка узла (якорь, слот освобождён) |
| Карантин | `quarantine status\|on [reason]\|off` | узел виден в карте, но не голосует |
| Синхронизация часов ядра | `sync_clock` / `sync_clock_when_idle` | `fsctl` через пульс |
| Отладка | `debug raw\|off` | дамп каждого пульса на проводе |
| Перечитать конфиг | `reload` | атомарное применение `handoff_cluster.conf.xml` |

### 1.1. Жизненный цикл узла

```mermaid
stateDiagram-v2
    direction TB
    [*] --> BOOT
    BOOT --> STARTING : профили standby, JOIN-цикл
    STARTING --> SAFE_MODE : конфиг/личность/skew
    STARTING --> PROPOSED : картина собрана
    PROPOSED --> MASTER : ACK большинства, роль = MASTER
    PROPOSED --> SLAVE : ACK большинства, роль = SLAVE
    MASTER --> SLAVE : детерминированный demote (возврат узла)
    SLAVE --> MASTER : подтверждённый takeover (отказ MASTER)
    MASTER --> MAINTENANCE : оператор
    SLAVE --> MAINTENANCE : оператор
    MAINTENANCE --> SLAVE : ручной вывод (хвост очереди)
    MASTER --> QUARANTINE : crash-loop / оператор
    SLAVE --> QUARANTINE : оператор
    QUARANTINE --> SLAVE : ручной вывод
    SAFE_MODE --> STARTING : причина устранена
```

### 1.2. Модель RAID-6

- `desired-masters` — целевое число **Master** (несут нагрузку);
- `min-slaves` — минимальный тёплый резерв **Slave** (health/validation,
  на назначение ролей не влияет: роли считаются как
  `masters = min(desired-masters, alive)`);
- роли **не привязаны** к конкретным узлам: любой Slave подхватывает нагрузку
  любого отказавшего Master;
- `redistribute-threshold` — порог перераспределения сессий погибшего узла
  (§8).

Числа «6 Master + 2 Slave» далее — **референсный пример**
(`desired-masters="6" min-slaves="2"`, quorum 5), а не константы протокола.

### 1.3. Детерминированная карта ролей (tenure)

Порядок ролей задаётся **временем входа в кластер** (`tenure` = epoch
допуска), а не `switchs_uuid`:

1. карта строится по парам `(uuid, tenure)`, сортировка `(tenure, uuid)`;
   первые `min(desired-masters, alive)` — MASTER, остальные — SLAVE;
2. **возврат узла — в хвост** (`tenure = epoch + 1`): работающий Master не
   вытесняется, переносить сессии некуда и незачем;
3. **быстрый рестарт место сохраняет** (если узел не был объявлен DEAD):
   rolling upgrade без перетасовки ролей;
4. `tenure` входит в `assignment_hash`, но **не** в `view_hash`
   (последний — идентификатор состава).

Роль каждого узла вычисляет он **сам** из своего вида (`self ∪ живые пиры`);
пиры роли не назначают. Карта считается признанной только при ACK строгого
большинства (`members/2 + 1` от **конфига**).

### 1.4. Миграция на libdhac

Кластерное ядро вынесено в standalone-библиотеку **libdhac** (ABI `DHAC_1.0`,
контекстный API с инверсией управления). Модуль владеет только сокетами и
вызывает движок через `dhac_engine_on_packet()` / `dhac_engine_tick()`;
события движка доставляются через асинхронную очередь (ESL, state-actions и
запуск takeover — вне лока движка).

| Этап | Что сделано |
|---|---|
| 5a | линковка `-ldhac`; shadow-контекст и сверка `CFG_HASH` |
| 5b-1 | (исторический) dual-run/observe: живой контекст, cross-decode wire-байтов; заменён этапом 5b-2 |
| 5b-2 | **libdhac авторитетен**: транспорт = recv + tick (50 мс); mirror состояния и peer-кэша |
| 5c | `on_event` → асинхронная очередь (ESL/state-actions/takeover вне лока движка) |

Удалены из сборки: `hc_pulse.c`, `hc_crypto.c`, `hc_waterfill.c`,
`hc_membership.c`, `hc_handshake.c`, `hc_roles.c`, `hc_markers.c`. Требование к
стенду: установленный пакет `libdhac1` (с `dhac_ctx_get_peers()`).

---

## 2. Требования

### 2.1. libdhac

Кластерное ядро. Собирается и ставится отдельным пакетом `libdhac1`
(`libdhac-dev` — заголовки). Модуль линкуется с `-ldhac`; include-каталог
задаётся `HANDOFF_LIBDHAC` (по умолчанию `build.sh` ищет в
`/home/error/tmp/libdhac`, пакетная сборка — `/usr`). Без библиотеки модуль
соберётся, но без `-ldhac` (в `.so` будет `undefined symbol`).

### 2.2. Глобальная переменная `$${switchs_uuid}`

Стабильная личность узла в кластере; задаётся платформой OmniPBX
(`${_switchs_uuid}` в конфиге, резолвится до старта FS). Из него выводится
32-битный `node_id` на проводе: старшие 4 байта `SHA-256` от
**нормализованного** uuid (без `-`, lower case). Непрозрачный id (`node01`)
принимается с WARNING (совместимость стендов).

### 2.3. HMAC-ключ группы

`<security key="..."/>` — не менее 32 байт энтропии, **один** на все узлы
группы, уникальный для группы, хранится только в секретах платформы
(Vault/KMS/`.env`), не в git. Производный ключ:
`SHA256(security.key || "|" || group_name)`; на проводе — 16 Б усечения.
Пустой `key` = HMAC off (только для отладки, WARNING).

### 2.4. Транспорт и `node-ip`

- `mode="multicast"` (default) — пульс в multicast-группу + unicast-пробы;
- в `multicast` используются **два** сокета: `iface_ip:port` — отправка
  (egress через `IP_MULTICAST_IF`) и приём unicast-проб/`STATE`; `0.0.0.0:port`
  (`SO_REUSEADDR`, join группы через `iface_ip`) — приём multicast-пульсов.
  Сокет, привязанный к `iface_ip`, группу **не** принимает, поэтому RX-группа
  читается со второго сокета;
- `mode="unicast"` — один сокет, только unicast-gossip по списку `member node-ip`
  (среды без multicast: VMware NAT, часть KVM-конфигураций, облако);
- адрес пульса — `node-ip` **собственного** `<member>` (bind-адрес сокета),
  а не первичный адрес интерфейса; обязан принадлежать `interface`, иначе
  транспорт не стартует (SAFE_MODE + `config_error`).

### 2.5. NTP/chrony

Живость считается по **монотонному** clock приёмника, поэтому дрейф часов не
порождает ложных отказов. Но `ts` пульса (системный `CLOCK_REALTIME`) отсекает
stale/replay: `|Δ| > skew-bound` (2 с) → отброс. Требование деплоя: NTP/chrony,
skew ≤ 500 мс.

### 2.6. Общая БД группы

Обязательна HA-БД (Galera/Patroni / Tarantool multi-master через
`mod_tarantool`): в ней живут строки `recovery` (пишет sofia `track_calls`),
на которые опирается `mod_handoff_takeover`. Само кластерное ядро от БД не
зависит: membership/quorum/роли — в памяти модуля, БД — только зеркала
(best-effort) и recovery-данные. Отказ БД **не** порождает ложных отказов
узлов.

### 2.7. `mod_handoff_takeover`

Исполнитель переноса. Ядро публикует маркеры (`recovery_from` /
`recoverys_from`) и вызывает `handoff_takeover takeover <uuid> [quota]`
асинхронно (`bgapi`), подписываясь на `handoff_takeover::takeover_start` /
`::takeover_done`. Load order двух модулей не важен.

---

## 3. Состав модуля

| Файл | Назначение |
|---|---|
| `mod_handoff_cluster.c/.h` | `SWITCH_MODULE_DEFINITION`, load/shutdown/runtime, регистрация API, глобалы, `HC_VERSION`, состояния, события |
| `hc_config.c` | парсер `handoff_cluster.conf.xml` (собственный строгий XML-сканер), `CFG_HASH`, члены группы |
| `hc_dhac.c/.h` | **мост к libdhac**: маппинг конфига, I/O-callbacks (send/recv/tick), mirror состояния и peer-кэша, шимы, проброс quarantine/failover, `debug raw` |
| `hc_transport.c` | тонкий I/O: сокеты (cluster + observer), потоки recv/tick, дампы пиров и часов |
| `hc_api.c` | API-команды `help`/`version`/`status`/`debug`/`sync_clock*`/`reload` |
| `hc_maint.c` | якорь обслуживания (`handoff_cluster.maintenance`) + API `maintenance` |
| `hc_quarantine.c` | якорь карантина (`handoff_cluster.quarantine`) + API `quarantine` |
| `hc_events.c` | ESL-события `handoff_cluster::*`, общий конверт |
| `hc_takeover.c` | formulaV2-квота, таблица `hc_dead_master[]`, async-запуск `handoff_takeover`, подписка на `takeover_*` |
| `hc_state_action.c` | state-actions: core-gate `fsctl pause/resume` + профильные `sofia profile <name> <op>` |
| `hc_pulse.h` | **только типы провода v3** (кодек теперь в libdhac) |
| `conf/handoff_cluster.conf.xml` | конфигурация группы (платформа — источник истины) |
| `build.sh` | pre-make helper (LOCAL_OBJS) + `--syntax-only` |

---

## 4. Сборка и установка

```bash
# из корня дерева FreeSWITCH
./src/mod/applications/mod_handoff_cluster/build.sh
make mod_handoff_cluster
make mod_handoff_cluster-install

# быстрая проверка синтаксиса без configure (системные заголовки FS)
./src/mod/applications/mod_handoff_cluster/build.sh --syntax-only
```

`build.sh` обязателен: `modmake.rules` линкует только
`mod_handoff_cluster.c`, а helper-файлы (`hc_*.c`) попадают в `.so` только
через сгенерированный `LOCAL_OBJS`. Без него — `undefined symbol` при
`dlopen`. `build.sh` также подключает include/link-путь libdhac
(`HANDOFF_LIBDHAC`, по умолчанию `/home/error/tmp/libdhac`).

---

## 5. API

```
handoff_cluster help
handoff_cluster version
handoff_cluster status [json]
handoff_cluster debug raw|off
handoff_cluster maintenance status|on [reason]|off|reinit [reason]
handoff_cluster quarantine status|on [reason]|off
handoff_cluster sync_clock
handoff_cluster sync_clock_when_idle
handoff_cluster reload
```

| Команда | Назначение |
|---|---|
| `help` | список команд + напоминание о модели ролей (карта считается локально, пиры её не назначают) |
| `version` | `+OK version=1.1.0 proto=v3 group=... node_id=...` — дешёвый опрос для обнаружения смешанных версий при rolling upgrade |
| `status [json]` | состояние кластера: карта, пиры, часы, membership, счётчики (§5.2) |
| `debug raw\|off` | `raw` дополнительно дампит каждый исходящий `PULSE`/`PROXY_STATE` через публичный кодек libdhac (то, что реально примет пир) |
| `maintenance ...` | парковка узла (§7.3) |
| `quarantine ...` | карантин узла (§7.4) |
| `sync_clock*` | команда `fsctl` через пульс (§6.3) |
| `reload` | перечитать файл конфигурации без разрыва membership |

### 5.1. Примеры

```
freeswitch@node06> handoff_cluster version
+OK version=1.1.0 proto=v3 group=omnipbx-prod-1 node_id=9fc12f02

freeswitch@node06> handoff_cluster status
group=omnipbx-prod-1 version=1.1.0 proto=v3 node_id=9fc12f02 cfg_hash=8b145cde3cc11ff7 state=MASTER epoch=2 alive=8/9 quorum=ok dead=0
assignment_hash=94d8ce31e6f55783 desired-masters=6 min-slaves=2 threshold=50%
config: path=/etc/freeswitch/autoload_configs/handoff_cluster.conf.xml mtime=1795197423 size=7456 xml_synced=yes
me: switchs_uuid=01a06698-...-000106 node=freeswitch runtime_uuid=4f0d76cf-... tenure=2 debug=off iface_ip=192.168.92.106 source=self-node-ip
...
```

### 5.2. Состав вывода `status`

| Блок | Поля |
|---|---|
| Строка группы | `group`, `version`, `proto`, `node_id`, `cfg_hash`, `state`, `epoch`, `alive=N/M`, `quorum`, `dead` |
| Карта | `assignment_hash`, `desired-masters`, `min-slaves`, `threshold` |
| Конфиг | `config: path=... mtime=... size=... xml_synced=...` |
| Локальный узел | `me: switchs_uuid ... tenure ... debug ... iface_ip ... source` (`self-node-ip`\|`override`) |
| Обслуживание | `maintenance:` (`off`/`on`/`ignored`/`IDENTITY MISMATCH`) |
| Карантин | `quarantine:` (якорь, причина) |
| Ворота возврата | `rejoin: state=... elapsed=...` |
| Члены группы | строки `member <uuid> node_id <ip> <hostname> [never seen]` |
| Транспорт | `transport: iface ip mode multicast mcast_rx started packets_sent packets_recv dup garbage hmac_fail` (`mcast_rx` = `up`/`off`) |
| Отбраковка | `rejects: short magic ver group unknown_node stale_ts tlv critical_tlv legacy_v2 ip_mismatch` |
| SESSIONS | `sessions: interval count limit age` |
| Proxy | `proxy: enabled port setid started sent` |
| Публикация | `publish: last_pulse last_probe` |
| Handshake | `handshake: hs_state view_count acks maint view_hash assignment ack committed` |
| Пиры | `peers:` строки `uuid node_id ip hostname role epoch tenure hs ack last_seen skew load:idle/sessions/limit` |
| FD | `fd <uuid> <ALIVE\|SUSPECT\|FLAPPING\|DEAD> role=... last_seen=... probes_left=... flaps=...` |
| Часы | `clocks:` per-member `pulse_ts -> local_ts`, `skew`, `state (ok/drift/exceeded)`, `stale` |
| state-actions | `state-actions: profiles managed timeout` + per-profile `state=op ... status` |

Полный справочник полей (с примерами реального вывода) — §13.3.1
спецификации.

---

## 6. Конфигурация

Файл: `conf/autoload_configs/handoff_cluster.conf.xml`. Читается **напрямую с
диска** (`switch_xml_parse_file` в приватное дерево), а не через
`switch_xml_open_cfg` — источник истины файл; `reloadxml` для модуля не нужен
(после успешного `reload` модуль сам вызывает `switch_xml_reload()`).

### 6.1. Схема

```xml
<configuration name="handoff_cluster.conf" description="Handoff Cluster Core">
  <group name="omnipbx-prod-1"
         interface="eth0"
         mode="multicast"
         multicast-address="224.0.0.51"
         port="4096"
         ttl="1"
         session-interval="5">
    <member switchs-uuid="01a06698-...-000101" node-ip="192.168.92.101" hostname="node01"/>
    <!-- ... остальные члены -->
  </group>

  <!-- spec 300: TopoID FS<Region:0-F><AZ:0-F><Slot:00-3F> + род узла (type);
       присутствует в каждом пульсе кодека 0x30 (TLV TOPO 0x0D) — и member-,
       и proxy-пульсе. region 0..15, az 0..15, slot 0..63. type="slot" —
       этот модуль всегда слот; az-proxy / region-proxy зарезервированы под
       geo-DR демоны и здесь отклоняются (ERROR + игнор <topo>). -->
  <topo region="0" az="0" slot="62" type="slot"/>

  <cluster desired-masters="6" min-slaves="2" redistribute-threshold="50"/>

  <proxy enabled="false"
         interface="eth0" mode="multicast"
         multicast-address="224.0.0.52" port="4097"
         mcast-ttl="1" key="${_handoff_proxy_key}"
         interval="1000" setid="1">
    <member node-ip="192.168.92.201" hostname="kamailio-1"/>
  </proxy>

  <timers heartbeat-interval="1000"
          start-election-timeout="30"
          failure-threshold="3000"
          t-confirm="10000"
          t-grace="60000"
          anti-flapping="60000"
          anti-flapping-threshold="3"
          flapping-hold="15000"
          tick-interval="500"
          rejoin-master-cooldown-wait="10000"
          rejoin-master-cooldown="300000"
          rejoin-finish-timeout="60000"
          self-drain-timeout="120000"
          takeover-ttl="1000"/>

  <probes count="3" interval="500"/>
  <time skew-bound="2000" skew-safe-mode="1000" skew-measures="3"/>

  <state-actions default-timeout-ms="10000">
    <profile name="internal">
      <role state="MASTER"      op="start"/>
      <role state="SLAVE"       op="start"/>
      <role state="MAINTENANCE" op="stop"/>
    </profile>
    <profile name="external"/>   <!-- без <role> → не управляется -->
  </state-actions>

  <security key="${_handoff_key}" key-gen="1"
            fd-params-in-key="false"
            claim-lease-timeout="30000"
            claim-batch-size="10"
            claim-max-retries="3"/>
</configuration>
```

- источник конфигурации — платформа OmniPBX; подстановки `${...}` резолвятся
  **до** передачи в FS;
- в лог и `status` пишется фактически прочитанный путь и `mtime`;
- перед разбором файл проверяется **собственным строгим сканером**
  (`hc_xml_check()`): незакрытая кавычка в атрибуте даёт
  `-ERR configuration reload failed: line N: ...`, а не тихий no-op;
- битый/неполный конфиг **не применяется** — остаётся прежний (узел не
  «немеет»).

### 6.2. state-actions

Действия при смене состояния узла (единственная точка входа — `hc_hs_set_state()`):

- **Глобальный core-gate** (всегда): `target=MASTER` → `fsctl resume` в
  **конце** прогона; любой другой → `fsctl pause` в **начале** (новые сессии
  не берём, идущие живут). При старте runtime (`state != MASTER`) — `fsctl pause`.
- **Профильные действия** — только для `MASTER`/`SLAVE`/`MAINTENANCE` и только
  для managed-профилей: `sofia profile <name> <op>`, `op ∈ start|stop|restart|rescan`.
  Подтверждение событийное (`PUBLISH`→`up`, `UNPUBLISH`→`down`, `FAILURE`→`failed`),
  иначе `default-timeout-ms`.
- Профиль с `<role>` **обязан** задать полный набор `MASTER`/`SLAVE`/`MAINTENANCE`,
  иначе `config_error` и вся конфигурация отклоняется. Профиль без `<role>`
  объявлен, но не управляется.
- Секция **не входит** в `CFG_HASH` (локальный ресурс узла).

### 6.3. Синхронизация часов ядра FS

Внутренние часы ядра FS могут отставать от системных. Кластерные решения от
этого не зависят (живость — на монотонном clock), но таймер ядра влияет на
RTP-тайминги. Команда идёт через пульс: инициатор кладёт `cmd` в свой пульс,
получатели исполняют локально и **не ретранслируют**; дедуп по `cmd_id`,
замыкание петли — `last_cmd_executed`. API: `sync_clock`,
`sync_clock_when_idle`.

---

## 7. Модель: роли, кворум, обслуживание, карантин

### 7.1. Membership / Quorum / failure detector

- **Membership** — пульс «я жив» + реестр в памяти.
- **Quorum** — distinct `node_uuid` в FD-окне; `quorum_ok` = `alive ≥ members/2 + 1`
  (от конфига). Меньшинство не коммитит решения, идущие сессии продолжаются.
- **Failure detector** — тик 250 мс: нет пульса дольше `failure-threshold` →
  `SUSPECT` → `probe_count` unicast-проб с интервалом `probe_interval` → при
  молчании `DEAD` (событие `node_dead`); любой пульс/ответ пробы возвращает в
  `ALIVE`. ICMP/ARP — не доказательства (краш процесса не опускает сетевой стек).
- **FLAPPING** — per-peer: ≥ `anti-flapping-threshold` переходов `ALIVE→SUSPECT`
  за окно `anti-flapping` → пир удержан вне `view`/`tenure` на `flapping-hold`.
  Глобального гейта смены роли нет; промоушен идёт по `SUSPECT`, локальный guard
  5 с защищает только от повторного промоушена.
- **DECLARED_HUNG** — модуль молчит, но ядро FS живо (ESL отвечает): автоматический
  takeover запрещён до решения оператора.
- Член конфига, не приславший ни одного пакета с момента загрузки, диагностируется
  маркером `[never seen]` в `status` и однократным WARNING (он всё равно входит в
  знаменатель кворума).

### 7.2. Handshake формирования кластера

Мажоритарный two-phase commit **без БД**: JOIN_REQUEST → JOIN_REPLY → ASSIGNMENT_PROPOSAL
→ RESULT. Голос: узел ACK-ает **только один** `assignment_hash` за эпоху. Вид
(view) — `{self} ∪ {живые пиры}` в виде пар `(uuid, tenure)`; **вид не
заимствуется у пиров** (иначе погибший член защёлкивается навсегда). Коммит — при
ACK строгого большинства; два разных `assignment_hash` не могут оба набрать
большинство (множества ACK пересекаются).

`epoch` — **кластерный fencing-токен**: при одинаковом `assignment_hash` он
совпадает на всех узлах; растёт только при смене набора MASTER (вход/выход SLAVE
меняет `assignment_hash` без роста epoch). `STATE_REQ`/`STATE_REP` переносят
вектор tenure для узла без места (`tenure == 0`).

### 7.3. MAINTENANCE как вход карты и якорь

Роль не назначается пирами — каждый узел вычисляет карту сам. Значит
`MAINTENANCE` — это **вход**: запаркованный узел исключается из расчёта
Master-слотов (его `tenure` не входит в `assignment_hash`, слот он не занимает).
Переходы (`desired-masters=6`):

| Живых | паркуем | MASTER'ов | Результат | epoch |
|---|---|---|---|---|
| 8 (6M+2S) | SLAVE | 6 | 6M+1S + 1 MAINT | без роста |
| 8 (6M+2S) | MASTER | 6 | 6M+1S + 1 MAINT (7-й повышен) | **+1** |
| 7 (6M+1S) | SLAVE | 6 | 6M+0S + 1 MAINT | без роста |
| 6 (6M+0S) | MASTER | 5 | 5M+0S + 1 MAINT | **+1** |

Кворум не меняется (запаркованный узел пульсирует и голосует); anti-flapping к
переходам в/из MAINTENANCE не применяется (решение оператора). Паркуемый MASTER
свои вызовы не переносит сам — выжившие, увидев `role=MAINTENANCE`, запускают
перенос ровно как при DEAD (§8).

**Якорь обслуживания** — единственное, что модуль пишет на диск:
`$storage_dir/handoff_cluster.maintenance` (`magic=hc-maint / version=1`,
group/uuid/hostname/since/reason + reinit-история). Запись атомарная
(`tmp` + `fsync` + `rename` + `fsync` каталога), порядок всегда «сначала файл,
потом состояние». Карта ролей в файл **не пишется никогда** (она производная от
пульсов).

API: `maintenance status|on [reason]|off|reinit [reason]`. Матрица решений при
загрузке: нет файла / чужая `group` → игнор + WARNING; `switchs_uuid` якоря ≠
локальному → **CRIT + SAFE_MODE**, якорь сохраняется (клон/переустановка),
разрешение — `maintenance reinit`.

### 7.4. QUARANTINE

Узел **виден в карте** (`uuid:QUARANTINE:0;`, слот не занимает), но **не
голосует** — libdhac исключает его из handshake-acks. Приоритет **QUAR >
MAINT**; якоря разные файловые (`handoff_cluster.quarantine`). API:
`quarantine status|on [reason]|off`. Ручной вывод — только отдельной командой.

---

## 8. Переносы сессий: Case A/B и маркеры

Модель согласована и реализована в libdhac (`dhac_formula_quota()`); запуск —
`hc_takeover.c`.

- **Case A** — слот перекрыт поднявшимся SLAVE (`живых MASTER ≥ desired-masters`):
  весь слот берёт **промоутнутый MASTER** (max tenure; выбор по tenure, **не по
  load**). Детерминированно, без гонки; у остальных `quota_self = 0`. Команда
  `takeover <dead_uuid>` без квоты = 100%. Маркер `RECOVERY_FROM` (single).
- **Case B** — свободного SLAVE нет: `redistribute-threshold` **приоритетнее**
  formulaV2 и считается **относительно self** — если
  `R·100 < threshold · self.safe_capacity` → узел берёт весь слот (`quota_self = R`,
  multi); иначе — water-filling по флоту. Каждый MASTER решает независимо;
  гонка разрешается self-guarding claim (`switchs_uuid = source` в
  `mod_handoff_takeover`: «кто первый забрал — тот обслуживает»). Маркер
  `RECOVERYS_FROM` (multi).

Маркеры переносятся в каждом пульсе, пока активны (устойчивость к потере 1 %
пакетов важнее экономии). Тип (`single`/`multi`) — из `redist.single`;
`RECOVERY_FINISH` публикуется 1–2 пульса при завершении single, для multi —
withdraw. Предохранитель `takeover-ttl` снимает «запущен, но завис» и «нет
старта» (ручной `handoff_takeover takeover` маркер не публикует).

Возврат узла: ворота `WAIT_FINISH` → `SETTLE` → `ACTIVE_SLAVE`; критерий выхода
зависит от формы маркера (single — по `recovery_finish` от объявившего; multi —
по исчезновению своего uuid из `recoverys_from` всех живых). Кулдауны:
`rejoin-master-cooldown-wait` (10 с), `rejoin-master-cooldown` (300 с),
`rejoin-finish-timeout` (60 с). Инвариант R1: первичный вход — всегда SLAVE.

---

## 9. События ESL

Все события класса `CUSTOM` с подклассами `handoff_cluster::*`, резервируются
**до** чтения конфигурации. Общий конверт (снимается после обновления
`hc_globals`):

`HAC-Node-UUID`, `HAC-Switchs-UUID`, `HAC-Node-Name`, `HAC-Group`, `HAC-State`,
`HAC-Node-Id`, `HAC-Epoch`, `HAC-Tenure`, `HAC-Seq`, `HAC-Ts`.

| Подкласс | Когда | Уровень |
|---|---|---|
| `debug_changed` | `debug raw\|off` | INFO |
| `state_change` | любой переход состояния | NOTICE |
| `role_changed` | смена роли при коммите карты | NOTICE |
| `skew` | каждый пульс в зоне дрейфа (50 %/100 %) | WARNING / CRIT |
| `config_error` / `config_loaded` | неудача/успех load/reload | ERROR / INFO |
| `subsystem` | старт/стоп транспорта (`group`/`proxy`) | INFO |
| `maintenance_on` / `_off` / `_reinit` / `_rejected` | жизненный цикл якоря | NOTICE / CRIT |
| `recovery_from` / `recoverys_from` / `recovery_finish` | маркеры переноса | NOTICE |
| `redistribution` | расчёт квоты formulaV2 | NOTICE |
| `rejoin` | ворота возврата (`wait-single`/`wait-multi`/`settle`/`active`) | NOTICE |
| `state_action` | шаг state-actions | NOTICE |

Зарезервированы (подписка возможна заранее, но события пока не порождают):
`takeover_start`/`takeover_done`/`takeover_fail`, `node_dead`, `garbage`,
`safe_mode`, `quarantine`. Переход в `QUARANTINE` наблюдаем через `state_change`.

Подписка (ESL):

```
event plain CUSTOM handoff_cluster::state_change
event plain CUSTOM handoff_cluster::role_changed
event plain CUSTOM handoff_cluster::node_dead
event plain CUSTOM handoff_cluster::recovery_from
event plain CUSTOM handoff_cluster::recoverys_from
event plain CUSTOM handoff_cluster::maintenance_on
```

Правила: событие стреляет **после** изменения `hc_globals`; **никогда** под
`peers_lock` (обработчик может вызвать `status` и взять тот же мьютекс).

### 9.1. Матрица событий и заголовков

Карта для инсталлятора и потребителей ESL: какие заголовки несёт каждое
событие `handoff_cluster::*`. Подклассов у кластера заметно больше, чем у
`mod_handoff_takeover`, поэтому матрица ориентирована «событие → заголовки»
(транспонирование матрицы §5.5.7 соседнего модуля).

**Общий конверт** присутствует в **каждом** событии (снимается после обновления
`hc_globals`): `HAC-Node-UUID`, `HAC-Switchs-UUID`, `HAC-Node-Name`, `HAC-Group`,
`HAC-State`, `HAC-Node-Id`, `HAC-Epoch`, `HAC-Tenure`, `HAC-Seq`, `HAC-Ts`.

Активные подклассы:

| Подкласс | Уровень | Специфичные заголовки |
|---|---|---|
| `debug_changed` | INFO | — |
| `state_change` | NOTICE | `HAC-Old-State`, `HAC-New-State`, `HAC-Phase`, `HAC-Assignment` |
| `role_changed` | NOTICE | `HAC-Role`, `HAC-Assignment`, `HAC-Acks`, `HAC-Majority` |
| `skew` | WARNING / CRIT | `HAC-Action`, `HAC-Peer-UUID`, `HAC-Peer-Node-Id`, `HAC-Skew-Ms`, `HAC-Skew-Abs-Ms`, `HAC-Skew-Bound-Ms`, `HAC-Threshold-Pct`, `HAC-Direction`, `HAC-Clock`, `HAC-Pulse-Ts` |
| `config_error` | ERROR | `HAC-Reason`, `HAC-Path`, `HAC-Mtime`, `HAC-Xml-Error` |
| `config_loaded` | INFO | `HAC-Members`, `HAC-Cfg-Hash`, `HAC-Desired-Masters` |
| `subsystem` | INFO | `HAC-Subsystem`, `HAC-Action`, `HAC-Interface`, `HAC-Port`, `HAC-Mode`, `HAC-Multicast`, `HAC-Hmac`, `HAC-Session-Interval`, `HAC-Setid`, `HAC-Interval` |
| `maintenance_on` | NOTICE | `HAC-Anchor`, `HAC-Since`, `HAC-Reason` |
| `maintenance_off` | NOTICE | `HAC-Anchor`, `HAC-Tenure-Reset` |
| `maintenance_reinit` | NOTICE | `HAC-Anchor`, `HAC-Reinit-Count`, `HAC-Prev-UUID`, `HAC-Prev-Host`, `HAC-Local-UUID` |
| `maintenance_rejected` | CRIT / WARNING / ERROR | `HAC-Reason`, `HAC-Anchor-UUID`, `HAC-Local-UUID`, `HAC-Action` |
| `recovery_from` | NOTICE | `HAC-Action`, `HAC-From`, `HAC-Mode`, `HAC-Until`, `HAC-Role`, `HAC-Direction` |
| `recoverys_from` | NOTICE | `HAC-Action`, `HAC-From`, `HAC-Count` |
| `recovery_finish` | NOTICE | `HAC-From`, `HAC-Mode`, `HAC-Duration-Ms`, `HAC-Recovered` |
| `redistribution` | NOTICE | `HAC-Target-UUID`, `HAC-Mode`, `HAC-Quota`, `HAC-Total`, `HAC-Unallocated`, `HAC-Candidates`, `HAC-Assignment` |
| `rejoin` | NOTICE | `HAC-Action`, `HAC-From` |
| `state_action` | NOTICE | `HAC-Target-State`, `HAC-Action`, `HAC-Profile`, `HAC-Result`, `HAC-Timeout-Ms` |

Зарезервированы (заголовков не порождают; подписка возможна заранее):
`takeover_start`/`takeover_done`/`takeover_fail`, `node_dead`, `garbage`,
`safe_mode`, `quarantine`.

Значения одноимённых заголовков:

| Заголовок | Значения |
|---|---|
| `HAC-Action` | `drift-start`\|`exceeded` (skew); `declare`\|`finish` (recovery_from); `declare`\|`withdraw` (recoverys_from); `up`\|`down` (subsystem); `SAFE_MODE`\|`ignored`\|`refused` (maintenance_rejected); `wait-single`\|`wait-multi`\|`settle`\|`active` (rejoin); `start`\|`stop`\|`restart`\|`rescan`\|`pause`\|`resume` (state_action) |
| `HAC-Mode` | `single`\|`multi` |
| `HAC-Result` | `ok`\|`up`\|`down`\|`failed`\|`timeout`\|`error` |
| `HAC-Threshold-Pct` | `50`\|`100` |
| `HAC-Direction` | `local-ahead`\|`local-behind` (skew); `out` (recovery_from) |
| `HAC-Subsystem` | `group`\|`proxy` |
| `HAC-Reason` | `load-failed`\|`reload-failed` (config_error); `identity-mismatch`\|`foreign-group`\|`unreadable`\|`not-member`\|`no-anchor` (maintenance_rejected) |
| `HAC-Clock` | `system` |
| `HAC-Session-Interval` / `HAC-Setid` / `HAC-Interval` | для `subsystem`: `HAC-Subsystem=group` / `proxy` соответственно |

Замечания:

- `node_dead` зарезервирован: после переноса FD в libdhac модуль его не
  отстреливает — смерть узла видна в `status` (`fd ... DEAD`) и через
  `state_change`/маркеры переноса.
- `quarantine` зарезервирован: переход в `QUARANTINE` наблюдаем через
  `state_change`.
- `HAC-Switchs-UUID` и `HAC-Node-UUID` совпадают на корректно
  идентифицированном узле; первый читается из ядра в момент события, второй —
  кэш модуля.
- `HAC-Epoch`/`HAC-Tenure` — часть общего конверта (см. выше), а не
  «специфичные» для `state_change`/`role_changed`.
- `recovery_*` несут только идентификаторы/факт (uuid, режим, длительность) —
  количеств восстановленного на проводе нет (перенос исполняет
  `mod_handoff_takeover`).

---

## 10. Диагностика

| Что | Как |
|---|---|
| Состояние/карта | `handoff_cluster status` / `status json` |
| Пульсы на проводе | `handoff_cluster debug raw` (decode через публичный кодек libdhac) |
| Якоря | `maintenance status`, `quarantine status` |
| Смешанные версии | `handoff_cluster version` на всех узлах |
| Часы | `status` секция `clocks:` (заполняется до skew-проверки, видна и при полном отбросе) |
| Причины отбраковки | `status` секция `rejects:` (`hmac_fail`, `stale_ts`, `unknown_node`, `ip_mismatch`, …) |
| Логи ядра | `[CRIT] Duplicate UUID!` — не погашен локальный дубль (модуль сессий) |

Типовые проблемы:

| Симптом | Причина | Решение |
|---|---|---|
| `quorum=lost`, роли замерли | раздел сети / меньше большинства | восстановить связность; меньшинство безопасно |
| `hmac_fail` растёт | другой `security.key` на узле | выровнять ключ на всех узлах |
| `stale_ts` растёт | дрейф часов > `skew-bound` | chrony + `makestep`; power-cycle при сильном дрейфе |
| узел не входит в карту, `last_seen` растёт | односторонняя связность / неверный `node-ip` | проверить `node-ip` в `<member>` (в `status` виден `ip_mismatch`) |
| `[never seen]` у члена | узел не поднят / опечатка в `<member>` | проверить конфиг/запуск |
| `IDENTITY MISMATCH` | якорь чужой личности (клон/переустановка) | `maintenance reinit` |

---

## 11. Ограничения

| Ограничение | Значение | Обход |
|---|---|---|
| `HC_MAX_NODES` | 64 (v3) | при >64 — поднять лимит или `ver=4` |
| Перенос сессий | вне этого модуля | `mod_handoff_takeover` |
| Политика отклонения при нехватке ёмкости | hooks платформы | — |
| VIP/IP-takeover, управление NIC | исключены (root) | внешняя балансировка на платформе |
| Смена транспорта через `reload` | не применяется (`interface`/`port`/`mode`/`multicast-address`/`group`) | `unload`+`load` |
| Смешанный v2/v3 | роли замирают (`legacy_v2`) | обновлять все узлы одновременно |

---

## 12. Проверено на стенде

Стенд: 8 VM под KVM, `mode="unicast"`, `enp0s3`, `desired-masters=6`,
`min-slaves=2`, quorum 5.

| Сценарий | Ожидание | Факт |
|---|---|---|
| Поэтапный старт 8 узлов | 6M+2S, единый `epoch`/`assignment_hash` | ✔ |
| Отказ 1 MASTER | 6M+1S, повышение следующего по очереди | ✔ |
| Возврат узла | SLAVE в хвост, работающий MASTER не понижается | ✔ |
| Отказ 2 / 3 MASTER | 6M+0S / 5M+0S (деградация) | ✔ |
| Быстрый рестарт MASTER | `tenure` сохранён, роль не меняется | ✔ |
| HMAC-негатив | `hmac_fail` растёт, чужой узел изолирован | ✔ |
| Расширение состава (`+node09`, `desired-masters=7`, `reload`) | один SLAVE повышается → 7M+1S, `epoch`+1 | ✔ |
| Битый XML + `reload` | отказ с номером строки, прежний конфиг сохранён | ✔ |

Полный регресс и незакрытые пункты — §20 спецификации; unit-тесты ядра —
`libdhac/tests/test_cluster_sim.c` (`make check`, 4/4).

---

## 13. Лицензия и автор

**Лицензия**: Mozilla Public License 2.0.

**Автор**: Filippov Anatoliy <error.email@mail.ru>

Модуль происходит от FreeSWITCH (FreeSWITCH Modular Media Switching Software
Library / Soft-Switch Application) и использует его API (сокеты, `switch_core_*`,
ESL), но не содержит кода других модулей. Кластерное ядро вынесено в
standalone-библиотеку `libdhac` (MPL 2.0).
