# mod_handoff_cluster

**🌐 [English](README.md) | [Русский](README_ru.md)**

High-availability cluster core for a group of identical FreeSWITCH nodes
(**RAID-6** model): deterministic role assignment with no leader election,
membership/quorum, fencing, node maintenance and quarantine, and session
transfer markers. The module is a **host shell**: the core itself (v3 wire
codec, crypto, water-filling, failure detector, handshake, roles, markers)
lives in the standalone **libdhac** library (`DHAC_1.0`).

- Version: `1.1.0` (protocol `v3`)
- Sibling module: `mod_handoff_takeover` (session transfer executor)
- Core: `libdhac` (Deterministic High Availability Cluster)
- Full specification: [`mod_handoff_cluster_spec.md`](../../../../promts/HANDOFF/mod_handoff_cluster_spec.md)

---

## 1. What the module does

The module is responsible for **orchestration only**: who is MASTER, who is
SLAVE, who is alive, which role map has been acknowledged by a majority, and
which nodes are told to transfer sessions. The sessions themselves are moved
by `mod_handoff_takeover` through the stock sofia recovery (`track_calls`).

| Operation | Command | Result |
|---|---|---|
| Cluster state | `status [json]` | role map, peers, clocks, counters, membership |
| Version/protocol | `version` | `HC_VERSION`, `proto=v3`, `node_id` |
| Maintenance | `maintenance status\|on [reason]\|off\|reinit [reason]` | park the node (anchor, slot freed) |
| Quarantine | `quarantine status\|on [reason]\|off` | node stays in the map but never votes |
| Core clock sync | `sync_clock` / `sync_clock_when_idle` | `fsctl` through the pulse |
| Debug | `debug raw\|off` | dump every pulse on the wire |
| Reload config | `reload` | atomically apply `handoff_cluster.conf.xml` |

### 1.1. Node lifecycle

```mermaid
stateDiagram-v2
    direction TB
    [*] --> BOOT
    BOOT --> STARTING : profiles standby, JOIN loop
    STARTING --> SAFE_MODE : config/identity/skew
    STARTING --> PROPOSED : view collected
    PROPOSED --> MASTER : majority ACK, role = MASTER
    PROPOSED --> SLAVE : majority ACK, role = SLAVE
    MASTER --> SLAVE : deterministic demote (node return)
    SLAVE --> MASTER : confirmed takeover (MASTER failure)
    MASTER --> MAINTENANCE : operator
    SLAVE --> MAINTENANCE : operator
    MAINTENANCE --> SLAVE : manual release (queue tail)
    MASTER --> QUARANTINE : crash-loop / operator
    SLAVE --> QUARANTINE : operator
    QUARANTINE --> SLAVE : manual release
    SAFE_MODE --> STARTING : cause resolved
```

### 1.2. RAID-6 model

- `desired-masters` — target number of **Master** nodes (carry load);
- `min-slaves` — minimum warm standby **Slave** reserve (health/validation,
  does not affect role assignment: roles are computed as
  `masters = min(desired-masters, alive)`);
- roles are **not bound** to specific nodes: any Slave can take over the load
  of any failed Master;
- `redistribute-threshold` — transfer threshold for a failed node's sessions
  (§8).

The numbers "6 Master + 2 Slave" below are a **reference example**
(`desired-masters="6" min-slaves="2"`, quorum 5), not protocol constants.

### 1.3. Deterministic role map (tenure)

Role order is set by **join time into the cluster** (`tenure` = admission
epoch), not by `switchs_uuid`:

1. the map is built from `(uuid, tenure)` pairs, sorted by `(tenure, uuid)`;
   the first `min(desired-masters, alive)` are MASTER, the rest are SLAVE;
2. **a returning node goes to the tail** (`tenure = epoch + 1`): a running
   Master is never preempted, so there is nothing to transfer;
3. **a fast restart keeps its place** (if the node was not declared DEAD):
   rolling upgrade with no role reshuffle;
4. `tenure` is part of `assignment_hash`, but **not** of `view_hash`
   (the latter identifies the view membership).

Each node computes its own role from its own view (`self ∪ alive peers`);
peers never assign roles. A map is committed only with a strict majority ACK
(`members/2 + 1` from the **config**).

### 1.4. Migration to libdhac

The cluster core was moved into the standalone **libdhac** library (ABI
`DHAC_1.0`, context API with inversion of control). The module owns only the
sockets and drives the engine via `dhac_engine_on_packet()` /
`dhac_engine_tick()`; engine events are delivered through an async queue (ESL,
state-actions and takeover launch run outside the engine lock).

| Stage | What was done |
|---|---|
| 5a | link `-ldhac`; shadow context and `CFG_HASH` cross-check |
| 5b-1 | dual-run/observe: live context, cross-decode of wire bytes |
| 5b-2 | **libdhac authoritative**: transport = recv + tick (50 ms); mirror of state and peer cache |
| 5c | `on_event` → async queue (ESL/state-actions/takeover outside the engine lock) |

Removed from the build: `hc_pulse.c`, `hc_crypto.c`, `hc_waterfill.c`,
`hc_membership.c`, `hc_handshake.c`, `hc_roles.c`, `hc_markers.c`. Stand
requirement: the installed `libdhac1` package (with `dhac_ctx_get_peers()`).

---

## 2. Requirements

### 2.1. libdhac

The cluster core. Built and shipped as a separate `libdhac1` package
(`libdhac-dev` for headers). The module links with `-ldhac`; the include path
is set via `HANDOFF_LIBDHAC` (default in `build.sh` is
`/home/error/tmp/libdhac`, package build uses `/usr`). Without the library the
module still builds, but without `-ldhac` (the `.so` will have an
`undefined symbol`).

### 2.2. Global variable `$${switchs_uuid}`

Stable node identity in the cluster; provided by the OmniPBX platform
(`${_switchs_uuid}` in the config, resolved before FS starts). The 32-bit wire
`node_id` is derived from it: the top 4 bytes of `SHA-256` of the
**normalized** uuid (no `-`, lower case). An opaque id (`node01`) is accepted
with a WARNING (stand compatibility).

### 2.3. Group HMAC key

`<security key="..."/>` — at least 32 bytes of entropy, **one** per group,
unique per group, stored only in platform secrets (Vault/KMS/`.env`), not in
git. Derived key: `SHA256(security.key || "|" || group_name)`; 16-byte
truncation on the wire. Empty `key` = HMAC off (debug only, WARNING).

### 2.4. Transport and `node-ip`

- `mode="multicast"` (default) — pulse into the multicast group + unicast probes;
- `mode="unicast"` — unicast gossip only, over the `member node-ip` list
  (environments without multicast: VMware NAT, some KVM setups, cloud);
- the pulse address is the **own** `<member>` `node-ip` (socket bind address),
  not the interface's primary address; it must belong to `interface`, otherwise
  transport does not start (SAFE_MODE + `config_error`).

### 2.5. NTP/chrony

Liveness is measured with the receiver's **monotonic** clock, so clock drift
does not cause false failures. The pulse `ts` (system `CLOCK_REALTIME`) only
rejects stale/replay: `|Δ| > skew-bound` (2 s) → drop. Deploy requirement:
NTP/chrony, skew ≤ 500 ms.

### 2.6. Shared group DB

A HA DB is required (Galera/Patroni / Tarantool multi-master via
`mod_tarantool`): it holds the `recovery` rows (written by sofia `track_calls`)
that `mod_handoff_takeover` relies on. The cluster core itself does not depend
on the DB: membership/quorum/roles live in module memory; the DB holds only
best-effort mirrors and recovery data. A DB outage does **not** cause false
node failures.

### 2.7. `mod_handoff_takeover`

The transfer executor. The core publishes markers (`recovery_from` /
`recoverys_from`) and invokes `handoff_takeover takeover <uuid> [quota]`
asynchronously (`bgapi`), subscribing to `handoff_takeover::takeover_start` /
`::takeover_done`. The load order of the two modules does not matter.

---

## 3. Module layout

| File | Purpose |
|---|---|
| `mod_handoff_cluster.c/.h` | `SWITCH_MODULE_DEFINITION`, load/shutdown/runtime, API registration, globals, `HC_VERSION`, states, events |
| `hc_config.c` | `handoff_cluster.conf.xml` parser (own strict XML scanner), `CFG_HASH`, group members |
| `hc_dhac.c/.h` | **libdhac bridge**: config mapping, I/O callbacks (send/recv/tick), state and peer-cache mirror, shims, quarantine/failover forwarding, `debug raw` |
| `hc_transport.c` | thin I/O: sockets (cluster + observer), recv/tick threads, peer/clock dumps |
| `hc_api.c` | API commands `help`/`version`/`status`/`debug`/`sync_clock*`/`reload` |
| `hc_maint.c` | maintenance anchor (`handoff_cluster.maintenance`) + `maintenance` API |
| `hc_quarantine.c` | quarantine anchor (`handoff_cluster.quarantine`) + `quarantine` API |
| `hc_events.c` | `handoff_cluster::*` ESL events, common envelope |
| `hc_takeover.c` | formulaV2 quota, `hc_dead_master[]` table, async `handoff_takeover` launch, `takeover_*` subscription |
| `hc_state_action.c` | state-actions: core-gate `fsctl pause/resume` + per-profile `sofia profile <name> <op>` |
| `hc_pulse.h` | **v3 wire types only** (the codec now lives in libdhac) |
| `conf/handoff_cluster.conf.xml` | group configuration (the platform is the source of truth) |
| `build.sh` | pre-make helper (LOCAL_OBJS) + `--syntax-only` |

---

## 4. Build and install

```bash
# from the FreeSWITCH source root
./src/mod/omnipbx/mod_handoff_cluster/build.sh
make mod_handoff_cluster
make mod_handoff_cluster-install

# fast syntax check without configure (system FS headers)
./src/mod/omnipbx/mod_handoff_cluster/build.sh --syntax-only
```

`build.sh` is required: `modmake.rules` links only `mod_handoff_cluster.c`, so
the helper sources (`hc_*.c`) reach the `.so` only through the generated
`LOCAL_OBJS`. Without it — `undefined symbol` at `dlopen`. `build.sh` also wires
the libdhac include/link path (`HANDOFF_LIBDHAC`, default
`/home/error/tmp/libdhac`).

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

| Command | Purpose |
|---|---|
| `help` | command list + role-model reminder (the map is computed locally, peers never assign roles) |
| `version` | `+OK version=1.1.0 proto=v3 group=... node_id=...` — cheap poll to spot mixed versions during a rolling upgrade |
| `status [json]` | cluster state: map, peers, clocks, membership, counters (§5.2) |
| `debug raw\|off` | `raw` also dumps every outgoing `PULSE`/`PROXY_STATE` via the public libdhac codec (what a peer will actually parse) |
| `maintenance ...` | park the node (§7.3) |
| `quarantine ...` | quarantine the node (§7.4) |
| `sync_clock*` | `fsctl` command through the pulse (§6.3) |
| `reload` | re-read the configuration file without breaking membership |

### 5.1. Examples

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

### 5.2. `status` output blocks

| Block | Fields |
|---|---|
| Group line | `group`, `version`, `proto`, `node_id`, `cfg_hash`, `state`, `epoch`, `alive=N/M`, `quorum`, `dead` |
| Map | `assignment_hash`, `desired-masters`, `min-slaves`, `threshold` |
| Config | `config: path=... mtime=... size=... xml_synced=...` |
| Local node | `me: switchs_uuid ... tenure ... debug ... iface_ip ... source` (`self-node-ip`\|`override`) |
| Maintenance | `maintenance:` (`off`/`on`/`ignored`/`IDENTITY MISMATCH`) |
| Quarantine | `quarantine:` (anchor, reason) |
| Rejoin gate | `rejoin: state=... elapsed=...` |
| Members | `member <uuid> node_id <ip> <hostname> [never seen]` |
| Transport | `transport: iface ip mode multicast started packets_sent packets_recv dup garbage hmac_fail` |
| Rejects | `rejects: short magic ver group unknown_node stale_ts tlv critical_tlv legacy_v2 ip_mismatch` |
| SESSIONS | `sessions: interval count limit age` |
| Proxy | `proxy: enabled port setid started sent` |
| Publish | `publish: last_pulse last_probe` |
| Handshake | `handshake: hs_state view_count acks maint view_hash assignment ack committed` |
| Peers | `peers:` lines `uuid node_id ip hostname role epoch tenure hs ack last_seen skew load:idle/sessions/limit` |
| FD | `fd <uuid> <ALIVE\|SUSPECT\|FLAPPING\|DEAD> role=... last_seen=... probes_left=... flaps=...` |
| Clocks | `clocks:` per-member `pulse_ts -> local_ts`, `skew`, `state (ok/drift/exceeded)`, `stale` |
| state-actions | `state-actions: profiles managed timeout` + per-profile `state=op ... status` |

The full field reference (with real output examples) is in §13.3.1 of the
specification.

---

## 6. Configuration

File: `conf/autoload_configs/handoff_cluster.conf.xml`. Read **directly from
disk** (`switch_xml_parse_file` into a private tree), not via
`switch_xml_open_cfg` — the file is the source of truth; `reloadxml` is not
needed for this module (after a successful `reload` the module itself calls
`switch_xml_reload()`).

### 6.1. Schema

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
    <!-- ... remaining members -->
  </group>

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
    <profile name="external"/>   <!-- no <role> -> not managed -->
  </state-actions>

  <security key="${_handoff_key}" key-gen="1"
            fd-params-in-key="false"
            claim-lease-timeout="30000"
            claim-batch-size="10"
            claim-max-retries="3"/>
</configuration>
```

- the configuration source is the OmniPBX platform; `${...}` substitutions are
  resolved **before** being handed to FS;
- the actually-read path and `mtime` are written to the log and `status`;
- before parsing, the file is checked by an **own strict scanner**
  (`hc_xml_check()`): an unterminated attribute quote yields
  `-ERR configuration reload failed: line N: ...` instead of a silent no-op;
- a broken/incomplete config is **not applied** — the previous one stays (the
  node does not "go mute").

### 6.2. state-actions

Actions on a node state change (single entry point `hc_hs_set_state()`):

- **Global core-gate** (always): `target=MASTER` → `fsctl resume` at the **end**
  of the run; any other → `fsctl pause` at the **start** (no new sessions,
  existing ones keep running). At runtime start (`state != MASTER`) — `fsctl pause`.
- **Per-profile actions** — only for `MASTER`/`SLAVE`/`MAINTENANCE` and only for
  managed profiles: `sofia profile <name> <op>`, `op ∈ start|stop|restart|rescan`.
  Confirmation is event-based (`PUBLISH`→`up`, `UNPUBLISH`→`down`,
  `FAILURE`→`failed`), otherwise `default-timeout-ms`.
- A profile with `<role>` **must** define the full set
  `MASTER`/`SLAVE`/`MAINTENANCE`, otherwise `config_error` and the whole config
  is rejected. A profile without `<role>` is declared but not managed.
- The section is **not** part of `CFG_HASH` (a node-local resource).

### 6.3. FreeSWITCH core clock sync

The FS core clock can lag behind the system clock. Cluster decisions do not
depend on it (liveness uses the monotonic clock), but the core timer affects RTP
timing. The command travels through the pulse: the initiator puts `cmd` into its
pulse, receivers execute locally and do **not** relay; dedup by `cmd_id`, loop
closure via `last_cmd_executed`. API: `sync_clock`, `sync_clock_when_idle`.

---

## 7. Model: roles, quorum, maintenance, quarantine

### 7.1. Membership / Quorum / failure detector

- **Membership** — "I am alive" pulse + in-memory registry.
- **Quorum** — distinct `node_uuid` in the FD window; `quorum_ok` =
  `alive ≥ members/2 + 1` (from the config). A minority does not commit
  decisions, running sessions continue.
- **Failure detector** — 250 ms tick: no pulse longer than `failure-threshold` →
  `SUSPECT` → `probe_count` unicast probes at `probe_interval` → if silent,
  `DEAD` (`node_dead` event); any pulse/probe reply returns to `ALIVE`.
  ICMP/ARP are not evidence (a process crash does not bring the network stack
  down).
- **FLAPPING** — per-peer: ≥ `anti-flapping-threshold` `ALIVE→SUSPECT`
  transitions in the `anti-flapping` window → the peer is held out of
  `view`/`tenure` for `flapping-hold`. There is no global role-change gate;
  promotion happens on `SUSPECT`, and a local 5 s guard only prevents a repeated
  promotion.
- **DECLARED_HUNG** — the module is silent but the FS core is alive (ESL
  responds): automatic takeover is forbidden until an operator decides.
- A config member that never sent a single packet since load is diagnosed with
  a `[never seen]` marker in `status` and a one-time WARNING (it still counts
  toward the quorum denominator).

### 7.2. Cluster formation handshake

Majority two-phase commit **without a DB**: JOIN_REQUEST → JOIN_REPLY →
ASSIGNMENT_PROPOSAL → RESULT. Vote: a node ACKs **only one** `assignment_hash`
per epoch. The view is `{self} ∪ {alive peers}` as `(uuid, tenure)` pairs; the
**view is never borrowed from peers** (otherwise a dead member gets latched
forever). Commit happens with a strict majority ACK; two different
`assignment_hash` values cannot both reach a majority (ACK sets intersect).

`epoch` is a **cluster fencing token**: with the same `assignment_hash` it is
identical on all nodes; it grows only when the MASTER set changes (a SLAVE
entering/leaving changes `assignment_hash` without growing epoch).
`STATE_REQ`/`STATE_REP` carry the tenure vector for a node without a place
(`tenure == 0`).

### 7.3. MAINTENANCE as a map input and anchor

Roles are not assigned by peers — each node computes the map itself. So
`MAINTENANCE` is an **input**: a parked node is excluded from the Master-slot
count (its `tenure` is not part of `assignment_hash`, it occupies no slot).
Transitions (`desired-masters=6`):

| Alive | park | MASTERs | Result | epoch |
|---|---|---|---|---|
| 8 (6M+2S) | SLAVE | 6 | 6M+1S + 1 MAINT | no growth |
| 8 (6M+2S) | MASTER | 6 | 6M+1S + 1 MAINT (7th promoted) | **+1** |
| 7 (6M+1S) | SLAVE | 6 | 6M+0S + 1 MAINT | no growth |
| 6 (6M+0S) | MASTER | 5 | 5M+0S + 1 MAINT | **+1** |

Quorum is unchanged (a parked node still pulses and votes); anti-flapping is not
applied to MAINTENANCE transitions (an operator decision). A parked MASTER does
not move its own calls — survivors, seeing `role=MAINTENANCE`, start the
transfer exactly as for DEAD (§8).

**Maintenance anchor** — the only thing the module writes to disk:
`$storage_dir/handoff_cluster.maintenance` (`magic=hc-maint / version=1`,
group/uuid/hostname/since/reason + reinit history). Atomic write
(`tmp` + `fsync` + `rename` + dir `fsync`), order is always "file first, then
state". The role map is **never** written to the file (it is derived from
pulses).

API: `maintenance status|on [reason]|off|reinit [reason]`. Load-time decision
matrix: no file / foreign `group` → ignore + WARNING; anchor `switchs_uuid` ≠
local → **CRIT + SAFE_MODE**, anchor kept (clone/reinstall), resolution is
`maintenance reinit`.

### 7.4. QUARANTINE

The node stays **visible in the map** (`uuid:QUARANTINE:0;`, occupies no slot)
but **never votes** — libdhac excludes it from the handshake ACKs. Priority
**QUAR > MAINT**; anchors are separate files (`handoff_cluster.quarantine`).
API: `quarantine status|on [reason]|off`. Manual release only via a separate
command.

---

## 8. Session transfer: Case A/B and markers

The model is agreed and implemented in libdhac (`dhac_formula_quota()`); the
launch is in `hc_takeover.c`.

- **Case A** — the slot is covered by a promoted SLAVE
  (`alive MASTERs ≥ desired-masters`): the whole slot is taken by the
  **promoted MASTER** (max tenure; chosen by tenure, **not** by load).
  Deterministic, race-free; everyone else has `quota_self = 0`. The command
  `takeover <dead_uuid>` with no quota = 100%. Marker `RECOVERY_FROM` (single).
- **Case B** — no free SLAVE: `redistribute-threshold` takes **priority** over
  formulaV2 and is counted **relative to self** — if
  `R·100 < threshold · self.safe_capacity` the node takes the whole slot
  (`quota_self = R`, multi); otherwise water-filling across the fleet. Each
  MASTER decides independently; the race is resolved by a self-guarding claim
  (`switchs_uuid = source` in `mod_handoff_takeover`: "first to grab serves").
  Marker `RECOVERYS_FROM` (multi).

Markers are carried in every pulse while active (tolerance to 1 % packet loss
beats saving 8–30 bytes). The type (`single`/`multi`) comes from
`redist.single`; `RECOVERY_FINISH` is published for 1–2 pulses on single
completion, for multi — withdraw. The `takeover-ttl` fuse clears "started but
hung" and "never started" (a manual `handoff_takeover takeover` publishes no
marker).

Node return: the `WAIT_FINISH` gate → `SETTLE` → `ACTIVE_SLAVE`; the exit
criterion depends on the marker shape (single — on `recovery_finish` from the
announcer; multi — on the own uuid disappearing from every live
`recoverys_from`). Cooldowns: `rejoin-master-cooldown-wait` (10 s),
`rejoin-master-cooldown` (300 s), `rejoin-finish-timeout` (60 s). Invariant R1:
the first entry is always SLAVE.

---

## 9. ESL events

All events are `CUSTOM` with `handoff_cluster::*` subclasses, reserved **before**
the configuration is read. Common envelope (captured after `hc_globals` is
updated):

`HAC-Node-UUID`, `HAC-Switchs-UUID`, `HAC-Node-Name`, `HAC-Group`, `HAC-State`,
`HAC-Node-Id`, `HAC-Epoch`, `HAC-Tenure`, `HAC-Seq`, `HAC-Ts`.

| Subclass | When | Level |
|---|---|---|
| `debug_changed` | `debug raw\|off` | INFO |
| `state_change` | any state transition | NOTICE |
| `role_changed` | role change on map commit | NOTICE |
| `skew` | every pulse in the drift zone (50 %/100 %) | WARNING / CRIT |
| `config_error` / `config_loaded` | load/reload failure/success | ERROR / INFO |
| `subsystem` | transport start/stop (`group`/`proxy`) | INFO |
| `maintenance_on` / `_off` / `_reinit` / `_rejected` | anchor lifecycle | NOTICE / CRIT |
| `recovery_from` / `recoverys_from` / `recovery_finish` | transfer markers | NOTICE |
| `redistribution` | formulaV2 quota computation | NOTICE |
| `rejoin` | return gate (`wait-single`/`wait-multi`/`settle`/`active`) | NOTICE |
| `state_action` | state-actions step | NOTICE |

Reserved (subscription possible in advance, but no events are fired yet):
`takeover_start`/`takeover_done`/`takeover_fail`, `node_dead`, `garbage`,
`safe_mode`, `quarantine`. A transition into `QUARANTINE` is observable via
`state_change`.

Subscription (ESL):

```
event plain CUSTOM handoff_cluster::state_change
event plain CUSTOM handoff_cluster::role_changed
event plain CUSTOM handoff_cluster::node_dead
event plain CUSTOM handoff_cluster::recovery_from
event plain CUSTOM handoff_cluster::recoverys_from
event plain CUSTOM handoff_cluster::maintenance_on
```

Rules: an event fires **after** `hc_globals` is updated; **never** under
`peers_lock` (a handler may call `status` and take the same mutex).

### 9.1. Event and header matrix

A map for installers and ESL consumers: which headers each
`handoff_cluster::*` event carries. The cluster has far more subclasses than
`mod_handoff_takeover`, so the matrix is oriented "event → headers" (a
transposition of the §5.5.7 matrix of the sibling module).

The **common envelope** is present in **every** event (captured after
`hc_globals` is updated): `HAC-Node-UUID`, `HAC-Switchs-UUID`, `HAC-Node-Name`,
`HAC-Group`, `HAC-State`, `HAC-Node-Id`, `HAC-Epoch`, `HAC-Tenure`, `HAC-Seq`,
`HAC-Ts`.

Active subclasses:

| Subclass | Level | Specific headers |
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

Reserved (carry no specific headers; subscription is possible in advance):
`takeover_start`/`takeover_done`/`takeover_fail`, `node_dead`, `garbage`,
`safe_mode`, `quarantine`.

Values of the shared headers:

| Header | Values |
|---|---|
| `HAC-Action` | `drift-start`\|`exceeded` (skew); `declare`\|`finish` (recovery_from); `declare`\|`withdraw` (recoverys_from); `up`\|`down` (subsystem); `SAFE_MODE`\|`ignored`\|`refused` (maintenance_rejected); `wait-single`\|`wait-multi`\|`settle`\|`active` (rejoin); `start`\|`stop`\|`restart`\|`rescan`\|`pause`\|`resume` (state_action) |
| `HAC-Mode` | `single`\|`multi` |
| `HAC-Result` | `ok`\|`up`\|`down`\|`failed`\|`timeout`\|`error` |
| `HAC-Threshold-Pct` | `50`\|`100` |
| `HAC-Direction` | `local-ahead`\|`local-behind` (skew); `out` (recovery_from) |
| `HAC-Subsystem` | `group`\|`proxy` |
| `HAC-Reason` | `load-failed`\|`reload-failed` (config_error); `identity-mismatch`\|`foreign-group`\|`unreadable`\|`not-member`\|`no-anchor` (maintenance_rejected) |
| `HAC-Clock` | `system` |
| `HAC-Session-Interval` / `HAC-Setid` / `HAC-Interval` | for `subsystem`: `HAC-Subsystem=group` / `proxy` respectively |

Notes:

- `node_dead` is reserved: after the FD moved into libdhac the module does not
  fire it — a node death is visible in `status` (`fd ... DEAD`) and through
  `state_change`/transfer markers.
- `quarantine` is reserved: a transition into `QUARANTINE` is observable via
  `state_change`.
- `HAC-Switchs-UUID` and `HAC-Node-UUID` are equal on a correctly identified
  node; the former is read from the core at event time, the latter is the module
  cache.
- `HAC-Epoch`/`HAC-Tenure` are part of the common envelope (see above), not
  "specific" to `state_change`/`role_changed`.
- `recovery_*` carry only identifiers/the fact (uuid, mode, duration) — there are
  no recovered counts on the wire (the transfer is performed by
  `mod_handoff_takeover`).

---

## 10. Diagnostics

| What | How |
|---|---|
| State/map | `handoff_cluster status` / `status json` |
| Pulses on the wire | `handoff_cluster debug raw` (decode via the public libdhac codec) |
| Anchors | `maintenance status`, `quarantine status` |
| Mixed versions | `handoff_cluster version` on every node |
| Clocks | `status` `clocks:` section (filled before the skew check, visible even on a full drop) |
| Reject reasons | `status` `rejects:` section (`hmac_fail`, `stale_ts`, `unknown_node`, `ip_mismatch`, …) |
| Core logs | `[CRIT] Duplicate UUID!` — local ghost not purged (session module) |

Common problems:

| Symptom | Cause | Fix |
|---|---|---|
| `quorum=lost`, roles frozen | network partition / below majority | restore connectivity; the minority is safe |
| `hmac_fail` grows | a different `security.key` on a node | align the key on all nodes |
| `stale_ts` grows | clock drift > `skew-bound` | chrony + `makestep`; power-cycle on heavy drift |
| node never joins the map, `last_seen` grows | one-way connectivity / wrong `node-ip` | check the `<member>` `node-ip` (`ip_mismatch` is visible in `status`) |
| `[never seen]` on a member | node not up / typo in `<member>` | check config/startup |
| `IDENTITY MISMATCH` | anchor belongs to another identity (clone/reinstall) | `maintenance reinit` |

---

## 11. Limitations

| Limitation | Value | Workaround |
|---|---|---|
| `HC_MAX_NODES` | 64 (v3) | above 64 — raise the limit or `ver=4` |
| Session transfer | outside this module | `mod_handoff_takeover` |
| Call-rejection policy on capacity shortage | platform hooks | — |
| VIP/IP-takeover, NIC management | excluded (root) | external balancing on the platform |
| Transport change via `reload` | not applied (`interface`/`port`/`mode`/`multicast-address`/`group`) | `unload`+`load` |
| Mixed v2/v3 | roles freeze (`legacy_v2`) | upgrade all nodes at once |

---

## 12. Verified on the stand

Stand: 8 KVM VMs, `mode="unicast"`, `enp0s3`, `desired-masters=6`,
`min-slaves=2`, quorum 5.

| Scenario | Expected | Actual |
|---|---|---|
| Staged start of 8 nodes | 6M+2S, single `epoch`/`assignment_hash` | ✔ |
| Failure of 1 MASTER | 6M+1S, next in queue promoted | ✔ |
| Node return | SLAVE at the tail, running MASTER not demoted | ✔ |
| Failure of 2 / 3 MASTERs | 6M+0S / 5M+0S (degradation) | ✔ |
| Fast restart of a MASTER | `tenure` kept, role unchanged | ✔ |
| HMAC negative | `hmac_fail` grows, foreign node isolated | ✔ |
| Group growth (`+node09`, `desired-masters=7`, `reload`) | one SLAVE promoted → 7M+1S, `epoch`+1 | ✔ |
| Broken XML + `reload` | rejected with a line number, previous config kept | ✔ |

The full regression and open items are in §20 of the specification; core unit
tests are in `libdhac/tests/test_cluster_sim.c` (`make check`, 4/4).

---

## 13. License and author

**License**: Mozilla Public License 2.0.

**Author**: Filippov Anatoliy <error.email@mail.ru>

The module derives from FreeSWITCH (FreeSWITCH Modular Media Switching Software
Library / Soft-Switch Application) and uses its API (sockets, `switch_core_*`,
ESL), but contains no code from other modules. The cluster core is moved into
the standalone `libdhac` library (MPL 2.0).
