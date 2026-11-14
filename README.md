# SOVD OTA Update — Atomic OTA & Self-Healing Agent on QNX 8.0

**Update one vehicle function over the air while the others keep running with ASAM SOVD
diagnostics, atomic A/B updates and automatic rollback, on QNX OS 8.0.**

A central vehicle computer runs many software functions of very different criticality.
This project shows how QNX lets you update any one of them safely: the new version is
installed next to the old one, tried under supervision, and then either committed or rolled
back automatically **without a reboot and without clients losing their connection**.
Everything is exposed through a standard **ASAM SOVD REST API** and a web dashboard.

| | |
|---|---|
| **Platform** | QNX SDP 8.0.0 ([QNX Everywhere](https://www.qnx.com/products/everywhere/)), QEMU `x86_64` (verified) or Raspberry Pi 4 (`aarch64le`, not yet tested on hardware) |
| **Toolchain** | QNX `qcc` 12.2.0 (`gcc_ntox86_64` / `gcc_ntoaarch64le`) via [`cmake/qnx-toolchain.cmake`](cmake/qnx-toolchain.cmake) — see [Tested environment](#tested-environment) |
| **Language** | C11, CMake ≥ 3.16; no third-party runtime dependencies (Ed25519/SHA-512 from vendored [Monocypher](https://monocypher.org/)) |
| **Standards** | ASAM SOVD (API shape and semantics), UNECE R156 context |
| **Coding standard** | MISRA C:2012 Mandatory and Required rules, checked with cppcheck's MISRA addon ([docs/misra.md](docs/misra.md)) |
| **Tutorial** | ~90 minutes (15 minutes without QNX: Steps 1–2 only) · intermediate C, no prior QNX experience required |
| **Demo video** | [youtu.be/GXEeuuXV7Ls](https://youtu.be/GXEeuuXV7Ls) (3 min) |
| **Codelab** | [docs/codelab.md](docs/codelab.md) — guided, step-by-step version with checkpoints and explanations (Part 1 runs without QNX) |
| **Design** | [DESIGN.md](DESIGN.md) — architecture, update state machine, security model, QNX technology map |
| **Hackathon** | QNX Global Hackathon 2026 — Automotive & Mobility |

![SOVD OTA Console: vehicle overview and one card per vehicle function with its A/B slots](docs/images/dashboard-overview.png)
<p align="center"><sub>The <b>SOVD OTA Console</b> web app served by <code>sovd-gateway</code>: live vehicle state, one card per QNX process with its A/B slots, signed update packages and the audit trail.</sub></p>

## Contents

1. [Overview](#1-overview)
   - [1.1 Highlights](#11-highlights)
   - [1.2 Verified results](#12-verified-results)
2. [Evidence of QNX use](#2-evidence-of-qnx-use)
   - [2.1 QNX products used](#21-qnx-products-used)
   - [2.2 Build system and toolchain](#22-build-system-and-toolchain)
   - [2.3 QNX-specific source code and APIs](#23-qnx-specific-source-code-and-apis)
   - [2.4 Output from a QNX OS 8.0 target](#24-output-from-a-qnx-os-80-target)
3. [Architecture](#3-architecture)
   - [3.1 System architecture](#31-system-architecture)
   - [3.2 Atomic update sequence](#32-atomic-update-sequence)
4. [Hands-on tutorial](#4-hands-on-tutorial)
   - [Part A — Linux simulator (Steps 1–2, no QNX needed)](#part-a--linux-simulator-no-qnx-needed)
   - [Part B — QNX OS 8.0 target (Steps 3–10)](#part-b--qnx-os-80-target)
   - [Optional challenge and recap](#optional-challenge--ship-your-own-update-10-min)
5. [Reference](#5-reference)
   - [5.1 SOVD REST API and access control](#51-sovd-rest-api-and-access-control)
   - [5.2 Create your own package](#52-create-your-own-package-ota-pack)
   - [5.3 Programs, environment and app configuration](#53-programs-environment-and-app-configuration)
   - [5.4 Security policy](#54-security-policy-optional)
   - [5.5 Demo packages](#55-demo-packages)
6. [Troubleshooting and factory reset](#6-troubleshooting-and-factory-reset)
7. [Project information](#7-project-information)
   - [7.1 Known limitations](#71-known-limitations)
   - [7.2 Repository layout](#72-repository-layout)
   - [7.3 Use of AI](#73-use-of-ai)
   - [7.4 License](#74-license)

---

## 1. Overview

### 1.1 Highlights

- **Four vehicle functions, one platform** — `vcu`, `adas`, `bms` and `hvac` are separate QNX
  processes with their own priority, CPU and user id, discovered automatically by the gateway.
- **Atomic A/B updates** — signed packages go into the inactive slot; one atomic `rename()` is
  the commit point, so a power loss always leaves the last committed version intact.
- **Zero-disconnect hot swap** — a resource manager owns `/dev/ecu/<app>` and redirects open
  file descriptors to the new version; live state is handed over through shared memory.
- **Supervised trial, automatic rollback** — crash, hang, failed self test, missed real-time
  deadlines, memory growth (procfs), error logs (slog2) or, when HAM is available, a lost
  heartbeat roll the update back while the previous version is still resident.
- **Self-healing** — committed versions that crash or hang are restarted, with a restart limit.
- **Vehicle-aware policy** — safety functions update only when parked; comfort functions
  can update while driving.
- **Defence in depth** — Ed25519 signatures, anti-rollback counter, per-function uid with all
  `procmgr` abilities dropped, optional QNX security policy, rate limiting and an audit trail.
- **MISRA C:2012** — the production C code (`qnx-target/`, `host/`) follows the Mandatory and
  Required rules; `scripts/misra-check.sh` (cppcheck MISRA addon) reports no findings, and
  every deviation is justified in [docs/misra.md](docs/misra.md).

### 1.2 Verified results

All 11 host test suites (CTest), the target smoke test and the end-to-end diagnostic
scenarios (`34/34` checks) pass on QNX OS 8.0 (QEMU `x86_64`). The MISRA C:2012 check
reports 0 Mandatory/Required findings on all 26 production C files.

| Metric (QEMU `x86_64`) | Measured result |
|---|---|
| Hot-swap latency (`service-proxy` A → B) | **40.6 µs**, **0 errors** on the open client fd |
| Rollback on crash (`OTA-0020`) / hang (`OTA-0021`) | **4.3 ms** / **3.6 ms** |
| Rollback on deadline misses / memory leak (`OTA-0022`) | **4.7 ms** / **4.0 ms** |
| Malicious update containment (`SEC-0001`) | `kill()` blocked (`EPERM`), rolled back automatically |

---

## 2. Evidence of QNX use

Everything under [`qnx-target/`](qnx-target/) is cross-compiled with the QNX SDP 8.0 `qcc`
toolchain and runs as native QNX OS 8.0 processes. The project depends on QNX-specific APIs:
native message passing, resource managers, process-manager abilities, slog2 and procfs;
`secpol` types and HAM are used when the image provides them. The Linux
build (`sovd-gateway-sim` with [`backend_sim.c`](qnx-target/sovd-gateway/backend_sim.c)) is
only for unit tests and Steps 1–2 of the tutorial. On QNX, the gateway uses
[`backend_qnx.c`](qnx-target/sovd-gateway/backend_qnx.c).

### 2.1 QNX products used

Demo video refers to the [demo video](https://youtu.be/GXEeuuXV7Ls); steps refer to the
[hands-on tutorial](#4-hands-on-tutorial). Paths are relative to `qnx-target/` unless they start
with a top-level folder.

| QNX product / technology | What it does in this project | Where to look (files, functions, output) | Where to see it |
|---|---|---|---|
| **QNX SDP 8.0.0** with a **QNX Everywhere** licence | Provides the headers, target libraries (`libslog2`, `libslog2parse`, `libsocket`, `libsecpol`), host tools and target utilities used throughout | [`CMakeLists.txt`](CMakeLists.txt) (`if(CMAKE_SYSTEM_NAME STREQUAL "QNX")`); [`01-env.log`](diag/20261212-182930/01-env.log) | [Step 3](#step-3--cross-compile-for-qnx-with-qcc-5-min) |
| **`qcc`** 12.2.0 (`gcc_ntox86_64`, `gcc_ntoaarch64le`) | Cross-compiles every program under `qnx-target/` (gateway, `ota-core`, `service-proxy`, `ecu-worker` and its fault variants, `ecuctl`) | [`cmake/qnx-toolchain.cmake`](cmake/qnx-toolchain.cmake); [`04-qnx-configure.log`](diag/20261212-182930/04-qnx-configure.log), [`05-qnx-build.log`](diag/20261212-182930/05-qnx-build.log) (0 errors, 0 warnings) | [Step 3](#step-3--cross-compile-for-qnx-with-qcc-5-min) |
| **`mkqnximage`** (builds the IFS boot image with `mkifs` and the file system) | Builds and boots the QEMU `x86_64` reference target with SSH and 4 vCPUs; optional `--secpol` image | [Step 4](#step-4--boot-a-qnx-qemu-target-and-deploy-10-min), [§5.4](#54-security-policy-optional); [`06-target-reachable.log`](diag/20261212-182930/06-target-reachable.log) | [Step 4](#step-4--boot-a-qnx-qemu-target-and-deploy-10-min) |
| **QNX OS 8.0** (microkernel, QEMU `x86_64`) | Runs all target processes: `sovd-gateway`, `ota-core`, one `service-proxy` and one or two `ecu-worker` processes per vehicle function | [§2.4](#24-output-from-a-qnx-os-80-target); [`13-target-state.log`](diag/20261212-182930/13-target-state.log) (`pidin`) | [Step 5](#step-5--inspect-the-system-through-qnx-eyes-10-min) |
| **Resource manager framework** | `/dev/ecu/<app>` is owned by `service-proxy`; it switches the backing worker under open file descriptors (hot swap in 40.6 µs, 0 client errors) | [`service-proxy/main.c`](qnx-target/service-proxy/main.c): `main()`, `io_read()`, `io_write()`, `io_devctl()`, `do_switch()` | Video [0:20–0:50](https://youtu.be/GXEeuuXV7Ls?t=20); [Step 6](#step-6--swap-a-process-under-an-open-file-descriptor-10-min) |
| **Neutrino message passing** (channels, pulses, kernel timers, client/server credentials) | Bounded IPC between proxy, workers and `ota-core`; pulse-driven update state machine; caller identity taken from the kernel | [`ecu-worker/main.c`](qnx-target/ecu-worker/main.c): `handle_message()`, `client_may_write()`; [`service-proxy/main.c`](qnx-target/service-proxy/main.c): `send_with_timeout()`; [`ota-core/main.c`](qnx-target/ota-core/main.c): `start_tick_timer()`, `handle()` | Video [0:20–0:50](https://youtu.be/GXEeuuXV7Ls?t=20); [Step 5](#step-5--inspect-the-system-through-qnx-eyes-10-min), [Step 6](#step-6--swap-a-process-under-an-open-file-descriptor-10-min) |
| **POSIX shared memory** | Hands the live state of version A to version B (seqlock + CRC) | [`common/ecu_state.c`](qnx-target/common/ecu_state.c): `ecu_state_write()`, `ecu_state_read()` | Video [0:50–1:20](https://youtu.be/GXEeuuXV7Ls?t=50) (state of charge continues); [Step 7](#step-7--real-ota-updates-through-sovd-10-min) |
| **Process manager** (`posix_spawn`, `waitpid`, procfs) | Starts each version under its own uid, detects crashes, hangs and memory growth, and rolls back in 3.6–4.7 ms | [`ota-core/platform_qnx.c`](qnx-target/ota-core/platform_qnx.c): `q_spawn()`, `q_supervise()`, `q_proc_mem()`; [`11-scenarios.log`](diag/20261212-182930/11-scenarios.log) | Video [1:20–2:00](https://youtu.be/GXEeuuXV7Ls?t=80); [Step 8](#step-8--break-it-on-purpose-automatic-rollback-15-min) |
| **Real-time scheduling** (`SCHED_FIFO`, runmask, `clock_nanosleep`) | Each function runs its control loop at its own priority and CPU; missed deadlines fail a trial | [`ecu-worker/main.c`](qnx-target/ecu-worker/main.c): `apply_scheduling()`, `sim_thread()`; [`config/*.conf`](qnx-target/config/) | [Step 5](#step-5--inspect-the-system-through-qnx-eyes-10-min) (`pidin`: `50f`), [Step 8](#step-8--break-it-on-purpose-automatic-rollback-15-min) (`adas-1.1.0-latency`) |
| **`procmgr` abilities** and per-process uid | A signed but malicious update cannot `kill()` other functions (`EPERM`) and is rolled back (`SEC-0001`) | [`ota-core/platform_qnx.c`](qnx-target/ota-core/platform_qnx.c): `confine_worker()`; [`ecu-worker/main.c`](qnx-target/ecu-worker/main.c): `drop_privileges()` | Video [2:00–2:30](https://youtu.be/GXEeuuXV7Ls?t=120); [Step 9](#step-9--security-signed-malicious-update-tampering-and-downgrade-10-min) |
| **slog2** | Logging of every process; error and security watch during a trial; logs served over SOVD | [`ota-core/platform_qnx.c`](qnx-target/ota-core/platform_qnx.c): `q_log_scan()`; [`sovd-gateway/backend_qnx.c`](qnx-target/sovd-gateway/backend_qnx.c): `parse_logs()`; [`15-slog2.log`](diag/20261212-182930/15-slog2.log) | [Step 5](#step-5--inspect-the-system-through-qnx-eyes-10-min), [Step 10](#step-10--self-healing-and-automated-grading-10-min) |
| **io-sock** (BSD sockets) | HTTP server of the SOVD REST API and the web dashboard | [`sovd-gateway/http.c`](qnx-target/sovd-gateway/http.c); [`08-target-start.log`](diag/20261212-182930/08-target-start.log) | Video [0:00–0:20](https://youtu.be/GXEeuuXV7Ls) |
| **Security policies (`secpol`)** | One type per process with path and channel rules, assigned at spawn time when the image has secpol. The verified image was built without secpol, so types were not applied there, and full `--secpol=secure` enforcement is not yet booted end-to-end ([§7.1](#71-known-limitations)) | [`security/sovd.policy`](qnx-target/security/sovd.policy); [`ota-core/platform_qnx.c`](qnx-target/ota-core/platform_qnx.c): `q_spawn()`; [`image/start-ecus.sh`](qnx-target/image/start-ecus.sh) (`on -T`) | [§5.4](#54-security-policy-optional) |
| **High Availability Manager (HAM)** | Optional crash and heartbeat-loss notification. Not present in the verified QNX Everywhere image; `ota-core` then uses `waitpid()` and bounded pings | [`ecu-worker/main.c`](qnx-target/ecu-worker/main.c): `ham_init()`; [`ota-core/platform_qnx.c`](qnx-target/ota-core/platform_qnx.c): `q_supervise()` | — |
| **QNX target utilities** (`pidin`, `slog2info`, `on`, `slay`) | Inspecting priorities, channels and logs on the target; starting processes with a security type | [`image/start-ecus.sh`](qnx-target/image/start-ecus.sh), [`scripts/collect-report.sh`](scripts/collect-report.sh) | [Step 5](#step-5--inspect-the-system-through-qnx-eyes-10-min) |
| **QNX Momentics IDE** | Creates and starts a QNX OS 8.0 VM on VMware as a second target. The demo was deployed and run there (`start-ecus.sh`, dashboard) with clearly less jitter and fewer deadline misses than the nested QEMU setup (Windows → VirtualBox → Ubuntu → QEMU) | Same deploy flow as [Step 4](#step-4--boot-a-qnx-qemu-target-and-deploy-10-min) (`scripts/deploy.sh <vm-ip> x86_64`) | [§6](#6-troubleshooting-and-factory-reset) (`ECU-0003` on a VM) |

### 2.2 Build system and toolchain

| What | Where |
|---|---|
| CMake toolchain for `qcc` (`gcc_nto${QNX_ARCH}`, sysroot `$QNX_TARGET`, `x86_64` / `aarch64le`) | [`cmake/qnx-toolchain.cmake`](cmake/qnx-toolchain.cmake) |
| QNX-only targets and libraries: `slog2`, `slog2parse`, `socket`, optional `ham` and `secpol` found in `$QNX_TARGET/<arch>/lib` | [`CMakeLists.txt`](CMakeLists.txt) (`if(CMAKE_SYSTEM_NAME STREQUAL "QNX")`) |
| QEMU target image built with `mkqnximage` (+ `sshd-auth` fix for 8.0.5) | [Step 4](#step-4--boot-a-qnx-qemu-target-and-deploy-10-min), [§6 Troubleshooting](#6-troubleshooting-and-factory-reset) |
| Deploy and startup scripts for the target (`on -T <type>` for secpol types, starts `ham`) | [`scripts/deploy.sh`](scripts/deploy.sh), [`start-ecus.sh`](qnx-target/image/start-ecus.sh), [`smoke-test.sh`](qnx-target/image/smoke-test.sh), [`return_to_factory_state.sh`](qnx-target/image/return_to_factory_state.sh) |
| QNX security policy (secpol language): one type per process, channel/path rules | [`qnx-target/security/sovd.policy`](qnx-target/security/sovd.policy) |

### 2.3 QNX-specific source code and APIs

| QNX facility | APIs used | File / function |
|---|---|---|
| **Resource manager** that owns `/dev/ecu/<app>` and swaps the backing worker under open fds | `resmgr_attach()`, `dispatch_create()`, `iofunc_func_init()`, `iofunc_attr_init()`, custom `io_read` / `io_write` / `io_devctl` / OCB handlers | [`service-proxy/main.c`](qnx-target/service-proxy/main.c): `main()`, `io_read()`, `io_write()`, `io_devctl()`, `do_switch()` |
| **Native message passing** with bounded latency | `name_attach()`, `name_open()`, `MsgReceive()`, `MsgReply()`, `MsgError()`, `MsgSend()`, `TimerTimeout(_NTO_TIMEOUT_SEND \| _NTO_TIMEOUT_REPLY)`, `_NTO_CHF_UNBLOCK`, `_PULSE_CODE_DISCONNECT` | [`ecu-worker/main.c`](qnx-target/ecu-worker/main.c): `main()`, `handle_message()`; [`service-proxy/main.c`](qnx-target/service-proxy/main.c): `send_with_timeout()`, `connect_slot()`, `forward()`; [`ota-core/platform_qnx.c`](qnx-target/ota-core/platform_qnx.c): `worker_send()`; [`ota-core/main.c`](qnx-target/ota-core/main.c): `handle()` |
| **Pulses and kernel timers** to drive the update state machine | `timer_create()` + `SIGEV_PULSE_INIT`, `ConnectAttach(_NTO_SIDE_CHANNEL)`, `MsgSendPulse()` | [`ota-core/main.c`](qnx-target/ota-core/main.c): `start_tick_timer()`; [`ota-core/platform_qnx.c`](qnx-target/ota-core/platform_qnx.c): `ota_qnx_pulse_from_ham()`; [`ecu-worker/main.c`](qnx-target/ecu-worker/main.c): `sim_thread()` (stop pulse) |
| **Client authentication from the kernel** (no tokens on the local bus) | `ConnectClientInfo()` → `cred.euid` | [`ecu-worker/main.c`](qnx-target/ecu-worker/main.c): `client_is_ota()`, `client_may_write()`; [`service-proxy/main.c`](qnx-target/service-proxy/main.c): `client_is_ota()` |
| **`devctl()` interface** on `/dev/ecu/<app>` | `__DIOF` / `__DIOT` commands `DCMD_ECU_GET_DATA`, `DCMD_ECU_SET_SIGNAL`, `DCMD_ECU_GET_META`, `DCMD_ECU_SELFTEST`, ... | [`include/ecu_common.h`](qnx-target/include/ecu_common.h); [`sovd-gateway/backend_qnx.c`](qnx-target/sovd-gateway/backend_qnx.c): `app_devctl()`; [`tools/ecuctl.c`](qnx-target/tools/ecuctl.c): `do_devctl()` |
| **Real-time scheduling and CPU pinning** | `pthread_setschedparam(SCHED_FIFO/SCHED_RR)`, `ThreadCtl(_NTO_TCTL_RUNMASK)`, `clock_nanosleep(TIMER_ABSTIME)` | [`ecu-worker/main.c`](qnx-target/ecu-worker/main.c): `apply_scheduling()`, `sim_thread()`; per-app settings in [`config/*.conf`](qnx-target/config/) |
| **Least privilege with `procmgr` abilities** | `posix_spawnattr_setcred()` + `POSIX_SPAWN_HOLD`, `setgroupspid()`, `procmgr_ability(PROCMGR_AID_* \| PROCMGR_AOP_DENY \| PROCMGR_AOP_LOCK)`, per-app uid | [`ota-core/platform_qnx.c`](qnx-target/ota-core/platform_qnx.c): `confine_worker()`; [`ecu-worker/main.c`](qnx-target/ecu-worker/main.c): `drop_privileges()` |
| **Security policy (`secpol`) types at spawn time** | `secpol_posix_spawnattr_settypeid()` with `posix_spawn()` | [`ota-core/platform_qnx.c`](qnx-target/ota-core/platform_qnx.c): `q_spawn()` |
| **High Availability Manager (HAM)** heartbeat supervision (optional, used when `libham` is available) | `ham_attach_self()`, `ham_heartbeat()`, `ham_entity_handle()`, `ham_condition()`, `ham_action_notify_pulse()` | [`ecu-worker/main.c`](qnx-target/ecu-worker/main.c): `ham_init()`, `sim_thread()`; [`ota-core/platform_qnx.c`](qnx-target/ota-core/platform_qnx.c): `q_supervise()` |
| **slog2 logging and log parsing** (logs trigger rollback, logs are served over SOVD) | `slog2_register()`, `slog2f()`, `slog2_parse_all()`, `ClockCycles()`, `SYSPAGE_ENTRY(qtime)` | [`ota-core/platform_qnx.c`](qnx-target/ota-core/platform_qnx.c): `ota_qnx_log_init()`, `q_log_scan()`; [`sovd-gateway/backend_qnx.c`](qnx-target/sovd-gateway/backend_qnx.c): `parse_logs()`, `on_packet()` |
| **procfs memory monitoring** (detects leaks during a trial) | `open("/proc/<pid>/ctl")` + `devctl(DCMD_PROC_MAPINFO)` | [`ota-core/platform_qnx.c`](qnx-target/ota-core/platform_qnx.c): `q_proc_mem()` |
| **POSIX shared memory** for state handover between versions | `shm_open()`, `mmap()`, seqlock + CRC | [`common/ecu_state.c`](qnx-target/common/ecu_state.c): `ecu_state_map()`, `ecu_state_write()`, `ecu_state_read()` |

[DESIGN.md](DESIGN.md) maps each of these facilities to the design requirement it solves.

### 2.4 Output from a QNX OS 8.0 target

The [`diag/20261212-182930/`](diag/20261212-182930/) folder holds a full run of
[`scripts/collect-report.sh`](scripts/collect-report.sh) against a QEMU `x86_64` target:
build, deploy, smoke test, all scenarios, target state and slog2. The
[summary](diag/20261212-182930/00-summary.md) reports **0 failed steps**. Excerpts:

```text
# 06-target-reachable.log / 13-target-state.log  (uname -a on the target)
QNX vm1 8.0.0 2025/07/30-19:24:08EDT x86pc x86_64

# 13-target-state.log  (pidin: real-time threads at their configured priorities)
     pid tid name                         prio STATE
 6950952   2 data/sovd/bin/ecu-worker      50f NANOSLEEP      <- adas, SCHED_FIFO 50
 7491613   2 ta/sovd/ota/bms/B/ecu-worker  30f NANOSLEEP      <- bms running from slot B after an OTA
 6955052   1 data/sovd/bin/service-proxy   10r RECEIVE        <- resource manager blocked in MsgReceive

# 08-target-start.log
sovd-gateway 0.3.0 (qnx backend) listening on port 8080
```

| Log | What it shows |
|---|---|
| [`04-qnx-configure.log`](diag/20261212-182930/04-qnx-configure.log), [`05-qnx-build.log`](diag/20261212-182930/05-qnx-build.log) | CMake configured with `qcc` from `$QNX_HOST`; `libsecpol` found; 0 errors, 0 warnings |
| [`09-smoke-test.log`](diag/20261212-182930/09-smoke-test.log) | `smoke-test.sh` on the target: `devctl` reads, interlock, hot swap through `/dev/ecu/bms` |
| [`11-scenarios.log`](diag/20261212-182930/11-scenarios.log), [`scenarios-trace.json`](diag/20261212-182930/scenarios-trace.json) | 34/34 end-to-end checks: commits, rollbacks with measured times, security tests |
| [`12-self-healing.log`](diag/20261212-182930/12-self-healing.log) | A committed worker crashes (`SIGSEGV`) and hangs (`SIGSTOP`); `ota-core` restarts it each time |
| [`15-slog2.log`](diag/20261212-182930/15-slog2.log), [`16-audit.log`](diag/20261212-182930/16-audit.log) | `slog2info` output from the target and the OTA audit trail |

You can reproduce the report on your own target by following
[Step 10](#step-10--self-healing-and-automated-grading-10-min).

---

## 3. Architecture

### 3.1 System architecture

```mermaid
flowchart TB
    subgraph HOST["Development host / diagnostic tester"]
        direction LR
        DASH["Web dashboard"]
        CLI["SOVD client<br/>curl, tester"]
    end

    subgraph QNX["QNX OS 8.0 target"]
        GW["<b>sovd-gateway</b><br/>SOVD REST API, single entry point"]
        OTA["<b>ota-core</b><br/>update manager"]

        subgraph APP["Vehicle function, e.g. bms (same for vcu, adas, hvac)"]
            direction TB
            PX["<b>service-proxy</b><br/>/dev/ecu/bms"]
            subgraph SLOTS[" "]
                direction LR
                WA["<b>ecu-worker</b> slot A<br/>current version"]
                WB["<b>ecu-worker</b> slot B<br/>new version on trial"]
            end
        end

        SUP["QNX supervision services<br/>HAM, slog2, procfs"]
        DBG["ecuctl, smoke-test.sh<br/>test and debug only"]
    end

    DASH -- "HTTP" --> GW
    CLI -- "HTTP" --> GW
    GW -- "read data, set signals" --> PX
    GW -- "update requests, status" --> OTA
    OTA -- "switch slot" --> PX
    OTA -- "start, freeze, stop" --> SLOTS
    PX -- "serves clients" --> WA
    PX -. "after the switch" .-> WB
    SUP -- "crash, missed heartbeat,<br/>error logs, memory use" --> OTA
    DBG -. "direct access,<br/>bypasses ota-core" .-> PX

    classDef ota fill:#e8f1ff,stroke:#3b6fd8
    classDef debug fill:#f6f6f6,stroke:#999,stroke-dasharray:5 5,color:#555
    class GW,OTA,PX ota
    class DBG debug
```

Four vehicle functions — `vcu` (vehicle state), `adas` (emergency brake loop), `bms`
(battery), and `hvac` (climate) — each run as an isolated `ecu-worker` process behind
its own `service-proxy` at `/dev/ecu/<app>`.

| Component | Instance | Role |
|---|---|---|
| `sovd-gateway` | 1 per system | Single entry point: ASAM SOVD REST API (`/sovd/v1`), web dashboard, bearer-token auth, write rate limiting. Talks only to proxies and `ota-core`. |
| `ota-core` | 1 per system | Update manager: verifies signed `.vpkg` packages, enforces vehicle-state policy, manages A/B slots, switches proxies, supervises trials, rolls back or commits, restarts crashed apps, writes `audit.log`. |
| `service-proxy` | 1 per app | QNX resource manager owning `/dev/ecu/<app>`. Forwards requests to the active worker and switches slots without closing client file descriptors. |
| `ecu-worker` | 1 per active/trial slot | The vehicle function itself: `SCHED_FIFO` control loop, private channel `ecu/<app>/<slot>`, shared-memory state snapshot, slog2 logging, HAM heartbeat. |
| `ham` | 1 per system | QNX High Availability Manager (optional): reports worker deaths and missed heartbeats to `ota-core`. |
| `ota-pack` | Development host | OEM release tool: generates Ed25519 keys, hashes payloads (SHA-512), and signs `.vpkg` manifests. Never runs on the vehicle. |
| `ecuctl` / `smoke-test.sh` | Debug only | CLI and smoke test for developers; bypasses `ota-core` to inspect proxies or test manual hot swaps. |

### 3.2 Atomic update sequence

```mermaid
sequenceDiagram
    autonumber
    participant C as SOVD client
    participant G as sovd-gateway
    participant O as ota-core
    participant P as service-proxy
    participant A as worker slot A (current)
    participant B as worker slot B (new)

    C->>G: PUT /updates/bms-1.1.0/automated
    G->>O: update request (client identity for audit trail)
    O->>O: verify signature & hashes, check vehicle state, install into slot B
    O->>A: freeze (save state snapshot, stay resident as hot standby)
    O->>B: start new version (restores the snapshot)
    O-->>G: accepted
    G-->>C: 202 Accepted, Location: .../status
    O->>P: switch to slot B (as soon as B answers)
    Note over P,B: clients now served by B on the same file descriptors
    loop health window, every 100 ms
        O->>B: ping, self test, memory (procfs), logs (slog2), deadlines
    end
    alt new version healthy
        O->>B: become active
        O->>O: commit: atomic rename of active pointer = B, raise security counter
        O->>A: stop
    else any check fails
        O->>P: switch back to slot A
        O->>A: resume
        O->>B: kill
    end
    C->>G: GET /updates/bms-1.1.0/status
    G-->>C: completed or failed (with vendor_code)
```

**Vehicle-aware update policy:**

| App | Criticality | Allowed to update when |
|---|---|---|
| `vcu`, `adas` | `safety` | Vehicle parked (`speed_kph == 0`, `gear == P`) |
| `bms` | `safety` | Parked **and** battery `soc_pct >= 20%` |
| `hvac` | `comfort` | Always (including while driving) |

---

## 4. Hands-on tutorial

Follow the steps in order; each step ends with a **Check** showing the expected result.
Commands marked *host* run on your Linux machine, those marked *target* run on QNX.

**Two ways to do each action.** Most steps show the same action twice, and you only need **one** of them:

- ⌨️ **Command line (manual)** — the shell commands you type yourself (`curl`, `ssh`, `ecuctl`, …). They show exactly which SOVD request or QNX call is behind each action.
- 🖱️ **Web app (GUI)** — the same action done by clicking in the dashboard. Both use the same SOVD API and give the same result.

You do **not** have to run all commands of a step and then repeat everything in the web app. Pick either way per step, or mix them, e.g. trigger an update with `curl` and watch it in the dashboard. Setup commands (build, deploy, `start-ecus.sh`, copying the demo packages) and the QNX shell tools in Steps 5, 6 and 10 (`pidin`, `ls /dev/name`, `slog2info`, `ecuctl`, `kill`) have no GUI equivalent and are always manual; those steps say so explicitly.

**Prerequisites**

| For | You need |
|---|---|
| Steps 1–2 (Simulator) | Linux host (or Windows with WSL), `gcc` or `clang`, CMake ≥ 3.16, Python 3, `curl`, a web browser |
| Steps 3–10 (QNX target) | QNX SDP 8.0.0 (free [QNX Everywhere](https://www.qnx.com/products/everywhere/) licence) and QEMU |

<a id="tested-environment"></a>
**Tested environment** (recorded in [`diag/20261212-182930/01-env.log`](diag/20261212-182930/01-env.log))

| Item | Verified with |
|---|---|
| QNX | QNX SDP 8.0.0, target `uname -a`: `QNX vm1 8.0.0 2025/07/30-19:24:08EDT x86pc x86_64` |
| Target | QEMU `x86_64` VM built with `mkqnximage --type=qemu --arch=x86_64`, 4 vCPUs (`-smp 4`) |
| Cross toolchain | `qcc` 12.2.0, variant `gcc_ntox86_64` (from `$QNX_HOST`), sysroot `$QNX_TARGET`, via [`cmake/qnx-toolchain.cmake`](cmake/qnx-toolchain.cmake) |
| Host | Ubuntu 24.04.2 LTS (x86_64, running in VirtualBox), CMake 3.22.1, GCC 13.3.0, Python 3.12.3 |
| Raspberry Pi 4 | `-DQNX_ARCH=aarch64le` (`gcc_ntoaarch64le`) builds, but has not been tested on physical hardware |

### Part A — Linux simulator (no QNX needed)

#### Step 1 — Get the code and run the host test suite (5 min)

```sh
git clone https://github.com/baotrungbkhcm/qnx_sovd_ota.git qnx-sovd-ota
cd qnx-sovd-ota
cmake -S . -B build-host -DCMAKE_BUILD_TYPE=Debug
cmake --build build-host -j
ctest --test-dir build-host --output-on-failure
```

**Check:** `100% tests passed, 0 tests failed out of 11`.

The update engine and SOVD gateway are portable C11. On QNX they sit on top of a thin platform layer (`qnx-target/ota-core/platform_qnx.c`); on Linux the exact same code runs against simulated workers, so every scenario can be tried before it touches QNX.

> [!TIP]
> For development with sanitizers:
> `cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer"`
>
> MISRA C:2012 check (needs cppcheck ≥ 2.13, e.g. `sudo apt install cppcheck`):
> `scripts/misra-check.sh` or `cmake --build build-host --target misra`. Expected:
> `misra-check: 26 file(s), no Mandatory/Required findings`. See [docs/misra.md](docs/misra.md).

#### Step 2 — Explore the SOVD API in the simulator (10 min)

Generate an Ed25519 signing key pair (`keys/ota.key` is git-ignored — never commit it), build the signed demo packages, and start the simulated vehicle:

```sh
mkdir -p /tmp/sovd-demo/packages
scripts/make-demo-packages.sh build-host/ota-pack /tmp/sovd-demo/packages
build-host/sovd-gateway-sim --port=8080 --www=host/dashboard \
    --ota-root=/tmp/sovd-demo --ota-pubkey=keys/ota.pub
```

Open <http://localhost:8080/> in your browser to view the dashboard. In a second terminal, define three shell helpers used throughout this tutorial:

```sh
B=http://localhost:8080/sovd/v1
put() { curl -s -X PUT -H 'Content-Type: application/json' -d "$2" $B/$1; echo; }
st()  { curl -s $B/updates/$1/status; echo; }
```

⌨️ **Command line (manual):** query the vehicle like a diagnostic tester. You can skip these and use the dashboard instead (see the tour below).

```sh
curl $B/apps                         # adas, bms, hvac, vcu
curl $B/apps/bms/data/soc_pct        # {"id":"soc_pct","data":...}
curl $B/updates                      # packages offered for update
```

🖱️ **Tour of the web app.** Every SOVD command in this tutorial has a point-and-click equivalent in the dashboard at <http://localhost:8080/>; both use the same SOVD API.

| Area | What it shows | Command-line equivalent |
|---|---|---|
| **Top bar** | Gateway version, backend (*simulation* or *QNX target*), connection status, light/dark theme, ⚙ connection settings | `curl http://localhost:8080/sovd/version-info` |
| **Overview** | Vehicle speed and gear, battery state of charge, function health, active faults, update progress, platform | `curl $B/components/hpc/data`, `curl $B/apps/vcu/data/speed_kph` |
| **Vehicle functions** | One card per app: A/B slots (*serving*, *trial*, *frozen standby*), PID, cycle time, last hot-swap time, live signals (editable ones have a **Set** field), OTA counters, last rollback reason, fault memory | `curl $B/apps/<app>/x-qnx-snapshot`, `curl $B/apps/<app>/faults` |
| **Software updates** | Every offered package with status, progress and error code; **Prepare**, **Execute** and **Install** (= automated) buttons; filter by app | `curl -X PUT $B/updates/<pkg>/automated`, `st <pkg>` |
| **Activity** | *Audit trail* and *System logs* tabs (slog2, filter by source and severity) | `curl $B/x-qnx-audit`, `curl $B/x-qnx-logs` |

> [!TIP]
> Each gateway serves its own copy of the dashboard, so for the QNX target simply open `http://<target-ip>:8080/`. The ⚙ settings (or `?gateway=<url>`) can point the page at a different gateway, but the browser only allows that when the other gateway is started with `--cors=<origin of this page>`. If the gateway uses a bearer token, enter it in ⚙ ([§5.1](#51-sovd-rest-api-and-access-control)).

You can already run the update scenarios from Steps 7–9 right here in the simulator. When ready for real QNX, stop the simulator with `Ctrl+C`.

---

### Part B — QNX OS 8.0 target

#### Step 3 — Cross-compile for QNX with `qcc` (5 min)

```sh
source ~/qnx800/qnxsdp-env.sh
cmake -S . -B build-qnx-x86_64 -DCMAKE_TOOLCHAIN_FILE=cmake/qnx-toolchain.cmake \
      -DQNX_ARCH=x86_64 -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-qnx-x86_64 -j
```

Check the CMake configure output for optional QNX libraries:
```text
-- HAM supervision disabled (libham not found or OTA_USE_HAM=OFF)
-- secpol spawn types enabled (.../x86_64/lib/libsecpol.so)
```
Both are optional. Without HAM, `ota-core` supervises workers via `waitpid()` and bounded IPC pings.

*(Use `-DQNX_ARCH=aarch64le` if targeting Raspberry Pi 4 or QEMU `aarch64`.)*

#### Step 4 — Boot a QNX QEMU target and deploy (10 min)

Build and launch a QEMU VM with `mkqnximage` (4 CPUs recommended so workers can pin their real-time loops to CPUs 1–3):

```sh
mkdir -p ~/qnx-vm && cd ~/qnx-vm
mkqnximage --type=qemu --arch=x86_64 --ssh-ident=$HOME/.ssh/id_rsa.pub --build
sed -i 's/-smp [0-9]*/-smp 4/' output/build/qemu_options
mkqnximage --run=-h
TARGET_IP=$(mkqnximage --getip)
ssh root@$TARGET_IP uname -a
```

> [!NOTE]
> **QNX 8.0.5 QEMU tip:** If `sshd` crashes at boot with `Memory fault (core dumped)` or closes SSH connections immediately, apply the `sshd-auth` + `UsePAM no` fix in [§6 Troubleshooting](#6-troubleshooting-and-factory-reset).

Back in the repository directory, deploy everything. `scripts/deploy.sh` builds the QNX binaries, signs the demo packages with the real QNX workers, and copies them to `/data/sovd` on the target:

```sh
cd -    # back to qnx-sovd-ota
scripts/deploy.sh "$TARGET_IP" x86_64
```

Start all services on the target (`ssh root@$TARGET_IP`):

```sh
export PATH=/data/sovd/bin:$PATH
start-ecus.sh
```

**Check:** `start-ecus.sh` finishes by listing `/dev/ecu` (`adas bms hvac vcu`) and printing `http://<target-ip>:8080/`. Open that URL in your host browser: the top bar now shows **QNX TARGET** instead of *simulation backend*, and the four cards are real QNX processes (PIDs and uptimes come from the target).

#### Step 5 — Inspect the system through QNX eyes (10 min)

⌨️ **Command line (manual):** run these commands yourself in a shell on the QNX target (`ssh root@$TARGET_IP`). They are independent one-liners for looking around: run any or all of them, in any order.

```sh
pidin -p ecu-worker                  # one worker per function, with its own priority
ls /dev/ecu                          # paths registered by the four proxies
ls /dev/name/local/ecu/*             # private channels of the workers: A (and B during updates)
cat /dev/ecu/bms                     # JSON snapshot served by the proxy
echo "target_speed_kph=50; gear=D" > /dev/ecu/vcu
ecuctl set vcu gear=P                # rejected (EBUSY): the vehicle is moving
slog2info -b ota-core | tail         # decisions of the update manager
```

The `pidin`, `ls`, `cat` and `slog2info` lines show QNX internals that only a target shell can see. The two `vcu` lines (drive, then try to engage Park) can be done in the web app instead.

🖱️ **Or in the web app (instead of the two `vcu` commands):** on the `vcu` card, type `50` into **Target Speed** → **Set**, then click gear **D**. Once the car moves, clicking **P** is refused by the same interlock inside the worker, the request goes through `/dev/ecu/vcu` exactly like `ecuctl`:

<p align="center"><img src="docs/images/dashboard-vcu-interlock.png" alt="vcu card while driving: gear D active, Park refused with precondition-not-fulfilled" width="560"></p>

Two core QNX mechanisms power this design:

1. **The Pathname Space (Resource Manager):** `/dev/ecu/bms` is not a file on disk. `service-proxy` registers the path with the process manager, turning every `open()`, `read()`, `write()`, and `devctl()` into an IPC message (`qnx-target/service-proxy/main.c`):
   ```c
   iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
   io_funcs.read   = io_read;
   io_funcs.write  = io_write;
   io_funcs.devctl = io_devctl;
   iofunc_attr_init(&attr, S_IFCHR | 0644, NULL, NULL);
   resmgr_attach(dpp, &rattr, "/dev/ecu/bms", _FTYPE_ANY, 0, &connect_funcs, &io_funcs, &attr);
   ```
   `sovd-gateway` discovers apps automatically just by listing `/dev/ecu`, no static config file needed.

2. **Bounded Native Message Passing:** Each worker attaches a private channel with `name_attach()`. The proxy connects via `name_open()` and forwards requests with a strict timeout so a hung worker can never block clients:
   ```c
   TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &timeout, NULL);
   return MsgSend(coid, smsg, slen, rmsg, rlen);
   ```

#### Step 6 — Swap a process under an open file descriptor (10 min)

On QNX, a client's file descriptor is bound to the server that handled `open()`. Because `service-proxy` stays alive and only replaces its backend connection ID (`do_switch` in `qnx-target/service-proxy/main.c`), clients never disconnect:

```c
coid = connect_slot(req->slot, timeout_ms);   /* name_open + ping of the new worker */
if (g_coid != -1) name_close(g_coid);
g_coid = coid;
g_status.active_slot = req->slot;
```

Only `ota-core` is authorized to trigger a switch: the proxy verifies the caller's kernel-authenticated effective UID via `ConnectClientInfo()` and returns `EPERM` to everyone else.

⌨️ **Command line only (manual):** this step drives the proxy directly with `ecuctl`, bypassing `ota-core`, so it has no web app equivalent. The dashboard only shows the effect (the `bms` card's serving slot and last hot-swap time). Run the commands below in order in a target shell to test a manual hot swap while `ecuctl watch` holds **one** open file descriptor on `/dev/ecu/bms`:

```sh
ecuctl watch bms 50 300 &            # one sample every 50 ms for 15 s
ecuctl control bms A freeze          # A writes state to shared memory, stays resident
ecu-worker --config=/data/sovd/etc/ecu/bms.conf --slot=B --role=trial &
ecuctl switch bms B                  # clients now served by B
ecuctl status bms
ecuctl switch bms A && ecuctl control bms A resume
kill %2; wait %1
```

**Check:** `ecuctl status` reports the swap time in microseconds and `watch` reports `errors=0`:
```text
app=bms active_slot=B connected=1 switches=2 forwards=485 errors=0 last_switch_us=40.6
bms watch done: samples=300 errors=0 slot_changes=2
```
`soc_pct` continues seamlessly across the swap because slot B restores the snapshot A wrote to `/dev/shmem/ecu_bms_A` (read-only for B, protected by a sequence lock and CRC in `qnx-target/common/ecu_state.c`).

> Always switch back to slot A as shown above, or run `/data/sovd/bin/smoke-test.sh` to execute this check automatically.

#### Step 7 — Real OTA updates through SOVD (10 min)

**Setup (required for both ways):** from your **host** terminal, point the helpers at the QNX target and offer the demo packages. The `ssh … cp` line is what makes the packages appear in the web app's **Software updates** table; the three helper lines are only needed if you use the command line.

```sh
B=http://$TARGET_IP:8080/sovd/v1
put() { curl -s -X PUT -H 'Content-Type: application/json' -d "$2" $B/$1; echo; }
st()  { curl -s $B/updates/$1/status; echo; }
ssh root@$TARGET_IP 'cp /data/sovd/demo-packages/*.vpkg /data/sovd/packages/'
```

From here on, each scenario in Steps 7–9 can be run **either** with the ⌨️ commands **or** with the 🖱️ web app clicks described after them — not both.

**Scenario 7A — Driving:** Safety functions (`bms`) are blocked; comfort functions (`hvac`) succeed.

⌨️ **Command line (manual):**

```sh
put apps/vcu/data/target_speed_kph '{"data":40}'
put apps/vcu/data/gear '{"data":"D"}'
curl -X PUT $B/updates/bms-1.1.0/automated;  sleep 2;  st bms-1.1.0    # failed: OTA-0010
curl -X PUT $B/updates/hvac-1.1.0/automated; sleep 15; st hvac-1.1.0   # completed
```

**Check:**
```json
{"phase":"prepare","status":"failed","error":{"error_code":"precondition-not-fulfilled","vendor_code":"OTA-0010","message":"safety function: vehicle must be parked (gear P, standstill)"}}
{"phase":"execute","status":"completed","progress":100}
```

🖱️ **Or in the web app (same result):** on the `vcu` card set **Target Speed** to `40` and click gear **D**. In **Software updates**, click **Install** on `bms-1.1.0` while driving — the request is refused before anything is installed. Then click **Install** on `hvac-1.1.0`: the `hvac` card turns purple while the new version runs **on trial in slot B**, with the old version kept as a **frozen standby** in slot A.

![Overview while driving at 40 km/h: bms-1.1.0 rejected with OTA-0010](docs/images/dashboard-driving-rejected.png)

<p align="center"><img src="docs/images/dashboard-hvac-trial.png" alt="hvac card during the trial: slot A frozen standby, slot B trial 1.1.0" width="480"></p>

**Scenario 7B — Parked:** Now `bms` updates without losing state.

⌨️ **Command line (manual):**

```sh
put apps/vcu/data/target_speed_kph '{"data":0}'
curl $B/apps/vcu/data/speed_kph               # repeat until "data":0
put apps/vcu/data/gear '{"data":"P"}'
curl -X PUT $B/updates/bms-1.1.0/automated; sleep 15; st bms-1.1.0     # completed
curl $B/apps/bms/x-qnx-snapshot               # version 1.1.0, slot B, soc_pct continued
```

🖱️ **Or in the web app (same result):** set **Target Speed** to `0`, wait until **Speed** shows `0`, click **P**, then **Install** `bms-1.1.0`. Follow the progress bar (*trial: healthy for N of 10 s*) until the card shows **slot B serving 1.1.0**, **Security v2**, **Commits 1** — and *State of Charge* continues from where version 1.0.0 left it.

<p align="center"><img src="docs/images/dashboard-bms-committed.png" alt="bms card after the commit: slot B serving 1.1.0, security version 2" width="480"></p>

Under the hood, `ota-core`: (1) verified the Ed25519 signature, SHA-512 hashes, anti-rollback counter, and vehicle state; (2) installed into slot B; (3) froze slot A as hot standby and spawned slot B with `posix_spawn()` under its own UID; (4) switched the proxy and supervised B for the health window; (5) committed via one atomic `rename()` of the slot pointer and stopped A.

#### Step 8 — Break it on purpose: automatic rollback (15 min)

Install four intentionally faulty `adas` updates and watch the dashboard — `vcu`, `bms`, and `hvac` stay completely unaffected thanks to separate address spaces.

⌨️ **Command line (manual)** — or skip to the 🖱️ web app instructions below:

```sh
for p in adas-1.1.0-segv adas-1.1.0-hang adas-1.1.0-latency adas-1.1.0-leak; do
    curl -s -X PUT $B/updates/$p/automated >/dev/null; sleep 8; st $p
done
curl $B/apps/adas/x-qnx-snapshot     # still previous version, shows ota.last_rollback_us
curl $B/apps/adas/faults             # every rollback recorded as a confirmed fault
```

| Package | Detection Mechanism | QNX Facility | Code | Measured Rollback (QEMU) |
|---|---|---|---|---|
| `adas-1.1.0-segv` | Trial process dies (`SIGSEGV`) | `waitpid()` (or HAM pulse) | `OTA-0020` | **4.3 ms** |
| `adas-1.1.0-hang` | No answer to pings within window | `MsgSend()` + `TimerTimeout()` | `OTA-0021` | **3.6 ms** |
| `adas-1.1.0-latency` | Missed real-time deadlines | `clock_nanosleep(TIMER_ABSTIME)`, `SCHED_FIFO` | `OTA-0022` | **4.7 ms** |
| `adas-1.1.0-leak` | Memory grows beyond budget | procfs `DCMD_PROC_MAPINFO` | `OTA-0022` | **4.0 ms** |

Rollback restores service **first** and terminates the faulty trial afterwards (`qnx-target/ota-core/ota_engine.c`):
```c
e->p.proxy_switch(e->p.ctx, a->app, a->rec.active_slot);         /* back to the old slot */
e->p.control(e->p.ctx, a->app, a->rec.active_slot, ECU_CTL_RESUME);
e->p.kill(e->p.ctx, a->trial_pid, 1);                             /* then kill the trial */
```

🖱️ **Or in the web app (instead of the loop above):** click **Install** on the four faulty `adas` packages one after another (filter the table with the **ADAS** chip). During each trial the `adas` card shows slot B *trial*; a few seconds later slot A is *serving* again, the **Rollbacks** counter goes up and a red callout names the reason. The other three cards never change state.

<table>
<tr>
<td align="center"><img src="docs/images/dashboard-adas-trial.png" alt="adas card during the faulty trial" width="420"><br><sub>During the trial: slot B <i>trial</i>, slot A <i>frozen standby</i></sub></td>
<td align="center"><img src="docs/images/dashboard-adas-rollback.png" alt="adas card after four rollbacks with fault memory" width="420"><br><sub>After the rollbacks: slot A serving, reason and fault memory</sub></td>
</tr>
</table>

#### Step 9 — Security: signed malicious update, tampering, and downgrade (10 min)

A valid signature proves origin, not safety. `adas-1.1.0-malicious` is properly signed and attempts to `kill()` the other vehicle functions.

⌨️ **Command line (manual)** — or use the 🖱️ web app instructions further below:

```sh
curl -X PUT $B/updates/adas-1.1.0-malicious/automated; sleep 8; st adas-1.1.0-malicious  # SEC-0001
curl -X PUT $B/updates/hvac-1.1.0-tampered/prepare;    sleep 1; st hvac-1.1.0-tampered   # OTA-0002
curl -X PUT $B/updates/hvac-1.0.9-old/prepare;         sleep 1; st hvac-1.0.9-old        # OTA-0003
curl $B/x-qnx-audit                                    # full audit trail
```

What stopped them:
- **Per-app UID & dropped abilities:** `ota-core` starts each worker as its own UID (`1101–1104`, from its trusted config — a package cannot change it) with root abilities locked, and the worker then drops all remaining `procmgr` abilities, so `kill()` on another ECU fails with `EPERM`.
- **Log-based detection:** `ota-core` parses the trial's slog2 buffer (`slog2_parse_all()`) and rolls back immediately on any security violation (`SEC-0001`).
- **Cryptographic & version checks:** One modified byte fails SHA-512 (`OTA-0002`); a lower security version fails anti-rollback (`OTA-0003`).

🖱️ **Or in the web app (instead of the commands above):** click **Install** on `adas-1.1.0-malicious`, and **Prepare** on `hvac-1.1.0-tampered` and `hvac-1.0.9-old`. The **Software updates** table now summarises the whole tutorial — every package with its outcome and error code:

![Software updates table: committed, rolled back and rejected packages with their codes](docs/images/dashboard-updates.png)

The **Activity** panel shows who requested what and what happened (*Audit trail*), and the slog2 lines that triggered the decision (*System logs*, here filtered to `ADAS`: the three `kill()` attempts denied with `EPERM`):

![Audit trail tab with request, prepared and failed events](docs/images/dashboard-audit.png)

![System logs tab filtered to adas: security kill() denied entries](docs/images/dashboard-logs.png)

*(For an optional 4th layer using QNX **security policies (`secpol`)**, see [§5.4 Security policy](#54-security-policy-optional).)*

#### Step 10 — Self-healing and automated grading (10 min)

After commit, `ota-core` continues supervising. Simulate a crash (`SIGSEGV`) or hang (`SIGSTOP`) of `hvac`.

⌨️ **Command line only (manual):** the dashboard cannot kill processes, so inject the fault from the host. 🖱️ You can watch the result in the web app: the `hvac` card gets a new PID, its **Restarts** counter goes up and the fault memory shows `OTA-0026`/`OTA-0027`.

```sh
PID=$(curl -s $B/apps/hvac/data/pid | sed 's/.*"data":\([0-9]*\).*/\1/')
ssh root@$TARGET_IP kill -SEGV $PID
sleep 1; curl $B/apps/hvac/faults                # OTA-0026: restarted, new pid
```

Repeat with `kill -STOP` for hang recovery (`OTA-0027`). After 3 restarts within 1 minute, `ota-core` stops restarting and reports `OTA-0028`.

Finally, reset to factory state and run the full automated grading suite (command line only; it replays Steps 7–9 automatically):

```sh
ssh root@$TARGET_IP /data/sovd/bin/return_to_factory_state.sh
ssh root@$TARGET_IP 'cp /data/sovd/demo-packages/*.vpkg /data/sovd/packages/'
python3 scripts/diag_scenarios.py $B
```

**Check:** `34/34 checks passed`.

To generate a full diagnostic report (build, deploy, smoke test, scenarios, self-healing, `pidin`, slog2, audit trail):
```sh
scripts/collect-report.sh "$TARGET_IP" x86_64
```

---

### Optional challenge — Ship your own update (10 min)

1. Package `ecu-worker-v2` as `hvac-1.2.0` with `--security-version=3` using `ota-pack` (see [§5.2](#52-create-your-own-package-ota-pack)).
2. Copy `hvac-1.2.0.vpkg` to `/data/sovd/packages/` on the target and trigger `PUT $B/updates/hvac-1.2.0/automated` **while the vehicle is driving**.
3. Confirm in `GET $B/apps/hvac/x-qnx-snapshot` that `hvac` switched back to slot `A` at version `1.2.0`, then try re-installing `hvac-1.1.0` and verify it is rejected with `OTA-0003` (anti-rollback).

### Recap

| QNX / Automotive Facility | Used For |
|---|---|
| Resource manager (`resmgr_attach`, `iofunc`, `io_devctl`) | Stable `/dev/ecu/<app>` path whose backend worker can be swapped live |
| `name_attach` / `name_open`, `MsgSend` + `TimerTimeout` | Bounded IPC between proxy, worker, and `ota-core` |
| `ConnectClientInfo` | Authorizing control messages via kernel-verified credentials |
| `posix_spawn`, `waitpid`, procfs (`DCMD_PROC_MAPINFO`), slog2 | Supervising trial versions and detecting crashes/leaks/security events |
| `SCHED_FIFO`, runmask, `clock_nanosleep(TIMER_ABSTIME)` | Deterministic real-time control loops and deadline checks |
| `shm_open` with seqlock + CRC | Atomic state handover across A/B versions |
| `setuid`, `procmgr_ability`, `secpol` | Containing signed-but-malicious updates |
| ASAM SOVD REST API | Standardized interface for workshops, factories, and OTA backends |

---

## 5. Reference

### 5.1 SOVD REST API and access control

Base URI: `http://<host>:8080/sovd/v1` (JSON responses; writes with a body require `Content-Type: application/json`). All fault/vendor codes are listed in [DESIGN.md §6.4](DESIGN.md#64-fault-and-event-codes).

| Method | Path | Description |
|---|---|---|
| `GET` | `/sovd/version-info` | Supported API versions |
| `GET` | `/components`, `/components/hpc`, `/components/hpc/hosts`, `/components/hpc/data[/{id}]` | Vehicle computer metadata (OS, CPUs, uptime) and hosted apps |
| `GET` | `/apps`, `/apps/{app}`, `/apps/{app}/is-located-on`, `/apps/{app}/depends-on` | Discovered apps, active slot, version, criticality, relations |
| `GET`, `PUT` | `/apps/{app}/data`, `/apps/{app}/data/{id}` | Read/write signals (`{"data": <num>}`; `gear` accepts `"P"`, `"R"`, `"N"`, `"D"`) |
| `GET`, `DELETE` | `/apps/{app}/faults`, `/apps/{app}/faults/{code}` | Read or clear fault memory |
| `GET` | `/apps/{app}/logs/entries?severity=&limit=` | slog2 entries of the app's worker and proxy |
| `GET` | `/apps/{app}/x-qnx-snapshot` | *Vendor extension:* complete state of one app in a single call |
| `GET` | `/updates`, `/updates/{pkg}`, `/updates/{pkg}/status` | Offered packages and update progress/error status |
| `PUT` | `/updates/{pkg}/prepare` · `/execute` · `/automated` | Trigger update phases → `202 Accepted` + `Location` |
| `GET` | `/x-qnx-audit`, `/x-qnx-logs?severity=&limit=` | *Vendor extensions:* audit trail and merged system logs |

**Access control & audit trail:**
- **Bearer token:** Reads are open; writes (`PUT`/`DELETE`) require a token when `SOVD_TOKEN_FILE` (target) or `--token-file` (simulator) is set (≥ 16 printable chars):
  ```sh
  echo 'choose-a-long-random-token' > /data/sovd/etc/token
  SOVD_TOKEN_FILE=/data/sovd/etc/token /data/sovd/bin/start-ecus.sh
  curl -X PUT -H "Authorization: Bearer $(cat /data/sovd/etc/token)" $B/updates/hvac-1.1.0/prepare
  ```
  In the web app, open ⚙ (connection settings) and paste the token into **Bearer token**. It is stored in the browser per gateway and sent only with write requests:

  ![Connection settings panel with gateway URL and bearer token](docs/images/dashboard-settings.png)
- **Rate limit:** Writes are rate-limited per client IP (default 10/s, burst 30; `429` + `Retry-After: 1`).
- **Audit log:** Stored as JSON lines in `/data/sovd/ota/audit.log` (rotated at 256 KiB) and exposed via `GET /x-qnx-audit`.

### 5.2 Create your own package (`ota-pack`)

`ota-pack` acts as the OEM release system (Ed25519 signing + SHA-512 hashes). The secret key stays on the host (`keys/ota.key`); the vehicle only holds `etc/ota/pubkey.hex`.

```sh
build-host/ota-pack keygen keys/ota.key keys/ota.pub   # refuses to overwrite existing key files
build-host/ota-pack build --key=keys/ota.key --id=hvac-1.2.0 --app=hvac --version=1.2.0 \
    --security-version=3 --health-window=10 \
    --file=build-qnx-x86_64/stage/bin/ecu-worker-v2:ecu-worker -o hvac-1.2.0.vpkg
build-host/ota-pack verify --pubkey=keys/ota.pub hvac-1.2.0.vpkg
build-host/ota-pack show hvac-1.2.0.vpkg
scp hvac-1.2.0.vpkg root@$TARGET_IP:/data/sovd/packages/
```

### 5.3 Programs, environment and app configuration

**Start script environment variables (`start-ecus.sh` & `return_to_factory_state.sh`):**
`SOVD_ROOT` (`/data/sovd`), `SOVD_PORT` (`8080`), `SOVD_TOKEN_FILE` (optional), `SOVD_SECPOL` (`1`/`0`).

| Program | Key Options (Defaults) |
|---|---|
| `ota-core` | `--root=DIR` (`/data/sovd`) · `--pubkey=FILE` · `--tick-ms=100` · `--ready-ms=3000` · `--hang-ms=600` · `--client-uid=0` |
| `sovd-gateway` | `--port=8080` · `--bind=0.0.0.0` · `--www=DIR` · `--token-file=FILE` · `--cors=ORIGIN` · `--write-rate=10` · `--write-burst=30` |
| `sovd-gateway-sim` | Same as `sovd-gateway`, plus `--ota-root=DIR` · `--ota-pubkey=FILE` |
| `service-proxy` | `--config=FILE` (app config: `app`, worker `uid`) or `--app=ID` + `--uid=N` · `--slot=A\|B` · `--timeout_ms=N` · `--ota_uid=N`. Workers not running as `uid` (kernel credentials) are refused |
| `ecu-worker` | `--config=FILE` (required) · `--app=ID` · `--slot=A\|B` · `--role=active\|trial` · `--state_fd=N`, `--restore_fd=N` (handover state descriptors, passed by ota-core; without them the objects are opened by name) |
| `ecuctl` | `data\|meta\|selftest\|status <app>` · `watch <app> [ms] [count]` · `set <app> k=v` · `switch <app> A\|B` · `control <app> A\|B <cmd>` |

App configs live in `qnx-target/config/<app>.conf` (`app`, `depends_on`, `criticality`, `policy`, `priority`, `cpu`, `period_ms`, `latency_budget_us`, `persist_ms`, `restore`, `ota_min_soc_pct`, `uid`, `drop_privileges`, `heartbeat_ms`). ota-core passes `app`, `uid`, `ota_uid`, `drop_privileges`, `policy`, `priority`, `cpu`, `criticality` and `heartbeat_ms` from these trusted files on the worker's command line, so an `app.conf` shipped in a package cannot change them.

### 5.4 Security policy (optional)

[`qnx-target/security/sovd.policy`](qnx-target/security/sovd.policy) defines QNX security types (`sovd_gateway_t`, `ota_core_t`, `ecu_proxy_<app>_t`, `ecu_<app>_t`) restricting channel connections. To generate OS service rules and boot in enforced mode:

```sh
cd ~/qnx-vm
mkqnximage --type=qemu --arch=x86_64 --secpol=open \
    --policy=<repo>/qnx-target/security/sovd.policy --build --run=-h
# Deploy, start, run smoke-test.sh and diag_scenarios.py, then fetch generated rules:
sftp root@$TARGET_IP <<< 'get /dev/secpolgenerate/policy generated.policy'
cat <repo>/qnx-target/security/sovd.policy generated.policy > full.policy
mkqnximage --type=qemu --arch=x86_64 --secpol=secure --policy=full.policy --build --run=-h
```

Verify types on target with `pidin -f a_n`.

### 5.5 Demo packages

`scripts/make-demo-packages.sh` (called by `deploy.sh`) creates the packages used in Steps 7–10.
On the target, offer them with `cp /data/sovd/demo-packages/*.vpkg /data/sovd/packages/`.

| Package | New version behaves | Expected result |
|---|---|---|
| `hvac-1.1.0` | healthy | committed, even while driving |
| `bms-1.1.0`, `vcu-1.1.0` | healthy | committed when parked; `bms` continues with its state |
| `adas-1.1.0-segv` | crashes (`SIGSEGV`) after 3 s | rolled back, `OTA-0020` |
| `adas-1.1.0-hang` | control loop and channel block | rolled back, `OTA-0021` |
| `adas-1.1.0-latency` | misses real-time deadlines | rolled back, `OTA-0022` |
| `adas-1.1.0-leak` | leaks 16 KiB per cycle | rolled back, `OTA-0022` (memory growth) |
| `adas-1.1.0-malicious` | tries to kill the other functions | denied, rolled back, `SEC-0001` |
| `hvac-1.0.9-old` | security version 0, below the factory baseline 1 | rejected, `OTA-0003` |
| `hvac-1.1.0-tampered` | one payload byte modified | rejected, `OTA-0002` |

The `adas` variants share one security version, so they can be tried one after another.

---

## 6. Troubleshooting and factory reset

| Symptom | Cause & Fix |
|---|---|
| `QNX_HOST not set` | Run `source ~/qnx800/qnxsdp-env.sh` in the same shell. |
| `Starting sshd` → `Memory fault (core dumped)` or SSH closes immediately on QEMU (QNX 8.0.5) | Default `sshd_config` enables `UsePAM yes` and omits `sshd-auth`. Add `procmgr_symlink /system/bin/sshd-auth /usr/libexec/sshd-auth` to `local/snippets/ifs_env.custom` and `bin/sshd-auth=usr/libexec/sshd-auth` to `local/snippets/system_files.custom`, rebuild with `--ssh-ident=$HOME/.ssh/id_rsa.pub`, then start `sshd` on the target with `UsePAM no`. |
| `mkqnximage --stop` does not stop QEMU | `--stop` only tracks headless VMs started with `-pidfile output/qemu.pid` (`--run=-h`). Run `pgrep -a qemu-system` and `kill <PID>` (or press `Ctrl+A` then `X` in the console). |
| `HAM supervision disabled` / `HAM not available` | SDP/image has no HAM; harmless — `ota-core` uses `waitpid()` and pings. |
| `/dev/ecu` empty after `start-ecus.sh` | Check `slog2info -b ota-core` for startup errors. |
| Every package fails with `OTA-0002` | Target `etc/ota/pubkey.hex` does not match `keys/ota.key`; redeploy. |
| `OTA-0010` / `OTA-0003` | `OTA-0010`: vehicle not parked or `bms` SoC < 20%. `OTA-0003`: downgrade or already installed. |
| `409` / `503` / `504` / `415` / `429` | `409`: update in progress. `503`: worker frozen during swap (retry). `504`: poll `/status`. `415`: add `Content-Type: application/json`. `429`: rate limit. |
| `adas` deadline misses (`ECU-0003`) on a VM | The host deschedules the VM's vCPU (spikes of 10–20 ms in `latency_max_us`, far above the 5 ms period). Single stalls only raise `deadline_misses`; `ECU-0003` becomes active when misses are sustained (≥ 5 and ≥ 1 % of cycles within 5 s). QEMU: enable KVM (`WARNING: kvm module not loaded`); VirtualBox: *Nested VT-x/AMD-V*; VMware: more vCPUs than the target uses, *Latency Sensitivity: High* or a CPU reservation, and an idle host. |
| `pidin -f a_n` shows services without a type | Start via `start-ecus.sh` or set `SOVD_SECPOL=1`. |

**Stop all services on target:**
```sh
slay -f sovd-gateway service-proxy ota-core ecu-worker
```

**Return target to factory state** (resets all apps to v1.0.0 in slot A, clears `ota/`, `packages/*`, and the handover state `/dev/shmem/ecu_*_A`/`_B`, keeps `demo-packages/`):
```sh
/data/sovd/bin/return_to_factory_state.sh
```

---

## 7. Project information

### 7.1 Known limitations
- Verified end-to-end on QNX OS 8.0 QEMU `x86_64`; `aarch64le` (Raspberry Pi 4) is supported by the CMake toolchain but not yet tested on physical hardware.
- Full `--secpol=secure` enforcement requires merging image-specific OS rules via `secpolgenerate` ([§5.4](#54-security-policy-optional)) and has not yet been booted end-to-end.
- Plain HTTP with optional static bearer token (no TLS); signing keys and anti-rollback counters are files (production systems use HSM/RPMB).
- Vehicle signals are simulated (no CAN or SOME/IP I/O).

### 7.2 Repository layout
```text
qnx-target/                QNX OS 8.0 target code
  include/                 ecu_common.h, ota_common.h (IPC messages, devctl, shared structs)
  common/                  portable C11: config, protocol, simulation, shared state, JSON
  ecu-worker/              vehicle function process & fault injection variants
  service-proxy/           resource manager proxy (/dev/ecu/<app>)
  ota-core/                package verification, A/B store, update engine, QNX platform layer
  sovd-gateway/            HTTP server, SOVD REST API, fault monitor, rate limit
  tools/ecuctl.c           CLI inspection & manual hot-swap tool
  config/                  per-app configuration (*.conf)
  security/                sovd.policy (QNX security policy types & rules)
  image/                   start-ecus.sh, smoke-test.sh, return_to_factory_state.sh
host/                      development host tools
  dashboard/               web dashboard (HTML/JS/CSS)
  ota-pack/                Ed25519 keygen, package signing & verification
  sim/                     in-process simulated workers for sovd-gateway-sim
tests/host/                11 CTest unit & end-to-end test suites
third_party/monocypher/    Ed25519 & SHA-512 (vendored, unmodified)
cmake/qnx-toolchain.cmake  qcc cross-compilation toolchain
scripts/                   deploy.sh, make-demo-packages.sh, collect-report.sh, diag_scenarios.py,
                           misra-check.sh (MISRA C:2012 check with cppcheck)
docs/                      codelab.md, misra.md (MISRA C:2012 compliance and deviations)
```

### 7.3 Use of AI
This project was developed with the help of an AI coding assistant for design discussions, writing, tests, and documentation. The author directed the work, reviewed all changes, reviewed code, built and tested the software on Linux and QNX, and takes full responsibility for it. No code was copied from other projects; `third_party/monocypher` is used unmodified under its licence (see [DESIGN.md §13](DESIGN.md#13-public-references)).

### 7.4 License
Apache License 2.0 — see [LICENSE](LICENSE). `third_party/monocypher` is CC-0 / BSD-2-Clause, see [LICENCE.md](third_party/monocypher/LICENCE.md).