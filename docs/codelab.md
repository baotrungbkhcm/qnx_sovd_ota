# Codelab: Safe Automotive Over-the-Air Updates on QNX OS 8.0

**Update one vehicle function while the car keeps running and watch QNX roll back a bad
update in milliseconds.**

| | |
|---|---|
| **Duration** | ~90 min in total · ~45 min for Part 1 only (no QNX needed) |
| **Level** | Intermediate, you can read C and use a Linux shell |
| **You build** | A small "vehicle computer" with four isolated functions, a standard ASAM SOVD diagnostic API and an atomic A/B update manager |
| **Platform** | Linux host (or WSL) · QNX SDP 8.0.0 + QEMU `x86_64` and `qcc` 12.2.0 for Part 2 |
| **Source** | [`qnx-sovd-ota/`](../), reference docs in [README.md](../README.md), design in [DESIGN.md](../DESIGN.md) |
| **Demo video** | [youtu.be/GXEeuuXV7Ls](https://youtu.be/GXEeuuXV7Ls) (3 min) · QNX evidence map in [README §2.1](../README.md#21-qnx-products-used) |

---

## Contents

- **Getting started**
  - [1. Before you begin](#1-before-you-begin)
  - [2. The big picture (5 min)](#2-the-big-picture-5-min)
- **Part 1 — Learn the ideas in the simulator (Linux only)**
  - [3. Build and test (5 min)](#3-build-and-test-5-min)
  - [4. Start the simulated vehicle (5 min)](#4-start-the-simulated-vehicle-5-min)
  - [5. Talk SOVD like a diagnostic tester (5 min)](#5-talk-sovd-like-a-diagnostic-tester-5-min)
  - [6. Your first OTA update and why driving matters (10 min)](#6-your-first-ota-update-and-why-driving-matters-10-min)
  - [7. Break it on purpose: automatic rollback (10 min)](#7-break-it-on-purpose-automatic-rollback-10-min)
  - [8. Attack it: malicious, tampered and old packages (5 min)](#8-attack-it-malicious-tampered-and-old-packages-5-min)
- **Part 2 — Run it for real on QNX OS 8.0**
  - [9. Cross-compile with `qcc` (5 min)](#9-cross-compile-with-qcc-5-min)
  - [10. Boot a QNX target and deploy (10 min)](#10-boot-a-qnx-target-and-deploy-10-min)
  - [11. Look inside with QNX tools (10 min)](#11-look-inside-with-qnx-tools-10-min)
  - [12. Swap a process under an open file descriptor (10 min)](#12-swap-a-process-under-an-open-file-descriptor-10-min)
  - [13. OTA, rollback and self-healing on the target (10 min)](#13-ota-rollback-and-self-healing-on-the-target-10-min)
  - [14. Grade your run (5 min)](#14-grade-your-run-5-min)
- **Finishing up**
  - [15. Bonus challenge: ship your own update](#15-bonus-challenge-ship-your-own-update)
  - [16. Wrap-up](#16-wrap-up)

---

## 1. Before you begin

### What you will learn

By the end of this codelab you will be able to explain and demonstrate how QNX makes
software updates on a vehicle computer safe:

1. **Isolation** — why each vehicle function runs as its own QNX process, with its own
   priority, CPU, user id and address space.
2. **Resource managers** — how a stable path such as `/dev/ecu/bms` can hide which process
   actually answers, so the process can be swapped **without clients noticing**.
3. **Native message passing** — how `MsgSend()` with a kernel timeout keeps one hung process
   from blocking anyone else.
4. **Atomic A/B updates** — install next to the old version, try it, then commit with one
   atomic `rename()` or roll back.
5. **Supervision** — how crashes, hangs, missed deadlines, memory leaks and security
   violations are detected with `waitpid()`, procfs, slog2 and timers.
6. **Defence in depth** — signatures, anti-rollback counters, per-process uids and dropped
   privileges, all behind the standard **ASAM SOVD** REST API.

### What you need

| For | Requirement | Check with |
|---|---|---|
| Part 1 | Linux (or Windows + WSL2), `gcc` or `clang`, CMake ≥ 3.16, Python 3, `curl`, `git`, a browser | `cmake --version && python3 --version` |
| Part 2 | QNX SDP 8.0.0 ([free QNX Everywhere licence](https://www.qnx.com/products/everywhere/)), QEMU, an SSH key | `ls ~/qnx800/qnxsdp-env.sh` |

**Tested environment** (recorded in [`diag/20261212-182930/01-env.log`](../diag/20261212-182930/01-env.log)):

| Item | Verified with |
|---|---|
| QNX | QNX SDP 8.0.0 (target kernel `QNX 8.0.0 2025/07/30`) |
| Target | QEMU `x86_64` VM from `mkqnximage`, 4 vCPUs |
| Cross toolchain | `qcc` 12.2.0, variant `gcc_ntox86_64`, via [`cmake/qnx-toolchain.cmake`](../cmake/qnx-toolchain.cmake) |
| Host | Ubuntu 24.04.2 LTS (x86_64, in VirtualBox), CMake 3.22.1, GCC 13.3.0, Python 3.12.3 |
| Raspberry Pi 4 | `aarch64le` builds, not yet tested on physical hardware |

> [!TIP]
> No QNX licence yet? Do **Part 1** now. Every scenario of the update engine runs in the
> simulator with the same C code, so you can learn all the concepts first.

### How to read this codelab

- 🖥️ **Host** — run in a terminal on your Linux machine.
- 🎯 **Target** — run in a shell on the QNX target (`ssh root@$TARGET_IP`).
- 🖱️ **Web app** — the same action done by clicking in the dashboard (optional; both use the
  same SOVD API, so you can mix them freely).
- ✅ **Checkpoint** — what you should see before moving on.
- 💡 **What just happened** — the explanation behind the output.

**Commands or clicks — pick one.** The 🖥️/🎯 commands are run **manually**, one block at a
time. When a step also has a 🖱️ **Web app** paragraph, it describes an **alternative** way to do
the same action: either type the commands **or** click in the dashboard, not both (doing both
would, for example, install the same update twice). You can also mix them — start an update
with `curl` and watch it in the dashboard. Steps that only work from a shell (QNX tools in
Steps 11–12, injecting a crash in Step 13b) say so explicitly.

---

## 2. The big picture (5 min)

A modern car runs many functions on one central computer. Some are **safety-critical**
(braking, battery management, airbag, ...), others are **comfort** (climate control, ...). We want to update one of
them over the air without rebooting the computer and without endangering the others.

In this project the car has four functions. Each one is a separate QNX process:

| Function | Does | Criticality | May update when |
|---|---|---|---|
| `vcu` | Vehicle state: gear, speed | safety | parked |
| `adas` | Emergency-brake control loop (`SCHED_FIFO` 50) | safety | parked |
| `bms` | Battery: state of charge, voltage, current | safety | parked **and** battery ≥ 20 % |
| `hvac` | Climate control | comfort | always, even while driving |

Five building blocks make it work:

```mermaid
flowchart TB
    subgraph HOST["🖥️ Development host"]
        direction LR
        CLIENT["<b>SOVD client</b><br/>dashboard · curl · diag_scenarios.py"]
        PACK["<b>ota-pack</b><br/>signs .vpkg packages (Ed25519)"]
    end

    subgraph TARGET["🎯 QNX OS 8.0 target"]
        direction TB
        GW["<b>sovd-gateway</b><br/>ASAM SOVD REST API · port 8080"]
        OTA["<b>ota-core</b><br/>verify · install · supervise<br/>commit or roll back"]

        subgraph APP["One vehicle function, e.g. bms (same for vcu, adas, hvac)"]
            direction TB
            PX["<b>service-proxy</b><br/>resource manager · /dev/ecu/bms"]
            subgraph SLOTS["A/B slots"]
                direction LR
                WA["<b>ecu-worker · slot A</b><br/>current version"]
                WB["<b>ecu-worker · slot B</b><br/>new version on trial"]
            end
        end
    end

    CLIENT -- "HTTP / JSON" --> GW
    PACK -. "signed package" .-> OTA
    GW -- "update requests<br/>status" --> OTA
    GW -- "read data<br/>set signals" --> PX
    OTA -- "switch slot" --> PX
    OTA -- "spawn · freeze<br/>resume · kill" --> SLOTS
    PX == "MsgSend()<br/>active slot" ==> WA
    PX -. "after the<br/>switch" .-> WB

    classDef host fill:#f4f6f8,stroke:#8a96a3,color:#1f2933
    classDef core fill:#e8f1ff,stroke:#3b6fd8,color:#0b2e6b
    classDef current fill:#e7f7ec,stroke:#2f9e5b,color:#0f3d22
    classDef trial fill:#fff6e0,stroke:#d99a00,color:#4d3600
    class CLIENT,PACK host
    class GW,OTA,PX core
    class WA current
    class WB trial
```

- **`ecu-worker`** — the vehicle function itself. Version A and version B are two processes.
- **`service-proxy`** — owns the path `/dev/ecu/<app>` and forwards every request to the
  active worker. It can switch from A to B while clients keep their file descriptors.
- **`ota-core`** — verifies packages, installs into the inactive slot, supervises the trial
  and commits or rolls back.
- **`sovd-gateway`** — the only network entry point: an ASAM SOVD REST API and a dashboard.
- **`ota-pack`** — the "OEM" tool on your host that signs update packages (Ed25519).

The update life cycle you will exercise over and over:

```mermaid
stateDiagram-v2
    direction LR
    state "Verify" as Verify
    state "Install in slot B" as Install
    state "Trial (health window)" as Trial
    state "Committed · B active" as Commit
    state "Rolled back · A active" as Rollback
    state "Rejected · nothing changed" as Rejected

    [*] --> Verify: SOVD update request
    Verify --> Rejected: bad signature · downgrade · policy
    Verify --> Install: package OK
    Install --> Trial: freeze A · start B · switch proxy to B
    Trial --> Commit: healthy for the whole window
    Trial --> Rollback: crash · hang · deadline · leak · error log · security
    Commit --> [*]: atomic rename() · stop A
    Rollback --> [*]: switch back to A · resume A · kill B
    Rejected --> [*]

    note right of Trial
        Slot A is frozen but still
        resident in memory
    end note

    classDef ok fill:#e7f7ec,stroke:#2f9e5b,color:#0f3d22
    classDef bad fill:#fdecec,stroke:#d64545,color:#5c1111
    classDef busy fill:#fff6e0,stroke:#d99a00,color:#4d3600
    class Commit ok
    class Rollback,Rejected bad
    class Trial busy
```

> [!NOTE]
> The key safety property: **until the commit, version A is still running (frozen) in
> memory.** Rolling back is just "switch the proxy back and resume A" — no reinstall, no
> reboot. That is why rollbacks take milliseconds.

---

# Part 1 — Learn the ideas in the simulator

## 3. Build and test (5 min)

🖥️ **Host**

```sh
git clone https://github.com/baotrungbkhcm/qnx_sovd_ota.git qnx-sovd-ota
cd qnx-sovd-ota
cmake -S . -B build-host -DCMAKE_BUILD_TYPE=Debug
cmake --build build-host -j
ctest --test-dir build-host --output-on-failure
```

✅ **Checkpoint**

```text
100% tests passed, 0 tests failed out of 11
```

💡 **What just happened** — The update engine (`ota_engine.c`), package verifier
(`ota_pkg.c`), A/B store (`ota_store.c`) and SOVD API (`sovd_api.c`) are portable C11. On
QNX they call a thin platform layer
([`platform_qnx.c`](../qnx-target/ota-core/platform_qnx.c)); on Linux the same code runs
against simulated workers ([`host/sim/fleet_sim.c`](../host/sim/fleet_sim.c)). The tests
you just ran cover the logic you will use for the rest of Part 1.

💡 **Optional: MISRA C check** — the production C code follows the MISRA C:2012 Mandatory
and Required rules. With cppcheck installed (`sudo apt install cppcheck`), run
`scripts/misra-check.sh`; it should print
`misra-check: 26 file(s), no Mandatory/Required findings`. The justified deviations are in
[`misra.md`](misra.md).

---

## 4. Start the simulated vehicle (5 min)

First create a signing key and the signed demo packages, then start the simulator.

🖥️ **Host**

```sh
mkdir -p /tmp/sovd-demo/packages
scripts/make-demo-packages.sh build-host/ota-pack /tmp/sovd-demo/packages
build-host/sovd-gateway-sim --port=8080 --www=host/dashboard \
    --ota-root=/tmp/sovd-demo --ota-pubkey=keys/ota.pub
```

✅ **Checkpoint**

- The script prints `public key: .../keys/ota.pub` and lists 10 `.vpkg` files.
- Open <http://localhost:8080/> — the **SOVD OTA Console** shows an overview strip (vehicle,
  battery, function health, faults, updates, platform) and one card per function: `adas`,
  `bms`, `hvac` and `vcu`, each with **slot A** marked *serving* at version `1.0.0-sim`.

![SOVD OTA Console right after start: overview strip and function cards, slot A serving everywhere](images/dashboard-overview.png)

<details>
<summary>🖱️ <b>A quick tour of the web app</b></summary>

| Area | What it shows |
|---|---|
| **Top bar** | Gateway version, backend (*simulation* or *QNX target*), connection status, theme toggle and ⚙ connection settings (gateway URL, bearer token) |
| **Overview** | Vehicle speed and gear, battery state of charge, function health, active faults, update progress, platform |
| **Vehicle functions** | One card per app: the two **A/B slots** (*serving*, *trial*, *frozen standby*), PID, cycle time, last hot-swap time, live signals (writable ones have a **Set** field), OTA counters, last rollback reason, fault memory |
| **Software updates** | Every offered package with status, progress and error code, and the **Prepare** / **Execute** / **Install** buttons |
| **Activity** | *Audit trail* and *System logs* (slog2) tabs |

</details>

> [!IMPORTANT]
> `keys/ota.key` is the **secret** signing key. It is git-ignored; never commit it. The
> vehicle (here: the simulator) only receives the public key `keys/ota.pub`.

Keep the simulator running. Open a **second terminal** in the same directory and define
three helpers that you will reuse until the end of the codelab:

🖥️ **Host (second terminal)**

```sh
B=http://localhost:8080/sovd/v1
put() { curl -s -X PUT -H 'Content-Type: application/json' -d "$2" $B/$1; echo; }
st()  { curl -s $B/updates/$1/status; echo; }
```

| Helper | Meaning | Example |
|---|---|---|
| `$B` | Base URI of the SOVD API | `curl $B/apps` |
| `put <path> <json>` | Write a value | `put apps/vcu/data/gear '{"data":"D"}'` |
| `st <package>` | Show the status of an update | `st hvac-1.1.0` |

---

## 5. Talk SOVD like a diagnostic tester (5 min)

ASAM SOVD (Service-Oriented Vehicle Diagnostics) is the REST successor of classic UDS
diagnostics. Workshops, factories and OTA back ends all use the same resources: *apps*,
*data*, *faults*, *logs* and *updates*.

🖥️ **Host (manual)** — the same information is shown in the dashboard; the commands show the
raw SOVD resources behind it.

```sh
curl $B/apps                    # which functions exist?
curl $B/apps/bms/data/soc_pct   # read one signal
curl $B/apps/vcu/data           # list all signals of vcu
curl $B/updates                 # which update packages are offered?
```

✅ **Checkpoint**

```json
{"items":[{"id":"adas",...},{"id":"bms",...},{"id":"hvac",...},{"id":"vcu",...}]}
{"id":"soc_pct","data":72.4371}
{"items":[{"id":"gear",...},{"id":"target_speed_kph",...},{"id":"speed_kph",...},{"id":"parked",...}, ...]}
{"items":["adas-1.1.0-hang","adas-1.1.0-latency","adas-1.1.0-leak","adas-1.1.0-malicious",
          "adas-1.1.0-segv","bms-1.1.0","hvac-1.0.9-old","hvac-1.1.0","hvac-1.1.0-tampered","vcu-1.1.0"]}
```

Now get the full picture of one function in a single call (a vendor extension of this
project):

```sh
curl $B/apps/bms/x-qnx-snapshot
```

Look for `"version":"1.0.0"`, `"slot":"A"`, the live `signals`, and the `proxy` and `ota`
sections — you will watch these fields change in the next steps.

---

## 6. Your first OTA update and why driving matters (10 min)

Each sub-step below gives the 🖥️ commands first and then the 🖱️ web app clicks for the same
action. Do **one** of the two per sub-step.

### 6a. Drive the car

🖥️ **Host (manual)**

```sh
put apps/vcu/data/target_speed_kph '{"data":40}'
put apps/vcu/data/gear '{"data":"D"}'
sleep 5; curl $B/apps/vcu/data/speed_kph       # wait until "data" is above 0
```

> [!TIP]
> The policy uses the `parked` signal, which is `1` only in gear `P` **and** at standstill.
> It drops to `0` as soon as you leave `P`, so the next step is rejected even before the
> car moves. The engine also re-checks the policy during every trial: if the vehicle leaves
> Park while a safety function is on trial, the update is rolled back with `OTA-0011`
> ("vehicle state changed during the update").

🖱️ **Or in the web app** (instead of the commands) — on the `vcu` card type `40` into
**Target Speed**, press **Set**, then click gear **D**. The *Vehicle* tile at the top changes to *driving*.

### 6b. Try to update a safety function while driving

🖥️ **Host (manual)**

```sh
curl -X PUT $B/updates/bms-1.1.0/automated; sleep 2; st bms-1.1.0
```

✅ **Checkpoint** — rejected before anything was installed:

```json
{"phase":"prepare","status":"failed","progress":40,"step":"checking preconditions",
 "error":{"error_code":"precondition-not-fulfilled","vendor_code":"OTA-0010",
          "message":"safety function: vehicle must be parked (gear P, standstill)"}}
```

🖱️ **Or in the web app** (instead of the command) — click **Install** on `bms-1.1.0` in
*Software updates*. A red notification
reports the same `OTA-0010`:

![Driving at 40 km/h: installing bms-1.1.0 is rejected with OTA-0010](images/dashboard-driving-rejected.png)

### 6c. Update a comfort function while driving

🖥️ **Host (manual)**

```sh
curl -X PUT $B/updates/hvac-1.1.0/automated
for i in 1 2 3 4 5; do sleep 3; st hvac-1.1.0; done
```

✅ **Checkpoint** — you can watch the trial progress, then the commit:

```json
{"phase":"execute","status":"inProgress","progress":48,"step":"trial: healthy for 2 of 10 s"}
{"phase":"execute","status":"inProgress","progress":87,"step":"trial: healthy for 8 of 10 s"}
{"phase":"execute","status":"completed","progress":100,"step":"committed, slot B active"}
```

🖱️ **Or in the web app** (instead of the commands) — click **Install** on `hvac-1.1.0`.
While the trial runs, the `hvac` card is
outlined in purple: the new version serves from **slot B (trial)** and the old one waits
in **slot A (frozen standby)**, ready for an instant rollback.

<p align="center"><img src="images/dashboard-hvac-trial.png" alt="hvac card during the trial: slot A frozen standby, slot B trial 1.1.0" width="480"></p>

### 6d. Park, then update the battery manager

🖥️ **Host (manual)**

```sh
put apps/vcu/data/target_speed_kph '{"data":0}'
sleep 5; curl $B/apps/vcu/data/speed_kph       # repeat until "data":0
put apps/vcu/data/gear '{"data":"P"}'
curl -X PUT $B/updates/bms-1.1.0/automated; sleep 15; st bms-1.1.0
curl $B/apps/bms/x-qnx-snapshot
```

✅ **Checkpoint** — the snapshot now shows:

```json
{"id":"bms","version":"1.1.0","slot":"B","role":"active", ...
 "signals":{"soc_pct":{"value":65.4562,...}, ...},
 "proxy":{"active_slot":"B","connected":true, ... "forward_errors":0, ...},
 "ota":{"state":"idle","active_slot":"B","active_version":"1.1.0","security_version":2, ...}}
```

🖱️ **Or in the web app** (instead of the commands) — set **Target Speed** to `0`, wait for
**Speed** `0`, click **P**, then
**Install** `bms-1.1.0`. The card ends with **slot B serving 1.1.0**, **Security v2** and
**Commits 1**, and *State of Charge* simply continues:

<p align="center"><img src="images/dashboard-bms-committed.png" alt="bms card after the commit: slot B serving 1.1.0, security version 2" width="480"></p>

💡 **What just happened**

1. `ota-core` verified the Ed25519 signature, the SHA-512 hash of every file, the
   anti-rollback counter and the vehicle policy.
2. It installed the payload into the **inactive** slot B.
3. It **froze** slot A, which wrote its live state into shared memory and stayed resident.
4. It started slot B, which **restored** that state, so `soc_pct` continued smoothly
   instead of resetting to a default.
5. It switched the proxy to B and supervised B for the 10-second health window.
6. It **committed** with one atomic `rename()` of the slot pointer, raised the security
   counter to `2`, and stopped A.

> [!NOTE]
> **Power-loss safety:** steps 1–5 never touch the committed pointer. If power fails at any
> moment before step 6, the car boots the old version. After step 6, it boots the new one.
> There is no state in between.

---

## 7. Break it on purpose: automatic rollback (10 min)

The demo includes four **signed** but faulty versions of `adas`. Keep the dashboard open
while you run them: on the `adas` card, slot B turns purple (*trial*) while slot A shows
*frozen standby*; seconds later slot A is *serving* again and a red callout names the
rollback code. `vcu`, `bms` and `hvac` are never affected.

🖥️ **Host (manual)**

```sh
for p in adas-1.1.0-segv adas-1.1.0-hang adas-1.1.0-latency adas-1.1.0-leak; do
    curl -s -X PUT $B/updates/$p/automated >/dev/null; sleep 8; echo "$p:"; st $p
done
```

🖱️ **Or in the web app** (instead of the loop) — click **Install** on each `adas-1.1.0-…`
package (the **ADAS** filter chip narrows the table), waiting until the previous one has
finished.

✅ **Checkpoint** — every update is rolled back with a precise reason:

```text
adas-1.1.0-segv:    OTA-0020  "trial worker terminated by signal 11"
adas-1.1.0-hang:    OTA-0021  "no answer for 601 ms"
adas-1.1.0-latency: OTA-0022  "49 real-time deadline misses in 542 cycles during trial (allowed 3)"
adas-1.1.0-leak:    OTA-0022  "memory grew by 2080 KiB during trial (limit 2048 KiB)"
```

Then confirm the result:

```sh
curl $B/apps/adas/x-qnx-snapshot   # still version 1.0.0 in slot A; see ota.last_rollback_us
curl $B/apps/adas/faults           # each rollback stored as a confirmed fault (DTC)
```

<table>
<tr>
<td align="center"><img src="images/dashboard-adas-trial.png" alt="adas card during a faulty trial" width="400"><br><sub>During a trial: slot B <i>trial</i>, slot A <i>frozen standby</i></sub></td>
<td align="center"><img src="images/dashboard-adas-rollback.png" alt="adas card after four rollbacks" width="400"><br><sub>After the rollbacks: slot A serving, <b>Rollbacks 4</b>, reason and fault memory</sub></td>
</tr>
</table>

💡 **What just happened** — each fault is caught by a different detector. On QNX they map
directly to OS facilities:

| Fault | Detector | QNX facility | Measured rollback on QEMU |
|---|---|---|---|
| Crash | trial process exits | `waitpid()` (or a HAM death pulse) | 4.3 ms |
| Hang | no reply to pings | `MsgSend()` + `TimerTimeout()` | 3.6 ms |
| Missed deadlines | late control cycles | `SCHED_FIFO` + `clock_nanosleep(TIMER_ABSTIME)` | 4.7 ms |
| Memory leak | private memory grows > 2 MiB | procfs `DCMD_PROC_MAPINFO` | 4.0 ms |

The rollback restores service **first** and cleans up afterwards
([`ota_engine.c`](../qnx-target/ota-core/ota_engine.c)):

```c
e->p.proxy_switch(e->p.ctx, a->app, a->rec.active_slot);         /* back to the old slot */
e->p.control(e->p.ctx, a->app, a->rec.active_slot, ECU_CTL_RESUME);
e->p.kill(e->p.ctx, a->trial_pid, 1);                             /* then kill the trial */
```

<details>
<summary>🧠 <b>Check your understanding:</b> why does a rollback take milliseconds and not seconds?</summary>

Because nothing has to be reinstalled or restarted. During the trial, version A is still
running — only *frozen* — and the proxy still knows its channel. Rolling back is two
messages: "switch the proxy back to A" and "resume A". Killing the faulty trial happens
afterwards and does not delay the service.
</details>

<details>
<summary>🧠 <b>Check your understanding:</b> why does a hung trial not block the dashboard?</summary>

Every request to a worker goes through `MsgSend()` armed with `TimerTimeout()`. If the
worker does not reply in time, the kernel unblocks the sender with an error. The proxy and
`ota-core` therefore never wait forever, and `ota-core` uses the missing reply as the hang
signal (`OTA-0021`).
</details>

---

## 8. Attack it: malicious, tampered and old packages (5 min)

A valid signature proves **who** built a package, not that it is **safe**.
`adas-1.1.0-malicious` is correctly signed, but tries to `kill()` the other vehicle
functions.

🖥️ **Host (manual)**

```sh
curl -X PUT $B/updates/adas-1.1.0-malicious/automated; sleep 8; st adas-1.1.0-malicious
curl -X PUT $B/updates/hvac-1.1.0-tampered/prepare;    sleep 1; st hvac-1.1.0-tampered
curl -X PUT $B/updates/hvac-1.0.9-old/prepare;         sleep 1; st hvac-1.0.9-old
curl $B/x-qnx-audit                                    # who asked for what, and the result
```

✅ **Checkpoint**

| Package | Code | Message |
|---|---|---|
| `adas-1.1.0-malicious` | `SEC-0001` | `security: kill(bms pid …) denied: Operation not permitted` → rolled back |
| `hvac-1.1.0-tampered` | `OTA-0002` | `SHA-512 mismatch for payload/ecu-worker` (one byte flipped) |
| `hvac-1.0.9-old` | `OTA-0003` | `security version 0 is lower than installed …` (downgrade attack) |

🖱️ **Or in the web app** (instead of the commands) — **Install** `adas-1.1.0-malicious`,
then **Prepare** `hvac-1.1.0-tampered` and `hvac-1.0.9-old`. The *Software updates* table now tells the story of Part 1 at a glance:

![Software updates: committed, rolled back and rejected packages with their codes](images/dashboard-updates.png)

The **Activity** panel shows the audit trail (who asked, what happened) and in *System
logs*, filtered to `ADAS`, the three `kill()` calls the kernel refused:

![Audit trail tab](images/dashboard-audit.png)

![System logs filtered to adas: kill() denied with Operation not permitted](images/dashboard-logs.png)

💡 **What just happened** — three independent layers:

```mermaid
flowchart LR
    PKG(["Signed update<br/>package"]) --> L1{"Signature and<br/>SHA-512 valid?"}
    L1 -- no --> R1["❌ Rejected<br/>OTA-0001 / OTA-0002"]
    L1 -- yes --> L2{"Newer than the<br/>installed version?"}
    L2 -- no --> R2["❌ Rejected<br/>OTA-0003"]
    L2 -- yes --> L3["Trial runs under its own uid<br/>procmgr abilities dropped"]
    L3 --> L4["Trial calls kill() on bms<br/>kernel returns EPERM, denial logged"]
    L4 --> L5{"Denied operation<br/>in the trial log?"}
    L5 -- yes --> R3["↩️ Rolled back<br/>SEC-0001"]
    L5 -- no --> OK["✅ Health checks<br/>continue"]

    classDef check fill:#e8f1ff,stroke:#3b6fd8,color:#0b2e6b
    classDef stop fill:#fdecec,stroke:#d64545,color:#5c1111
    classDef good fill:#e7f7ec,stroke:#2f9e5b,color:#0f3d22
    class L1,L2,L5 check
    class R1,R2,R3,L4 stop
    class OK,L3 good
```

1. **Containment:** `ota-core` starts every worker under its own uid (`1101`–`1104`) with root
   abilities locked, and the worker drops all remaining `procmgr` abilities at start-up, so
   the kernel answers `EPERM` to `kill()`.
2. **Detection:** the denied operation is logged; `ota-core` reads the trial's log and rolls
   back immediately with `SEC-0001`.
3. **Cryptography and versioning:** the tampered and old packages never reach a slot.

🎉 **Part 1 complete.** You have seen the full update life cycle. Stop the simulator with
`Ctrl+C`. In Part 2 you will see the **same scenarios on a real QNX kernel**, plus things a
simulator cannot show: resource managers, real-time scheduling and live process swaps.

---

# Part 2 — Run it for real on QNX OS 8.0

## 9. Cross-compile with `qcc` (5 min)

🖥️ **Host**

```sh
source ~/qnx800/qnxsdp-env.sh
cmake -S . -B build-qnx-x86_64 -DCMAKE_TOOLCHAIN_FILE=cmake/qnx-toolchain.cmake \
      -DQNX_ARCH=x86_64 -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-qnx-x86_64 -j
```

✅ **Checkpoint** — the configure output reports the optional QNX libraries, for example:

```text
-- HAM supervision disabled (libham not found or OTA_USE_HAM=OFF)
-- secpol spawn types enabled (.../x86_64/lib/libsecpol.so)
```

Both are optional: without HAM, `ota-core` supervises with `waitpid()` and bounded pings.
Use `-DQNX_ARCH=aarch64le` for a Raspberry Pi 4 (supported by the toolchain file, but not yet
tested on physical hardware; the rest of this codelab uses the verified QEMU `x86_64` target).

💡 **What just happened** — [`cmake/qnx-toolchain.cmake`](../cmake/qnx-toolchain.cmake)
selects `qcc` from `$QNX_HOST` with the target `gcc_nto<arch>` and the `$QNX_TARGET` sysroot. On QNX, the build links
`slog2`, `socket`, and when found `ham` and `secpol`, and builds the QNX-only programs
`service-proxy`, `ecu-worker` (plus its fault-injection variants) and `ecuctl`.

---

## 10. Boot a QNX target and deploy (10 min)

🖥️ **Host** — create a QEMU image with 4 CPUs (workers pin their real-time loops to CPUs 1–3):

```sh
mkdir -p ~/qnx-vm && cd ~/qnx-vm
mkqnximage --type=qemu --arch=x86_64 --ssh-ident=$HOME/.ssh/id_rsa.pub --build
sed -i 's/-smp [0-9]*/-smp 4/' output/build/qemu_options
mkqnximage --run=-h
TARGET_IP=$(mkqnximage --getip)
ssh root@$TARGET_IP uname -a
```

✅ **Checkpoint**

```text
QNX vm1 8.0.0 2025/07/30-19:24:08EDT x86pc x86_64
```

> [!WARNING]
> **QNX 8.0.5:** if `sshd` crashes with `Memory fault (core dumped)` or closes the connection
> immediately, apply the `sshd-auth` + `UsePAM no` fix from
> [README §6 Troubleshooting](../README.md#6-troubleshooting-and-factory-reset).

🖥️ **Host** — back in the repository, deploy. The script builds for QNX, signs the demo
packages with the **real** QNX worker binaries and copies everything to `/data/sovd`:

```sh
cd -    # back to qnx-sovd-ota
scripts/deploy.sh "$TARGET_IP" x86_64
```

🎯 **Target** — start the services:

```sh
ssh root@$TARGET_IP
export PATH=/data/sovd/bin:$PATH
start-ecus.sh
```

✅ **Checkpoint** — `start-ecus.sh` ends by listing `/dev/ecu` (`adas bms hvac vcu`) and
printing `http://<target-ip>:8080/`. Open that URL in your host browser: it is the same
dashboard as in Part 1, but the top bar now says **QNX TARGET** and every card is a real QNX
process (PIDs and uptimes come from the target).

---

## 11. Look inside with QNX tools (10 min)

🎯 **Target (manual)** — independent one-liners for looking around; run any of them, in any
order. `pidin`, `ls`, `cat` and `slog2info` show QNX internals that only a target shell can
see; the two `vcu` lines (drive, then try Park) can also be done in the web app (see below).

```sh
pidin -p ecu-worker                         # one process per function
ls /dev/ecu                                 # paths registered by the four proxies
ls /dev/name/local/ecu/*                    # private worker channels (A, and B during a trial)
cat /dev/ecu/bms                            # a JSON snapshot, served by a process
echo "target_speed_kph=50; gear=D" > /dev/ecu/vcu
ecuctl set vcu gear=P                       # rejected: the vehicle is moving
slog2info -b ota-core | tail                # decisions of the update manager
```

✅ **Checkpoint** — `pidin` shows real-time threads at their configured priorities
(`f` = `SCHED_FIFO`, `r` = `SCHED_RR`):

```text
     pid tid name                         prio STATE
10715168   2 data/sovd/bin/ecu-worker      50f NANOSLEEP      <- adas control loop
10719268   1 data/sovd/bin/service-proxy   10r RECEIVE        <- proxy waiting in MsgReceive()
```

…and `ecuctl set vcu gear=P` is rejected, because the interlock lives in the worker
itself, not in the user interface. 🖱️ Clicking **P** on the `vcu` card while moving is refused
in exactly the same way — the gateway writes to the same `/dev/ecu/vcu`:

<p align="center"><img src="images/dashboard-vcu-interlock.png" alt="vcu card while driving: Park refused with precondition-not-fulfilled" width="520"></p>

💡 **What just happened** — two QNX mechanisms carry the whole design:

**1. Resource managers.** `/dev/ecu/bms` is not a file. `service-proxy` registers the path
with the process manager, and every `open()`, `read()`, `write()` and `devctl()` on it
becomes a message to the proxy
([`service-proxy/main.c`](../qnx-target/service-proxy/main.c)):

```c
iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
io_funcs.read   = io_read;
io_funcs.write  = io_write;
io_funcs.devctl = io_devctl;
iofunc_attr_init(&attr, S_IFCHR | 0644, NULL, NULL);
resmgr_attach(dpp, &rattr, "/dev/ecu/bms", _FTYPE_ANY, 0, &connect_funcs, &io_funcs, &attr);
```

The gateway discovers functions simply by listing `/dev/ecu` — no configuration file.

**2. Bounded message passing.** Each worker publishes a private channel with
`name_attach()`; the proxy connects with `name_open()` and forwards each request with a
kernel timeout, so a hung worker can never block a client:

```c
TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &timeout, NULL);
return MsgSend(coid, smsg, slen, rmsg, rlen);
```

---

## 12. Swap a process under an open file descriptor (10 min)

This is the heart of "zero-disconnect" updates. On QNX, a client's file descriptor is bound
to the **server that handled `open()`** — here, the proxy. The proxy stays alive and only
replaces its connection to the worker (`do_switch()` in
[`service-proxy/main.c`](../qnx-target/service-proxy/main.c)):

```c
coid = connect_slot(req->slot, timeout_ms);   /* name_open + ping of the new worker */
if (g_coid != -1) name_close(g_coid);
g_coid = coid;
g_status.active_slot = req->slot;
```

Only `ota-core` may request a switch: the proxy checks the caller's effective uid with
`ConnectClientInfo()` — a credential provided by the kernel, not by the client. In this step
you play the role of `ota-core` with `ecuctl`, running as `root`.

```mermaid
sequenceDiagram
    autonumber
    participant C as Client<br/>(ecuctl watch, one fd)
    participant P as service-proxy<br/>/dev/ecu/bms
    participant U as Controller<br/>(ota-core or ecuctl)
    participant A as ecu-worker<br/>slot A
    participant S as /dev/shmem<br/>ecu_bms_A
    participant B as ecu-worker<br/>slot B

    C->>P: open("/dev/ecu/bms") · fd is bound to the proxy
    loop every 50 ms
        C->>P: read(fd)
        P->>A: MsgSend() with TimerTimeout()
        A-->>P: reply
        P-->>C: JSON data
    end
    U->>A: freeze
    A->>S: write state snapshot (seqlock + CRC)
    Note over A: frozen, still resident (hot standby)
    U->>B: start slot B
    S-->>B: restore state snapshot
    U->>P: switch to slot B
    P->>P: ConnectClientInfo() · caller authorised?
    P->>B: name_open() + ping
    Note over P: replace connection id · about 40 µs
    C->>P: read(fd) · same fd, no reconnect
    P->>B: MsgSend() with TimerTimeout()
    B-->>P: reply
    P-->>C: JSON data · errors=0
```

🎯 **Target (manual, shell only)** — `ecuctl` bypasses `ota-core`, so this step has no web
app equivalent; the dashboard only shows the effect on the `bms` card. Run the commands in
order to do a manual swap while a client keeps **one** file descriptor open:

```sh
ecuctl watch bms 50 300 &            # client: one read every 50 ms for 15 s, same fd
ecuctl control bms A freeze          # A saves its state to shared memory, stays resident
ecu-worker --config=/data/sovd/etc/ecu/bms.conf --slot=B --role=trial &
ecuctl switch bms B                  # clients are now served by B
ecuctl status bms
ecuctl switch bms A && ecuctl control bms A resume
kill %2; wait %1                     # stop worker B, wait for the watcher
```

✅ **Checkpoint** — the swap takes microseconds and the client sees no error:

```text
app=bms active_slot=B connected=1 switches=2 forwards=485 errors=0 last_switch_us=40.6
bms watch done: samples=300 errors=0 slot_changes=2
```

💡 **What just happened** — 300 reads on one file descriptor, two process changes,
**zero errors**. The battery values continued across the swap because B restored the
snapshot that A wrote to `/dev/shmem/ecu_bms_A` (read-only for B), protected by a sequence lock and a CRC
([`common/ecu_state.c`](../qnx-target/common/ecu_state.c)).

> [!IMPORTANT]
> Always switch back to slot A as shown, so that `ota-core`'s view of the system stays
> correct. `/data/sovd/bin/smoke-test.sh` runs this whole step automatically.

---

## 13. OTA, rollback and self-healing on the target (10 min)

🖥️ **Host** — point the helpers at the target and offer the demo packages. The `ssh … cp`
line is needed in any case (it makes the packages appear in the web app too); the helper
lines are only needed if you use the command line.

```sh
B=http://$TARGET_IP:8080/sovd/v1
put() { curl -s -X PUT -H 'Content-Type: application/json' -d "$2" $B/$1; echo; }
st()  { curl -s $B/updates/$1/status; echo; }
ssh root@$TARGET_IP 'cp /data/sovd/demo-packages/*.vpkg /data/sovd/packages/'
```

### 13a. Replay Part 1 on QNX

Run the commands of [Step 6](#6-your-first-ota-update-and-why-driving-matters-10-min),
[Step 7](#7-break-it-on-purpose-automatic-rollback-10-min) and
[Step 8](#8-attack-it-malicious-tampered-and-old-packages-5-min) again, unchanged — or do
the same clicks in the web app at `http://$TARGET_IP:8080/`. You will get the same codes —
but now:

- each version is a real process started with `posix_spawn()` under its own uid;
- the crash is a real `SIGSEGV` caught by `waitpid()`;
- the leak is measured from `/proc/<pid>` and the security violation is read from slog2;
- the malicious `kill()` is refused by the QNX kernel itself.

While an update is in its trial window, run `pidin -p ecu-worker` on the target: you will
see **both** slots of the same function alive at the same time.

### 13b. Self-healing after commit

Supervision does not end with the commit. Crash the committed `hvac` version:

🖥️ **Host (manual, shell only)** — the dashboard cannot kill processes. 🖱️ You can watch the
result there: the `hvac` card gets a new PID, its **Restarts** counter goes up and the fault
memory shows `OTA-0026`/`OTA-0027`.

```sh
PID=$(curl -s $B/apps/hvac/data/pid | sed 's/.*"data":\([0-9]*\).*/\1/')
ssh root@$TARGET_IP kill -SEGV $PID
sleep 1; curl $B/apps/hvac/faults          # OTA-0026: restarted
curl $B/apps/hvac/data/pid                 # a new pid
```

Repeat with `kill -STOP $PID` (a hang) to see `OTA-0027`.

✅ **Checkpoint** (from a recorded run)

```text
hvac pid 1957916: SIGSEGV
faults: ECU-0001 OTA-0003 OTA-0026, new pid 2015260
hvac pid 2015260: SIGSTOP (hang)
faults: ECU-0001 OTA-0003 OTA-0026 OTA-0027, pid now 2039838
```

💡 More than 3 restarts within one minute → `OTA-0028`: `ota-core` stops restarting and
leaves the function stopped, so a broken version cannot loop forever.

---

## 14. Grade your run (5 min)

Reset the target to its factory state and let the grading script replay every scenario:

```sh
ssh root@$TARGET_IP /data/sovd/bin/return_to_factory_state.sh
ssh root@$TARGET_IP 'cp /data/sovd/demo-packages/*.vpkg /data/sovd/packages/'
python3 scripts/diag_scenarios.py $B
```

✅ **Checkpoint**

```text
PASS  adas-1.1.0-malicious: rolled back with SEC-0001
PASS  vcu unaffected by the adas updates
...
PASS  audit trail records requests with client identity

34/34 checks passed
```

> [!TIP]
> The same script also grades the simulator from Part 1: start it with a fresh `--ota-root`
> and run `python3 scripts/diag_scenarios.py http://localhost:8080/sovd/v1`.

Want a full evidence bundle (build, deploy, smoke test, scenarios, self-healing, `pidin`,
slog2 and audit trail)? Run `scripts/collect-report.sh "$TARGET_IP" x86_64`. A recorded
example is in [`diag/20261212-182930/`](../diag/20261212-182930/00-summary.md).

---

## 15. Bonus challenge: ship your own update

You are now the OEM release engineer. Build, sign and roll out `hvac-1.2.0`.

1. Sign the package on the host:

   ```sh
   build-host/ota-pack build --key=keys/ota.key --id=hvac-1.2.0 --app=hvac --version=1.2.0 \
       --security-version=3 --health-window=10 \
       --file=build-qnx-x86_64/stage/bin/ecu-worker-v2:ecu-worker -o hvac-1.2.0.vpkg
   build-host/ota-pack verify --pubkey=keys/ota.pub hvac-1.2.0.vpkg
   scp hvac-1.2.0.vpkg root@$TARGET_IP:/data/sovd/packages/
   ```

2. Drive the car (`target_speed_kph` 40, gear `D`) and install it:
   `curl -X PUT $B/updates/hvac-1.2.0/automated`.
3. Verify: `curl $B/apps/hvac/x-qnx-snapshot` shows version `1.2.0` and
   `security_version` `3`. Which slot is it in, and why?
4. Try to install `hvac-1.1.0` again. It must be rejected with `OTA-0003`.

<details>
<summary>💡 Answer to question 3</summary>

After the factory reset `hvac` ran in slot A. Step 14 installed `hvac-1.1.0` into slot B and
committed it, so B became active. Your `hvac-1.2.0` was installed into the now *inactive*
slot — **A** — and committed there. A/B updates always alternate.
</details>

---

## 16. Wrap-up

### What you achieved

- ✅ Built and tested an automotive update stack on Linux and cross-compiled it for QNX.
- ✅ Updated vehicle functions over ASAM SOVD while respecting the vehicle state.
- ✅ Swapped a running process under an open file descriptor in ~40 µs with zero errors.
- ✅ Watched crashes, hangs, deadline misses, leaks and a malicious update roll back in
  milliseconds while the other functions kept running.
- ✅ Saw committed functions heal themselves, and graded everything with 34 automated checks.

### QNX features you used

| QNX feature | Used for |
|---|---|
| Resource manager (`resmgr_attach`, `iofunc`, `io_devctl`) | Stable `/dev/ecu/<app>` path whose worker can be replaced live |
| `name_attach` / `name_open`, `MsgSend` + `TimerTimeout` | Bounded IPC between proxy, workers and `ota-core` |
| `ConnectClientInfo` | Trusting the caller's identity from the kernel |
| `posix_spawn`, `waitpid`, procfs, slog2, HAM (optional) | Supervising trial versions, detecting crashes, hangs, leaks and violations |
| `SCHED_FIFO`, runmask, `clock_nanosleep(TIMER_ABSTIME)` | Deterministic control loops and deadline checks |
| `shm_open` + seqlock + CRC | Handing live state from version A to version B |
| Per-process uid, `procmgr_ability`, `secpol` | Containing a signed-but-malicious update |

The tools behind them were QNX SDP 8.0.0 (QNX Everywhere licence), `qcc` 12.2.0 and
`mkqnximage`. For the full list of QNX products used, with the exact files, functions,
target output and timestamps in the [demo video](https://youtu.be/GXEeuuXV7Ls), see
[README §2.1 QNX products used](../README.md#21-qnx-products-used).

### Clean up

```sh
ssh root@$TARGET_IP /data/sovd/bin/return_to_factory_state.sh   # target back to v1.0.0
ssh root@$TARGET_IP slay -f sovd-gateway service-proxy ota-core ecu-worker
cd ~/qnx-vm && mkqnximage --stop                                 # or: kill the qemu-system PID
rm -rf /tmp/sovd-demo
```

### Go further

- Enforce a QNX **security policy** with one type per process:
  [README §5.4](../README.md#54-security-policy-optional).
- Protect writes with a **bearer token** (in the web app: ⚙ → *Bearer token*) and explore
  rate limiting: [README §5.1](../README.md#51-sovd-rest-api-and-access-control).
- Read the update state machine, the power-loss analysis and the threat model in
  [DESIGN.md](../DESIGN.md).
- Something did not work? See
  [README §6 Troubleshooting](../README.md#6-troubleshooting-and-factory-reset).
