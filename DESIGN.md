# Design — SOVD OTA Update: Atomic OTA & Self-Healing Agent

This document explains **what** the system does, **how** it is built and **why**
each design decision was made. To build, run or try the project, see
[README.md](README.md); its §4 is a step-by-step tutorial.

| | |
|---|---|
| **Category** | Automotive & Mobility |
| **QNX version** | QNX SDP 8.0 (QNX Everywhere licence) |
| **Targets** | QEMU x86_64 (verified), aarch64 (builds, not yet run) |
| **Standards** | ASAM SOVD 1.0 / ISO 17978 for the API; UNECE R156 as context for software updates (sources in §13) |

## Contents

1. [Overview](#1-overview) — problem, requirements, why QNX, key terms
2. [Scope](#2-scope)
3. [Architecture](#3-architecture) — processes, apps, hot swap, state handover
4. [Update lifecycle](#4-update-lifecycle) — states, A/B slots, prepare, execute, commit, rollback, recovery
5. [Supervision and self-healing](#5-supervision-and-self-healing)
6. [SOVD API](#6-sovd-api) — resources, errors, fault codes
7. [Security](#7-security) — threat model, malicious update, package format
8. [QNX technology map](#8-qnx-technology-map)
9. [Verification](#9-verification)
10. [Demo script](#10-demo-script--3-minutes)
11. [Status and roadmap](#11-status-and-roadmap)
12. [Risks and assumptions](#12-risks-and-assumptions)
13. [Public references](#13-public-references)

---

## 1. Overview

### 1.1 Problem

A central vehicle computer (HPC or zonal controller) hosts many software
functions of very different criticality — braking, driver assistance, battery
management, comfort climate control. Updating one of them over the air must not put the others,
or the vehicle, at risk. Every update must therefore meet seven requirements:

| # | Requirement | How this design meets it |
|---|---|---|
| R1 | **Atomic** — a function runs either the complete old or the complete new version, also across power loss | A/B slots; a single atomic `rename()` of the commit pointer (§4.2) |
| R2 | **Safe** — critical functions update only in a safe vehicle state | Criticality-based policy evaluated against live `vcu` data, re-checked during the trial (§4.3) |
| R3 | **Isolated** — a faulty update of one function never disturbs the others | One process per function and version (separate address spaces), own priority, CPU and uid (§3) |
| R4 | **Self-healing** — faults are detected and repaired without a reboot | Supervised trial with automatic rollback; restart of failed committed versions (§5) |
| R5 | **Uninterrupted** — clients keep their connection during an update | Resource-manager proxy swaps the backend under open file descriptors (§3.4) |
| R6 | **Secure** — only authentic, non-downgraded packages; updated code runs with least privilege | Ed25519 + SHA-512, anti-rollback counter, uid + ability drop, security policy types (§7) |
| R7 | **Diagnosable** — everything visible through a standard interface | ASAM SOVD REST API, fault memory, logs, audit trail (§6) |

### 1.2 Why QNX

Each requirement maps onto a feature that QNX provides as part of the OS:

- the **microkernel** gives every function its own address space (R3);
- the **pathname space and resource managers** let one process stand in for
  another transparently (R5);
- **native message passing** gives synchronous IPC with bounded waits (R3, R5);
- **HAM, slog2, procfs and security policies** provide supervision, logging,
  introspection and access control (R4, R6, R7).

§8 lists each technology with the API and source file where it is used.

### 1.3 Key terms

| Term | Meaning in this document |
|---|---|
| **App** | One vehicle function (`vcu`, `adas`, `bms`, `hvac`), in the SOVD sense of an *app* hosted on a *component* |
| **Worker** | The process that implements an app (`ecu-worker`). An update replaces the worker. |
| **Proxy** | The resource manager (`service-proxy`) that owns `/dev/ecu/<app>` and forwards every client request to the current worker |
| **Slot A / B** | Two installation directories per app. One holds the committed version, the other receives the update. |
| **Active slot** | The slot named in the `active` file — the version the app returns to after any failure |
| **Trial** | The period after `execute` in which the new version serves clients under supervision, before it is committed or rolled back |
| **Health window** | Length of the trial, set per package in the signed manifest (`health_window_s`) |
| **Commit** | Making the trial version permanent by atomically rewriting the `active` file |
| **Rollback** | Switching back to the previous version, which stays resident (frozen) throughout the trial |
| **Security version** | Anti-rollback counter in the signed manifest; an app never accepts a package with a lower value |

---

## 2. Scope

**In scope**

- One SOVD component (`hpc`, the QNX machine) hosting four SOVD apps: `vcu`, `adas`, `bms`, `hvac`.
- SOVD API subset: discovery, data read/write, faults, logs, software updates
  (prepare / execute / automated / status), plus two vendor extensions.
- Atomic A/B update with supervised trial, commit and automatic rollback; self-healing after commit.
- Zero-disconnect hot swap through a per-app proxy, state handover through shared memory.
- Signed packages with anti-rollback; least-privilege runtime; security policy; rate limit; audit trail.
- Web dashboard and a host simulation (`sovd-gateway-sim`) running the same gateway and update engine.

**Out of scope** (documented, not implemented)

- Secure boot, image signing chain, HSM/RPMB storage of keys and counters.
- The full ISO/SAE 21434 and UNECE R155 processes.
- Real vehicle bus I/O (CAN, SOME/IP); vehicle signals are simulated.
- Updating remote ECUs; all apps run on the QNX machine.
- TLS and OAuth-based SOVD authorization (optional future work, §11).

---

## 3. Architecture

### 3.1 Overview

```mermaid
flowchart TB
    subgraph HOST["Development host / diagnostic tester"]
        direction LR
        DASH["Web dashboard"]
        CLI["SOVD client"]
    end

    subgraph QNX["QNX OS 8.0 target"]
        GW["<b>sovd-gateway</b><br/>HTTP server, SOVD resource model"]
        OTA["<b>ota-core</b><br/>update state machine"]
        LC["Local client<br/>any QNX process"]

        subgraph APP["Per vehicle function (vcu, adas, bms, hvac)"]
            direction TB
            PX["<b>service-proxy</b><br/>resource manager at /dev/ecu/#lt;app#gt;"]
            subgraph SLOTS[" "]
                direction LR
                WA["<b>ecu-worker</b> slot A<br/>channel ecu/#lt;app#gt;/A"]
                WB["<b>ecu-worker</b> slot B<br/>channel ecu/#lt;app#gt;/B"]
            end
            SHM[("shared memory<br/>/ecu_#lt;app#gt;_A, _B")]
        end

        subgraph OS["QNX OS services"]
            direction LR
            HAM["HAM"]
            SLOG["slog2"]
            PROC["procfs"]
        end
    end

    DASH -- "HTTP + bearer token" --> GW
    CLI -- "HTTP + bearer token" --> GW
    GW -- "open() + devctl()" --> PX
    GW -- "OTA_MSG_* over MsgSend()" --> OTA
    LC -- "open, read, write, devctl" --> PX
    PX -- "MsgSend() on the active coid" --> WA
    PX -. "after DCMD_ECU_PROXY_SWITCH" .-> WB
    OTA -- "DCMD_ECU_PROXY_SWITCH, read vcu state" --> PX
    OTA -- "posix_spawn, ping, freeze/resume,<br/>kill, waitpid" --> SLOTS
    WA -- "snapshot" --> SHM
    SHM -- "restore" --> WB
    SLOTS -- "ham_heartbeat(), slog2f()" --> OS
    HAM -- "notify pulse" --> OTA
    SLOG -- "slog2_parse_all()" --> OTA
    PROC -- "DCMD_PROC_MAPINFO" --> OTA

    classDef core fill:#e8f1ff,stroke:#3b6fd8
    class GW,OTA,PX core
```

**How to read the diagram.** Clients (the gateway or any local process) only
ever talk to a proxy; the proxy forwards to whichever worker slot is active.
The gateway never talks to workers directly, so replacing a worker cannot
affect it. ota-core controls the workers' lifecycle and tells the proxy when to
switch. It reads the vehicle state (`vcu`) through the `vcu` proxy, the same
path as any other client.

### 3.2 Processes

| Process | Instances | Responsibility | Replaced by OTA |
|---|---|---|---|
| `sovd-gateway` | 1 | HTTP server, SOVD resource model, write authentication and rate limit, fault monitor, dashboard | No |
| `ota-core` | 1 | Package verification, update state machine, vehicle policy, slot management, worker lifecycle, trial supervision, self-healing, audit trail | No |
| `service-proxy` | 1 per app | Owns `/dev/ecu/<app>`, holds the client connections, forwards to the active worker, performs the switch | No (kept minimal) |
| `ecu-worker` | 1–2 per app (active, trial) | The vehicle function; behaviour from its configuration file | **Yes** |
| `ham` | 1 (OS) | Reports death and missed heartbeats of workers to ota-core | No |

One `ecu-worker` binary serves all apps. The faulty demo versions are separate
build targets of the same source with a fault compiled in (`ECU_INJECT_SEGV`,
`_HANG`, `_LATENCY`, `_LEAK`, `_MALICIOUS`; targets `ecu-worker-segv`, ...).

### 3.3 Apps

| App | Path | Function | Scheduling | Update allowed when |
|---|---|---|---|---|
| `vcu` | `/dev/ecu/vcu` | Vehicle state (speed, gear, parked); source of the safety conditions | FIFO 40, CPU 1 | parked |
| `adas` | `/dev/ecu/adas` | Simulated radar and emergency-brake loop; cycle response time measured every cycle | FIFO 50, CPU 1 | parked |
| `bms` | `/dev/ecu/bms` | Cell voltage, temperature, SoC; stateful (exercises state handover) | FIFO 30, CPU 2 | parked and SoC ≥ 20 % |
| `hvac` | `/dev/ecu/hvac` | Cabin temperature control | RR 10, CPU 3 | always (hot update while driving) |

*Cycle response time* is measured from the release time of the cycle (the
absolute `clock_nanosleep()` deadline) to the end of the cycle's work; above
`latency_budget_us` it counts as a deadline miss.

> QNX 8.0 has no adaptive partitioning scheduler. CPU isolation uses scheduling
> policy, priority and runmask affinity (`ThreadCtl(_NTO_TCTL_RUNMASK)`); fault
> isolation comes from the separate address spaces of the microkernel.

### 3.4 Zero-disconnect hot swap

The goal: replace the process behind `/dev/ecu/<app>` while clients keep their
open file descriptors and notice nothing except, at most, one `EAGAIN`.

**Request path**

- The proxy is the **only** process registered at `/dev/ecu/<app>` (`resmgr_attach()`).
- Workers never register in the public pathname space. Each attaches a private
  channel `name_attach("ecu/<app>/<slot>")`, slot `A` or `B`.
- The proxy holds one connection (`coid`) to the active worker (`name_open()`) and
  translates client `read`, `write` and `devctl` into `MsgSend(coid, ...)`.

**Switch**

1. ota-core sends `DCMD_ECU_PROXY_SWITCH{slot}` to the proxy.
2. The proxy opens the new worker's channel and verifies it with a ping.
3. The proxy swaps `coid` and closes the old connection.

The proxy is single-threaded, so no request is in flight during the swap.
Clients keep their file descriptors; nothing is reopened. The swap time is
measured and published as `last_switch_us`.

**Failure handling**

- Every forward is bounded by `TimerTimeout()`. If it fails (`ESRCH`, `EBADF`,
  `ETIMEDOUT`), the client gets `EAGAIN` and the proxy reconnects on the next request.
- `name_attach()` channels use `_NTO_CHF_UNBLOCK`, so a client's timeout only takes
  effect once the worker replies. Workers therefore never block their receive thread:
  handlers use `pthread_mutex_timedlock_monotonic()` and answer `EAGAIN` when busy. A
  worker whose receive thread is stuck anyway is detected by ping or heartbeat loss and
  killed, which unblocks the proxy with `ESRCH`.
- ota-core cannot rely on that: a stopped (`SIGSTOP`), hung or malicious worker never
  replies, and a blocked ota-core would also block the gateway and self-healing. ota-core
  therefore runs every `name_open()`, `MsgSend()` to a worker and `devctl()` to a proxy in
  a helper thread and waits at most 200 ms. A call that times out stays pending until the
  worker is killed; further calls to that worker or proxy fail fast with `ETIMEDOUT`, so
  ota-core stays responsive and restarts the worker after `hang_ms` (OTA-0027).

**Access control**

- The proxy accepts switch and worker-control commands only from the ota-core uid
  (`ConnectClientInfo()`). With a security policy, only `ota_core_t` may connect at all
  (§7.1, S5).
- A worker's private channel is visible to every process, so the worker checks writes
  itself: signals are set only for root (the proxies) or the ota-core uid. Another app's
  worker or a non-root shell user gets `EPERM`.
- For the same reason anyone could attach a free worker name (`ecu/vcu/B`) and answer as
  that worker, e.g. a fake `vcu` reporting "parked". The proxy and ota-core therefore do
  not trust the worker's reply for its identity: the server behind a new connection must
  run as the app's uid (real, effective and saved), read from the kernel
  (`ConnectServerInfo()` → `DCMD_PROC_INFO`; `common/ecu_peer.c`). The expected uid comes
  from the app config (proxy: `--config`, ota-core: `etc/ecu/<app>.conf`). A mismatch is
  refused and logged (`security: ...`).

### 3.5 State handover

A stateful app such as `bms` must continue with its live values (SoC,
temperature) after an update, and must get them back unchanged after a
rollback. Each app has one shared memory object per slot, `/ecu_<app>_A` and
`/ecu_<app>_B`, protected by a seqlock and a CRC-32:

```c
typedef struct {
    uint32_t magic;           /* "ECUS" */
    uint16_t layout_version;  /* payload layout, checked by the reader  */
    uint16_t slot;            /* writer's slot, 0 = A, 1 = B            */
    uint64_t seq;             /* seqlock: odd while a write is ongoing  */
    uint32_t crc32;           /* over payload[0 .. payload_len)         */
    uint32_t payload_len;
} ecu_state_hdr_t;

typedef struct {
    ecu_state_hdr_t hdr;
    uint8_t         payload[ECU_STATE_PAYLOAD_MAX];
} ecu_state_region_t;
```

The objects belong to ota-core (mode `0600`): a worker, running as the app's uid,
cannot open them by name. ota-core hands each worker two descriptors when it spawns
it (`--state_fd`, `--restore_fd`): its **own slot's object writable**, and the object
it restores from **read-only** — the other slot for a trial, its own slot otherwise
(start-up, self-healing restart). A read-only descriptor cannot be mapped or
`mprotect()`ed writable, so the kernel, not a convention, keeps a trial — faulty or
malicious — away from the state its predecessor falls back to. ota-core replaces an
object that is not its own or is accessible to others before handing it out.

| Step | Object of the active slot | Object of the trial slot |
|---|---|---|
| Before the switch, the active worker is **frozen** | written by the previous version | — |
| Trial starts | read by the trial, read-only (magic, layout version and CRC validated) | — |
| During the trial | untouched; the trial cannot write it | written by the trial |
| Rollback | previous version resumes (or restarts) from it | discarded (overwritten by the next trial) |
| Commit | — | the trial, now active, keeps writing its own object |

While frozen, the previous version rejects signal writes with `EAGAIN`: a write
accepted after the snapshot would silently disappear at commit.

---

## 4. Update lifecycle

The state machine is implemented once, in portable C (`qnx-target/ota-core/ota_engine.c`),
behind a small platform interface (spawn, kill, ping, proxy switch, procfs, slog2,
HAM). It runs in `ota-core` on QNX and, with a simulated platform, in
`sovd-gateway-sim` and the host tests. Only one update executes at a time.

The sequence below shows a successful update end to end; §4.1–§4.7 describe each step.

```mermaid
sequenceDiagram
    autonumber
    participant T as SOVD client
    participant G as sovd-gateway
    participant O as ota-core
    participant P as service-proxy
    participant Old as worker (active slot)
    participant New as worker (inactive slot)

    T->>G: PUT /updates/{pkg}/prepare
    G->>O: OTA_MSG_ACTION prepare
    O->>O: verify signature + hashes, version, vehicle policy
    O->>O: install into inactive slot → PREPARED
    T->>G: PUT /updates/{pkg}/execute
    G-->>T: 202 Accepted + Location: .../status
    O->>O: re-verify slot, re-check policy, persist TRIAL
    O->>Old: ECU_CTL_FREEZE (state snapshot → its slot's object)
    O->>New: posix_spawn(--role=trial)
    New->>New: restore state from the old slot's object (read-only)
    O->>P: DCMD_ECU_PROXY_SWITCH (new slot)
    Note over O,New: Trial: health checks every 100 ms for health_window_s
    alt all checks pass
        O->>New: ECU_CTL_SET_ROLE_ACTIVE
        O->>O: rename() active pointer → commit, raise security counter
        O->>Old: SIGTERM
    else any check fails
        O->>P: DCMD_ECU_PROXY_SWITCH (old slot)
        O->>Old: resume
        O->>New: SIGKILL → ROLLED_BACK
    end
    T->>G: GET /updates/{pkg}/status
```

### 4.1 States (per app, persisted)

```mermaid
stateDiagram-v2
    direction LR
    [*] --> IDLE
    IDLE --> PREPARED : prepare OK<br/>(verified, installed in the inactive slot)
    IDLE --> IDLE : prepare fails<br/>(signature, downgrade, policy)
    PREPARED --> TRIAL : execute<br/>(re-verified, policy re-checked)
    PREPARED --> PREPARED : policy check fails<br/>(can be retried)
    PREPARED --> IDLE : re-verification fails<br/>(slot discarded)
    TRIAL --> IDLE : health window passed<br/>commit
    TRIAL --> ROLLED_BACK : any trial check fails<br/>rollback
    ROLLED_BACK --> PREPARED : prepare OK

    note right of TRIAL
        Rollback causes: crash, hang, self test,
        deadline misses, memory growth,
        error or security log entry,
        vehicle state changed, not ready
    end note
```

### 4.2 Slots and persistence

```
<root>/ota/<app>/A/        ecu-worker  [app.conf]  manifest.json  manifest.sig
<root>/ota/<app>/B/        ...
<root>/ota/<app>/active    "A" or "B" — the commit point
<root>/ota/<app>/state.json
<root>/ota/audit.log
```

- A slot without `ecu-worker` runs the factory worker `<root>/bin/ecu-worker`; without
  `app.conf` it uses `<root>/etc/ecu/<app>.conf`.
- Installation writes `<slot>.new/`, syncs it and renames it over the inactive slot; the
  active slot is never touched.
- Records are written as temporary file + `fsync()` + `rename()` + directory `fsync()`:

  ```json
  {"state":"trial","active_slot":"A","trial_slot":"B","security_version":1,
   "package_id":"bms-1.1.0","version_A":"factory","version_B":"1.1.0","commits":0,"rollbacks":0}
  ```

- The `active` file changes **only** at commit. Any interruption therefore leaves the
  function on its last committed version (§4.6).

### 4.3 Prepare

`PUT /updates/{pkg}/prepare` — asynchronous, `202 Accepted`; the result is in `/status`.
ota-core answers as soon as the request is validated. Step 1 (file I/O and hashing, no
shared state) runs in a background thread one priority below ota-core's message loop
(`run_async`, `platform_qnx.c`), so the loop keeps answering the gateway within its
timeouts and supervising trials and committed versions; the result is collected on the
next tick. One verification runs at a time: other update requests get `409` meanwhile.

1. Read `<root>/packages/<pkg>.vpkg` (≤ 16 MiB). Verify the archive, the Ed25519 signature
   of the manifest and the SHA-512 of every payload file (§7.3) → `OTA-0001/0002/0004`.
2. Check identity and version (`OTA-0005`, `OTA-0003`):
   - the package id must equal the file name, and the target app must exist;
   - `security_version` must not be lower than the app's counter (factory baseline 1);
   - `version` must be strictly higher than the installed version — reinstalling the
     running version would overwrite the fallback slot.
3. Check the vehicle policy (`OTA-0010`): safety apps need `vcu.parked == 1`; apps with
   `ota_min_soc_pct` need `bms.soc_pct` at or above it.
4. Stop any leftover worker of the inactive slot and install the package there → `PREPARED`.

### 4.4 Execute

`PUT /updates/{pkg}/execute` — asynchronous, `202 Accepted`.

1. Re-verify the installed slot against its signed manifest (tampering after prepare →
   `OTA-0001/0002`; in the background thread, like prepare's step 1) and re-check the
   vehicle policy (no time-of-check/time-of-use gap).
2. Persist `TRIAL` together with the package's security version, before touching any
   process; if that write fails, the update fails (`OTA-0024`).
3. Freeze the active worker (`ECU_CTL_FREEZE`): it writes the state snapshot and stays
   resident as hot standby. A busy worker (`EAGAIN`) is asked up to three times; if the
   freeze still fails, nothing is started: the worker is resumed (the reply may have been
   lost after the freeze), the package stays `PREPARED` and fails with `OTA-0010` — a
   trial without a fresh snapshot would lose state. Then `posix_spawn()` the new version
   with `--role=trial`. If that resume fails too, self-healing resumes the committed version
   once it sees it frozen (only after such a failed freeze: a worker frozen by hand with
   `ecuctl` is left alone).
4. As soon as the trial answers a ping on its private channel, switch the proxy.

### 4.5 Commit and rollback

- **Commit** (health window from the manifest passed without failure): the trial becomes
  active (`ECU_CTL_SET_ROLE_ACTIVE`), the `active` pointer moves to its slot, the security
  counter is raised, the record returns to `IDLE`, the frozen previous version gets `SIGTERM`.
- **Rollback** (any trial failure, §5.1): the proxy is switched back and the frozen
  previous version is resumed **first**, so service is restored before anything else; then
  the trial is killed (`SIGKILL`). The record becomes `ROLLED_BACK` and a fault event is
  reported. If the previous version is gone as well, it is restarted from the committed slot.

### 4.6 Recovery after an ota-core restart

At start, ota-core loads every record; the `active` file is authoritative.

| Persisted state | Action |
|---|---|
| `IDLE`, `ROLLED_BACK` | none |
| `PREPARED` | discard the prepared slot, resume the active version in case it was frozen → `IDLE` |
| `TRIAL`, `active` still on the old slot | stop the trial worker if still running, switch the proxy back, resume the frozen version → `ROLLED_BACK`, event `OTA-0025` |
| `TRIAL`, `active` already on the new slot | the restart happened after the commit point: stop the old version, raise the security counter from the recorded value → `IDLE`, audited as `committed` |

Then every app whose active slot does not answer is started from that slot.
`start-ecus.sh` starts each proxy pointing at the slot named in `active`.

### 4.7 Measured timing

Swap and rollback times are **measured, not promised**. ota-core takes
`CLOCK_MONOTONIC` when a failure is detected and again when the first request
through the proxy succeeds on the restored version; the result is
`ota.last_rollback_us` (likewise `last_restart_us` for self-healing), shown on
the dashboard. Detection latency depends on the cause: a process death is
reported at once (HAM pulse or `waitpid()`), a hang after the `--hang-ms` window.
Values measured on QEMU x86_64 are listed in README §1.2.

---

## 5. Supervision and self-healing

### 5.1 Trial supervision

Checked on every tick (100 ms) and on HAM notifications. Any failure rolls the update back.

| Check | Mechanism | Code |
|---|---|---|
| Process terminated | `waitpid(WNOHANG)`; HAM `CONDDEATH` pulse | `OTA-0020` (signal in the detail) |
| Not answering | ping on the private channel, no reply for `--hang-ms` (600 ms); HAM `CONDHBEATMISSEDHIGH` pulse | `OTA-0021` |
| Self test failed | `DCMD_ECU_SELFTEST` through the proxy | `OTA-0022` |
| Real-time deadlines | the trial misses clearly more deadlines than the previous version (rule below) | `OTA-0022` |
| Memory growth | procfs `DCMD_PROC_MAPINFO`: private (non-shared) mappings grow by more than 2 MiB | `OTA-0022` |
| Error log | slog2 buffer set `ecu-<app>-<slot>` (stored by slogger2 as `ecu_<app>_<slot>.<pid>`) parsed with `slog2_parse_all()`: any `ERROR`/`CRITICAL` entry logged by the trial process (matched by pid). Parsing is costly, so every 500 ms (`log_scan_period_ms`) instead of every tick, and always once more on the tick that would commit | `OTA-0023` |
| Security violation | log entry starting with `security:` (a denied privileged operation) | `SEC-0001` |
| Vehicle state | apps with a policy condition (safety, or `ota_min_soc_pct`): policy re-evaluated, e.g. vehicle no longer parked or battery below the threshold | `OTA-0011` |
| Start-up | not ready within `--ready-ms` (3 s), spawn or switch failure | `OTA-0024` |

The vehicle state is polled on every tick rather than pushed by pulses — simpler,
and fast enough for the policy.

**Deadline rule.** The trial is compared with the previous version on the same
hardware. It is rolled back when

```
trial misses > 3 + 1.5 × (recent miss rate of the previous version × trial cycles)
```

and this holds in at least 3 checks (100 ms apart). Misses are counted from
500 ms after the trial starts serving, so the start-up transient of a new
process is excluded. Requiring repeated checks separates a regression (keeps
missing) from a platform stall such as a descheduled VM (a single burst). On a
real-time target the previous miss rate is ~0, so the rule reduces to "more than
3 misses". On an emulated target (QEMU without KVM) it prevents healthy versions
from being rolled back for the platform's own jitter.

**HAM integration.** Each worker attaches itself (`ham_attach_self()`) and sends
its heartbeat from the control loop, so a stuck loop stops the heartbeat even if
the process is still alive. ota-core adds `CONDDEATH` and `CONDHBEATMISSEDHIGH`
conditions to the worker's entity, with `ham_action_notify_pulse()` to its own
channel; the pulse value encodes app, slot and kind.

Because any process may connect to ota-core's channel, these pulses are accepted
only from the HAM process (sender pid from `ConnectClientInfo()`, HAM's pid from
`ConnectServerInfo()` on `/proc/ham`); forged pulses are ignored.

HAM is optional. It is detected at build time (`find_library(ham)`) and at run
time (`ham_connect()`); without it, the same checks run from `waitpid()` and pings.

### 5.2 Self-healing of committed versions

Every 500 ms and on HAM pulses, ota-core checks each committed worker:

- crashed → restarted from its committed slot, `OTA-0026`;
- not answering for `--hang-ms` → killed and restarted, `OTA-0027`;
- more than 3 restarts within a minute → `OTA-0028`; the app is left stopped
  (no restart loop) and reported in `/faults`.

---

## 6. SOVD API

Base URI `http://<host>:8080/sovd/v1`, the base path used by the Eclipse
OpenSOVD examples. `GET /sovd/version-info` is outside the versioned API, as in
OpenSOVD.

### 6.1 Entity model

| Entity | Id | Relations |
|---|---|---|
| Component | `hpc` | `hosts` → all apps |
| App | `vcu`, `adas`, `bms`, `hvac` | `is-located-on` → `hpc`; `depends-on` → `vcu` (for `adas`, `bms`, `hvac`) |

Discovery enumerates `/dev/ecu/*` with `readdir()` and asks each proxy for
version, criticality and dependencies (`DCMD_ECU_GET_META`). Adding an app needs
no gateway change.

### 6.2 Resources

| Method | Path | Source |
|---|---|---|
| GET | `/sovd/version-info`, `/sovd/v1` | gateway |
| GET | `/components`, `/components/hpc`, `/components/hpc/hosts` | static + discovery |
| GET | `/components/hpc/data`, `.../data/{id}` | `uname()`, system page CPU count, uptime |
| GET | `/apps`, `/apps/{id}`, `/apps/{id}/is-located-on`, `/apps/{id}/depends-on` | discovery |
| GET | `/apps/{id}/data`, `/apps/{id}/data/{data-id}` | proxy `devctl()`: signals and metadata |
| PUT | `/apps/{id}/data/{data-id}`, body `{"data": <number>}` (`gear` also `"P"/"R"/"N"/"D"`) | `DCMD_ECU_SET_SIGNAL`; interlock → `409` |
| GET, DELETE | `/apps/{id}/faults`, `/apps/{id}/faults/{code}` | gateway fault store (§6.4) |
| GET | `/apps/{id}/logs`, `/apps/{id}/logs/entries?limit=&severity=` | `slog2_parse_all()` over the app's worker and proxy buffer sets |
| GET | `/apps/{id}/x-qnx-snapshot` *(vendor)* | metadata, all signals, proxy and update status, fault counts in one call |
| GET | `/updates`, `/updates/{pkg}` | ota-core `OTA_MSG_LIST` / `OTA_MSG_GET` |
| PUT | `/updates/{pkg}/prepare`, `/execute`, `/automated` → `202` + `Location` | ota-core `OTA_MSG_ACTION` |
| GET | `/updates/{pkg}/status` → `{phase, status, progress, step, error?}` | ota-core |
| GET | `/x-qnx-audit` *(vendor)* | ota-core `OTA_MSG_AUDIT`, newest first (§7.1, S10) |
| GET | `/x-qnx-logs?limit=&severity=` *(vendor)* | `slog2_parse_all()` over the `ota-core` buffer set and every app, merged, newest first |

Update operations are asynchronous (`202 Accepted`,
`Location: /sovd/v1/updates/{pkg}/status`), as in the OpenSOVD reference server.
Updates exist at server level only; the target app comes from the package manifest.

### 6.3 Errors

Errors use the SOVD `GenericError` shape `{"error_code", "vendor_code"?, "message"}`:

| Situation | HTTP | `error_code` / `vendor_code` |
|---|---|---|
| Unknown entity / resource / package | 404 | `entity-not-found` / `resource-not-found` / `update-not-found` |
| Read-only item, missing token | 403 / 401 | `insufficient-access-rights` |
| Vehicle-state interlock, execute without prepare | 409 | `precondition-not-fulfilled` |
| Another update executing | 409 | `update-process-in-progress` |
| App or ota-core not answering | 503 | `not-responding` |
| Write rate exceeded | 429 | `vendor-specific` / `too-many-requests` |
| ota-core did not answer an update request within 5 s (it may still be working) | 504 | `not-responding` |

### 6.4 Fault and event codes

SOVD does not standardize fault codes; these are app-specific. Each fault has
`testFailed` (present now), `pendingDTC` (present, not yet confirmed) and
`confirmedDTC` (present for `--confirm-ticks` consecutive checks, kept until
cleared), an occurrence counter and first/last occurrence. Update codes are
events: ota-core reports them per app, the gateway stores each new event as a
confirmed fault of that app.

| Code | Meaning |
|---|---|
| `ECU-0001` | App not responding (proxy cannot reach the worker) |
| `ECU-0002` | App self test failed |
| `ECU-0003` | Real-time deadline missed (cycle response time above budget). Debounced: active only while the last 10 monitor ticks (5 s) hold ≥ 5 misses that are ≥ 1 % of the cycles run — a single stall of the platform (a VM descheduled by its host) is not a fault of the function; the raw `deadline_misses` counter shows every miss |
| `OTA-0001` | Signature invalid (package or installed slot) |
| `OTA-0002` | Payload does not match the signed manifest (package or installed slot) |
| `OTA-0003` | Downgrade or reinstall rejected (`security_version` lower, or `version` not higher) |
| `OTA-0004` | Package malformed (archive, manifest, id mismatch) |
| `OTA-0005` | Package targets an unknown app (package status only) |
| `OTA-0006` | Installation into the inactive slot failed |
| `OTA-0010` | Rejected by policy (vehicle state, battery SoC) |
| `OTA-0011` | Vehicle state changed during the update |
| `OTA-0020` | Trial version crashed (signal in the detail) |
| `OTA-0021` | Trial version not responding |
| `OTA-0022` | Trial health check failed (self test, deadline misses, memory growth, commit handshake) |
| `OTA-0023` | Trial version logged an error |
| `OTA-0024` | Trial version failed to start or become ready |
| `OTA-0025` | ota-core restarted during a trial; previous version kept |
| `OTA-0026` | Committed version crashed and was restarted |
| `OTA-0027` | Committed version hung and was restarted |
| `OTA-0028` | Restart limit reached (3 per minute); app left stopped |
| `SEC-0001` | Security violation by the trial version (denied operation in its log); SOVD error `insufficient-access-rights` |

### 6.5 Gateway implementation

The gateway uses its own small HTTP/1.1 server instead of a third-party one, so
there is no external code to port and the whole request path is unit-tested on
the host. Its limits are deliberately tight:

| Property | Value |
|---|---|
| Concurrency | single-threaded `poll()` loop, one request per connection |
| Size limits | 8 KiB headers, 16 KiB body, no chunked bodies |
| Time limit | 5 s per connection |
| Connections | 32 slots, at most 16 per client address; when all are busy, new clients wait in the kernel backlog instead of being dropped |
| Output | JSON strings are always valid UTF-8; malformed bytes from logs are replaced with U+FFFD |

A monitor (every 500 ms) turns observations and update events into faults (§6.4).

---

## 7. Security

### 7.1 Threat model

| # | Asset | Threat | Mitigation | QNX feature | Status |
|---|---|---|---|---|---|
| S1 | SOVD API | Unauthenticated update from the network | Bearer token (`--token-file`) for every PUT/POST/DELETE, constant-time comparison; reads open. Future: TLS, SOVD `authorize`/`token` roles | — | Done (token) |
| S2 | Package authenticity | Forged or tampered package | Ed25519 signature over the manifest, SHA-512 per file; checked at prepare, the installed slot re-checked at execute | — (vendored Monocypher; private key on the host only) | Done |
| S3 | Anti-rollback | Installing an older, vulnerable version | `security_version` in the signed manifest must be ≥ the app counter (factory baseline 1) and `version` > the installed one; counter raised at commit | — (file; HSM/RPMB in production) | Done |
| S4 | Worker privileges | Malicious update accesses hardware or kills processes | ota-core starts every worker as its app's uid (1101–1104, from ota-core's trusted config, never from the package), held until it has no supplementary groups and every root-domain ability is locked (also across `exec()`); the worker then drops and locks all remaining procmgr abilities (only `connection` kept for the HAM heartbeat); with a policy, own type per app | `posix_spawnattr_setcred()`, `POSIX_SPAWN_HOLD`, `setgroupspid()`, `procmgr_ability()`, secpol types, `secpol_posix_spawnattr_settypeid()` | Done; policy not yet enforced on a target |
| S5 | IPC integrity | Fake `vcu` reports "parked"; rogue process commands ota-core | ota-core accepts update requests only from `--client-uid`; proxies and workers accept control only from the ota uid; proxies and ota-core accept a worker only if the kernel reports the app's uid for it; policy restricts who may register which path and connect to whom (gateway → proxies, ota-core; proxy → own app's workers; ota-core → workers, proxies; workers → nothing of ours) | `ConnectClientInfo()`, `ConnectServerInfo()` + `DCMD_PROC_INFO`; secpol `allow_attach`, `channel connect`, `derive_type` | Done; policy to be merged with the image policy (§7.2) |
| S6 | `/dev/ecu/*` | Unauthorized commands | Access check in `io_open`; writes limited to allowed types | `iofunc_check_access()` | Planned |
| S7 | Code execution | Running untrusted binaries from a writable file system | Only `/proc/boot` and the A/B slots executable | QNX path trust | Planned (optional) |
| S8 | Shared memory | Reading or corrupting handover state | One object per slot, owned by ota-core (mode `0600`), handed to workers as descriptors: writable for the own slot, read-only for the snapshot a trial restores from (§3.5); planted objects replaced; CRC and layout version | `shm_open()`, descriptors at `posix_spawn()`, read-only `mmap()`, secpol | Done |
| S9 | Availability | Request flood, huge packages | Per-client token bucket for writes (10/s, burst 30), checked before authentication → `429`; package ≤ 16 MiB; HTTP size and time limits; package verification in a background thread below ota-core's priority, so ota-core always answers the gateway promptly | priorities, runmask | Done |
| S10 | Accountability | No trace of who updated what | Audit of every request (gateway peer, token used, caller uid/pid) and every outcome; JSON lines in `ota/audit.log` (rotated), slog2, `GET /x-qnx-audit`, dashboard | `ConnectClientInfo()`, slog2 | Done |

### 7.2 Layers against a malicious update

A signed but malicious version (insider, compromised build) is the hardest case.
The demo package `adas-1.1.0-malicious` looks up the other functions' channels
and tries to kill them. Four independent layers stop it:

1. **Security policy** (if enforced): `ecu_adas_t` has no rule to connect to another
   app's channel, so `name_open()` fails.
2. **uid separation:** ota-core starts each app's worker as that app's uid, so `kill()` of
   another app fails with `EPERM`. The package cannot change this: the uid is set by
   the spawn itself, before the package's code runs.
3. **Dropped abilities:** the `signal` ability (and every other) is denied and locked, so
   even a uid mistake would not let it signal others.
4. **Detection:** the denied operation is logged (`security: ...`); ota-core finds it in the
   trial's slog2 buffer, reports `SEC-0001` and rolls back. The other apps never notice.

The policy [`qnx-target/security/sovd.policy`](qnx-target/security/sovd.policy)
covers this project's processes. Rules for OS services (slogger2, ham, io-sock,
login shell) depend on the image. They are generated with `secpolgenerate`
(`mkqnximage --secpol=open`), merged with the project policy and booted with
`--secpol=secure` (README §5.4).

The worker binary comes from the package, so the boundary must not depend on its
cooperation. ota-core (`platform_qnx.c`) therefore enforces it at spawn time:

1. `posix_spawn()` with `POSIX_SPAWN_SETCRED` (the app's uid and gid from ota-core's
   `etc/ecu/<app>.conf`) and `POSIX_SPAWN_HOLD`: the worker is never root;
2. while it is held: `setgroupspid()` removes the supplementary groups inherited from
   ota-core, `procmgr_ability()` denies and locks every root-domain ability with
   `PROCMGR_AOP_INHERIT_YES` (running a setuid-root program gives nothing back) and grants
   `connection` only if the trusted config uses HAM. Any failure kills the worker;
3. `SIGCONT`. The settings that decide identity, privileges, scheduling and supervision
   (`app`, `uid`, `ota_uid`, `drop_privileges`, `policy`, `priority`, `cpu`, `criticality`,
   `heartbeat_ms`) are passed on the command line and override an `app.conf` in the package.

The worker then denies and locks every ability still open (`drop_privileges()`), a
second line of defence. Started as root by hand, it switches to the app uid itself.

### 7.3 Package format

```
<pkg-id>.vpkg              POSIX ustar archive, regular files only
├── manifest.json
├── manifest.sig           Ed25519 (RFC 8032) signature over manifest.json, 128 hex digits
└── payload/
    ├── ecu-worker         required
    └── app.conf           optional; overrides <root>/etc/ecu/<app>.conf for this slot
```

```json
{
  "package_id": "bms-1.1.0",
  "target_app": "bms",
  "version": "1.1.0",
  "security_version": 2,
  "health_window_s": 10,
  "files": [
    {"path": "payload/ecu-worker", "mode": "0755", "sha512": "…128 hex digits…"}
  ]
}
```

Rules enforced by `ota_pkg.c`: at most 6 payload files; names `[A-Za-z0-9._-]`;
permission bits within `0755` (no setuid, nothing group- or world-writable); no duplicate, unlisted, absolute or `..` members; no
links or directories; manifest ≤ 4 KiB; package ≤ 16 MiB. File modes come from
the signed manifest, not from the tar headers. The `.vpkg` extension is this
project's convention ("vehicle package"); SOVD does not define a package format.

The host tool `ota-pack` (`keygen`, `build`, `verify`, `show`) generates keys,
hashes and signs; the target only verifies.

### 7.4 Security demo scenarios

| Package | Attack | Result |
|---|---|---|
| `hvac-1.1.0-tampered` | one payload byte modified | prepare fails, `OTA-0002` |
| `hvac-1.0.9-old` | valid signature, security version below the factory baseline | prepare fails, `OTA-0003` |
| `adas-1.1.0-malicious` | tries to kill the other functions | denied, `SEC-0001`, rolled back, others unaffected |
| `adas-1.1.0-leak` | allocates 16 KiB per cycle | memory growth detected, `OTA-0022`, rolled back |
| — | flood of write requests / token guessing | `429 Too Many Requests` |

---

## 8. QNX technology map

The evidence table for the submission: which QNX technology is used, through
which API, and where.

| QNX technology | Used for | API / artifact | Location |
|---|---|---|---|
| Resource manager | `/dev/ecu/<app>`: transparent proxy, hot swap under open file descriptors | `resmgr_attach()`, `dispatch_create()`, `resmgr_block()`/`resmgr_handler()`, `iofunc_func_init()`, extended OCB (`ocb_calloc`/`ocb_free`), `io_read`/`io_write`/`io_devctl`, `iofunc_read_verify()`, `iofunc_write_verify()`, `iofunc_devctl_default()`, `resmgr_msgget()`, `_RESMGR_PTR()` | `service-proxy/main.c` |
| devctl | typed control interface of proxies and workers | `__DIOF`/`__DIOT` command codes, `devctl()` | `include/ecu_common.h`, `tools/ecuctl.c`, `sovd-gateway/backend_qnx.c` |
| Pathname space | SOVD discovery without configuration | `readdir("/dev/ecu")` over the proxies' registrations | `sovd-gateway/backend_qnx.c` |
| Native message passing | worker, proxy and ota-core protocols with bounded waits | `name_attach()`, `name_open()`, `MsgReceive()`, `MsgReply()`, `MsgError()`, `MsgSend()`, `TimerTimeout()`, `_PULSE_CODE_DISCONNECT`, `ConnectDetach()` | `ecu-worker/`, `service-proxy/`, `ota-core/`, `tools/ecuctl.c` |
| Pulses and timers | event-driven ota-core loop | `timer_create()` + `SIGEV_PULSE_INIT` on a side channel (`ConnectAttach()`), HAM notify pulses, both handled in `MsgReceive()` | `ota-core/main.c` |
| Client credentials | authorization of switch, control and update requests; audit identity | `ConnectClientInfo()`, `_msg_info.pid` | `service-proxy/main.c`, `ecu-worker/main.c`, `ota-core/main.c` |
| Server credentials | a worker name is accepted only if the kernel reports the app's uid for its server | `ConnectServerInfo()`, `devctl(DCMD_PROC_INFO)` on `/proc/<pid>/ctl` | `common/ecu_peer.c`, `service-proxy/main.c`, `ota-core/platform_qnx.c` |
| Process management | starting, stopping and reaping versions; the pid to signal comes from the kernel (`ConnectServerInfo()`), never from the worker's own reply | `posix_spawn()`, `waitpid(WNOHANG)`, `kill()`, `ConnectServerInfo()` | `ota-core/platform_qnx.c` |
| HAM | immediate crash and heartbeat-loss notification | `ham_attach_self()`, `ham_heartbeat()`, `ham_detach_self()`, `ham_connect()`, `ham_entity_handle()`, `ham_condition(CONDDEATH / CONDHBEATMISSEDHIGH)`, `ham_action_notify_pulse()` | `ecu-worker/main.c`, `ota-core/platform_qnx.c` |
| procfs | memory-leak detection of a trial version | `open("/proc/<pid>/ctl")`, `devctl(DCMD_PROC_MAPINFO)`, `procfs_mapinfo` | `ota-core/platform_qnx.c` |
| slog2 | logging; log access over SOVD; error and security watch of a trial | `slog2_register()`, `slog2f()`, `slog2_parse_all()`, `slog2_packet_info_t` | `ecu-worker/`, `service-proxy/`, `sovd-gateway/backend_qnx.c`, `ota-core/platform_qnx.c` |
| System page | slog2 timestamps, CPU count | `SYSPAGE_ENTRY(qtime)->cycles_per_sec`, `ClockCycles()`, `_syspage_ptr->num_cpu` | `sovd-gateway/backend_qnx.c` |
| Real-time scheduling | per-function priority and CPU, deterministic control loop | `pthread_setschedparam(SCHED_FIFO/SCHED_RR)`, `ThreadCtl(_NTO_TCTL_RUNMASK)`, `clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME)`, `pthread_mutex_timedlock_monotonic()` | `ecu-worker/main.c` |
| Shared memory | state handover between versions | `shm_open()`, `mmap()`, one object per slot with seqlock + CRC-32; descriptors passed at spawn, read-only for the snapshot a trial restores from | `common/ecu_state.c`, `ota-core/platform_qnx.c` |
| Abilities | least privilege of updated code | `posix_spawnattr_setcred()` + `POSIX_SPAWN_HOLD`, `setgroupspid()`, `procmgr_ability()` on the held child (`PROCMGR_AOP_INHERIT_YES`) and in the worker (`PROCMGR_AOP_DENY \| PROCMGR_AOP_LOCK \| PROCMGR_AID_EOL`) | `ota-core/platform_qnx.c`, `ecu-worker/main.c` |
| Security policies | per-process types, path and channel rules | policy language (`type`, `allow_attach`, `channel connect`, `self:ability` ranges, `derive_type`), `secpol_posix_spawnattr_settypeid()`, `on -T` | `security/sovd.policy`, `ota-core/platform_qnx.c`, `image/start-ecus.sh` |
| Networking (io-sock) | HTTP server | BSD sockets, `poll()` | `sovd-gateway/http.c` |
| System image | reference target | `mkqnximage --type=qemu` (`--secpol=open/secure`) | README §4 (Part B) |

All paths are relative to `qnx-target/`.

---

## 9. Verification

Verification has two levels: host tests for the portable logic, and a full run
on a QNX OS 8.0 target for the platform code.

**Host (Linux, CTest).** The portable part — everything except the thin QNX
platform layers — is built and tested on Linux, also under AddressSanitizer and
UndefinedBehaviorSanitizer. All 11 suites pass:

| Test suite | Covers |
|---|---|
| `proto`, `config`, `sim`, `jtok`, `json_valid` | message encoding, configuration parsing, vehicle models, JSON tokenizer and output validity |
| `state` | shared-memory seqlock and CRC, concurrent writer/reader |
| `http`, `sovd` | HTTP parser and server, every SOVD resource and error, fault store and monitor, rate limit, audit endpoint |
| `ota_pkg` | package format, RFC 8032 test vector, tampering and malformed archives |
| `ota_engine` | the update state machine against simulated workers: commit, policy, state handover, every rollback cause, restart recovery, memory leak, malicious version, HAM notifications, self-healing, audit trail |
| `gateway_e2e` | `sovd-gateway-sim` and `ota-pack` over real sockets: complete update flows, rollback, security cases, audit identity |

**Static analysis (MISRA C:2012).** The production C code (`qnx-target/`, `host/`,
including the QNX-only files) follows the Mandatory and Required guidelines of MISRA C:2012.
`scripts/misra-check.sh` (also `cmake --build build-host --target misra`) runs the cppcheck
MISRA addon on all 26 files and reports no findings. Project-wide and local deviations
(`<stdio.h>`, dynamic memory, bounded recursion in the JSON parser and the synchronous job path,
`errno` after POSIX calls, ...) are justified in [`docs/misra.md`](docs/misra.md). That document
also lists the rules covered by the compiler instead of cppcheck
(`-Werror=implicit-function-declaration` for Rule 17.3) and the rules checked by review
(16.3, 13.5). `tests/` and the vendored `third_party/` are out of scope.

**Target (QNX OS 8.0, QEMU x86_64).** `scripts/collect-report.sh` builds with
`qcc`, deploys, and runs the smoke test, the end-to-end scenarios
(`scripts/diag_scenarios.py`) and the self-healing checks on the target. The
reference run [`diag/20261212-162044/`](diag/20261212-162044/00-summary.md)
reports 0 failed steps: 0 compiler errors or warnings, 34/34 scenario checks
(commits, every rollback cause, security cases) and self-healing after a crash
and a hang. Measured times are in README §1.2.

**Not yet verified**

| Item | Reason |
|---|---|
| HAM supervision on the target | `libham` is not present in the SDP used; the fallback (`waitpid()` + ping) was exercised instead. HAM logic is covered by host tests only. |
| Enforced security policy (`--secpol=secure`) | Spawn-type support is built in (`libsecpol` found), but the policy has not yet been merged with the image's OS rules and booted in enforced mode (§7.2) |
| aarch64 | Builds with the toolchain file; not yet run on a target |

---

## 10. Demo script (≤ 3 minutes)

| Time | Scene | Shows |
|---|---|---|
| 0:00–0:20 | Dashboard with four live functions; `GET /apps` | SOVD discovery, multiple functions |
| 0:20–0:50 | Driving: `bms` update rejected (`OTA-0010`), `hvac` updated live, client counter never stops | criticality policy, zero-disconnect swap |
| 0:50–1:20 | Parked: `bms` updated, SoC and temperature continue seamlessly | state handover, atomic commit |
| 1:20–2:00 | `adas` update crashes → rollback with measured time; other functions unaffected | supervision, fault isolation |
| 2:00–2:30 | Tampered package, downgrade, malicious version denied; audit trail | security |
| 2:30–3:00 | Architecture and QNX technology recap | evidence |

---

## 11. Status and roadmap

Submission deadline: 2026-12-15, 14:00 ET.

| Week | Deliverables | Status |
|---|---|---|
| 1 (11–17 Nov) | `ecu-worker` (four apps, fault variants), `service-proxy`, `ecuctl`, shared state, host tests, smoke test | Done |
| 2 (18–24 Nov) | `sovd-gateway` (discovery, data, faults, logs, token), `sovd-gateway-sim`, dashboard | Done |
| 3 (25 Nov–1 Dec) | `ota-core`: package verification, state machine, A/B slots, policy, trial and rollback, recovery; `/updates`; `ota-pack` | Done |
| 4 (2–8 Dec) | procfs and slog2 supervision, self-healing, least privilege, leak/malicious variants; security policy, rate limit, audit trail; **qcc build and QEMU run** (34/34 scenarios); tutorial (README §4) | Done; HAM path host-tested only (§9) |
| 5 (9–15 Dec) | MISRA C:2012 Mandatory/Required compliance checked with cppcheck (done, [`docs/misra.md`](docs/misra.md)); policy merged with `secpolgenerate` and booted enforced; video; Devpost text; optional TLS | In progress |

---

## 12. Risks and assumptions

| Risk | Mitigation | Status |
|---|---|---|
| qcc build reveals compile errors | QNX code is confined to thin platform layers; the logic is host-tested | Closed — 0 errors, 0 warnings |
| HAM not available in QNX Everywhere | Optional at build and run time; `waitpid()` + ping provide the same behaviour | Occurred — fallback used on the target |
| Security policy incomplete for OS services | Generated with `secpolgenerate`; without a policy, uid separation and dropped abilities still hold | Open |
| Judges cannot run hardware | QEMU is the reference target; scripts reproduce the full demo; `sovd-gateway-sim` runs without QNX | Mitigated |
| Scope creep | TLS, path trust and AI analysis are explicitly optional | Mitigated |
| ota-core, proxies and gateway all run as root, so the "ota uid" check (default 0) does not separate them | The security policy separates them by type; a dedicated ota-core uid and a non-root gateway are the next hardening step | Open |
| `name_open()`/`MsgSend()` to a worker cannot be bounded by a timeout (`_NTO_CHF_UNBLOCK`) | ota-core runs these calls in helper threads with a 200 ms wait; a hung call costs one blocked helper thread until the worker is killed | Mitigated |
| During the trial of a policy source (`vcu` for "parked", `bms` for its own SoC) the re-evaluated value comes from the version under test — the vehicle model has no independent source | The trusted gate is the check against the committed version at prepare and execute; during the trial a faulty source is caught by the other health checks, a malicious one can claim "parked". A production system would take the vehicle state from an independent, non-updatable source | Accepted |
| Verifying a 16 MiB package blocks ota-core and, through it, the single-threaded gateway | Verification runs in a background thread below ota-core's priority; ota-core answers once a request is validated, the gateway waits at most 5 s (`504`, the status resource shows the result) | Mitigated |

Assumptions about QNX behaviour:

| Assumption | Status |
|---|---|
| Denying all abilities after start-up (except `connection`) does not affect normal worker operation (message passing, shared memory, slog2, timers) | Confirmed on QNX 8.0 |
| slog2 buffer files are found under `/dev/shmem/slogger2` as `ecu_<app>_<slot>.<pid>` | Confirmed on QNX 8.0 (`-` in the buffer-set name becomes `_`) |
| Private mappings in `procfs_mapinfo` reflect heap growth | Confirmed on QNX 8.0 (the `MAP_ANON` mappings alone did not) |
| `ham_attach_self()` entity names can be reused after a worker dies, and HAM delivers notify pulses to a process of another uid | Open (HAM not available on the test image) |
| `name_attach()` registrations appear under `/dev/name/local/...` for `allow_attach` rules, and the policy compiles with `secpolcompile` | Open |

---

## 13. Public references

Only publicly available material is used for the SOVD part. No code is copied
from these sources; they are used to align resource names, entity relations
and HTTP semantics with the standard.

| Source | Used for |
|---|---|
| [ASAM SOVD datasheet](https://www.asam.net/standards/detail/sovd/), incl. the free *Release Presentation* and *Table of Contents* | API scope: entities, discovery, data, faults, logging, software update (automated / prepare / execute), OAuth-based authorization |
| [Eclipse OpenSOVD](https://github.com/eclipse-opensovd) — design document, `opensovd-core` routes and examples (Apache-2.0) | resource paths (`/sovd/v1`, `/apps`, `/components`, `/data`, `/faults`, `/logs`, `/updates/{id}/{prepare,execute,automated,status}`), `PUT` + `202 Accepted` + `Location` for updates, relations `hosts` / `is-located-on` / `depends-on` |
| [QNX OS 8.0 documentation](https://www.qnx.com/developers/docs/8.0/) | QNX APIs; the resource manager, `name_attach()` server loops and timer pulses follow the structure of the Library Reference examples; security policy language and abilities from the System Security Guide |
| [Monocypher 4.0.2](https://monocypher.org/) (CC-0 / BSD-2, vendored unmodified) | Ed25519 and SHA-512; verified against the RFC 8032 test vector in `tests/host/test_ota_pkg.c` |
