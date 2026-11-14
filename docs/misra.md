# MISRA C:2012 compliance

The production C code of this repository (`qnx-target/`, `host/`) follows the
**Mandatory and Required** guidelines of MISRA C:2012 (including its amendments).
Advisory guidelines are not enforced. Out of scope: `tests/` (host unit tests) and
`third_party/` (vendored Monocypher, used as is).

Compliance is checked with the MISRA addon of [cppcheck](https://cppcheck.sourceforge.io/):

```sh
sudo apt install cppcheck          # or any cppcheck >= 2.13 with addons/misra.py
scripts/misra-check.sh             # every production file, exit code 1 on findings
scripts/misra-check.sh qnx-target/common/sbuf.c   # selected files
cmake --build build-host --target misra            # same, from CMake
```

The script reports rule numbers only: the MISRA rule texts are copyrighted and not part
of this repository. cppcheck does not cover every MISRA guideline (in particular the
undecidable ones and the Directives); those are handled by review.

Current result (cppcheck 2.19): `misra-check: 26 file(s), no Mandatory/Required findings`.

## Enforcement outside cppcheck

| Rule | How |
|------|-----|
| 17.3 (Mandatory, no implicit function declaration) | The compiler: `-Werror=implicit-function-declaration` (CMakeLists.txt). The addon cannot judge it because it does not see the POSIX/QNX system headers, so the check script leaves this rule to the compiler. |
| 16.3 (unconditional `break` ends every switch-clause) | Review: the addon accepts `return` as a clause terminator, the code does not use it — clauses assign a result and `break`, with a single `return` after the switch. |
| 13.5 (no side effects in the right operand of `&&`/`\|\|`) | Review: the addon does not see side effects through pointer arguments, so calls that write an output (`stat()`, `signal_value()`, `ecu_config_validate()`, ...) are sequenced in separate statements instead of chained with `&&`/`\|\|`. |
| 1.1 / 1.3 (standard C, no undefined behaviour) | `-std=gnu11 -Wall -Wextra -Wshadow -Wformat=2`, zero warnings with gcc and qcc. GNU extensions are limited to `__attribute__((format))` and `__atomic_*` builtins (the target compiler is gcc-based qcc). |

## Deviations

MISRA Compliance:2020 permits deviations from Required rules when they are justified and
recorded. Project-wide deviations (D1–D5) are suppressed in `scripts/misra-check.sh`;
local deviations (D6–D9) are marked at each use with
`/* cppcheck-suppress misra-c2012-X.Y ; Deviation Dn: ... */` on the line before the
deviating code.

### Project-wide

| Id | Rule | Use | Justification and safeguards |
|----|------|-----|------------------------------|
| D1 | 21.6 `<stdio.h>` | `snprintf()` to format into fixed-size buffers, `fopen()`/`fgets()`/`fprintf()` for configuration files, the audit log and the host tools | The QNX/POSIX target has a hosted C library and the services are POSIX processes. Only bounded functions are used (`snprintf`, `fgets`; no `gets`, `sprintf`, `scanf`), formats are string literals checked by `-Wformat=2` and `__attribute__((format))`, truncation is either detected or harmless (log/status text). |
| D2 | 21.3 `<stdlib.h>` memory management | Package and HTTP buffers (`sbuf_t`), log collection, the OTA verification job | Sizes are bounded by explicit limits (`SBUF_DEFAULT_LIMIT`, package/request size limits), every allocation result is checked, each buffer has a single owner that frees it on every path; no allocation in the ECU worker cyclic path. |
| D3 | 17.1 `<stdarg.h>` | printf-like logging helpers (`elog`, `flog`, `sb_printf`, ...) that forward to `vsnprintf()`/`vslogf()` | All of them carry `__attribute__((format(printf, ...)))` so the arguments are type-checked against the literal format at compile time. |
| D4 | 21.10 `<time.h>` | `clock_gettime()` for timeouts and timestamps, `gmtime_r()`/`strftime()` for ISO-8601 times | Timeouts use `CLOCK_MONOTONIC`; only reentrant variants are used; times are informational (logs, audit, SOVD responses). |
| D5 | 21.5 `<signal.h>` | `sigaction()` for SIGTERM/SIGINT/SIGCHLD and to ignore SIGPIPE in the service `main()`s | Handlers only store to a `volatile sig_atomic_t` flag (or call async-signal-safe functions); a POSIX service must handle termination signals to shut down cleanly. |

### Local

| Id | Rule | Where | Justification and safeguards |
|----|------|-------|------------------------------|
| D6 | 17.2 recursion | `jtok.c` `parse_value()`/`parse_container()`; `ota_engine.c` synchronous job path (`start_job()` → `finish_job()` → `finish_prepare()` → `do_execute()` → `start_job()`) | JSON nesting is bounded by `JT_MAX_DEPTH` (32): deeper input is rejected before recursing, so the stack use is bounded. The engine chain recurses at most once (prepare → execute; execute never starts another job) and only when the platform has no asynchronous job runner. |
| D7 | 11.6 cast between pointer and integer | QNX APIs that pass integers in pointer arguments, e.g. `ThreadCtl(_NTO_TCTL_RUNMASK, (void *)mask)` | Mandated by the QNX API; the value is never dereferenced. |
| D8 | 21.8 `getenv()`/`exit()` | Host simulator configuration override; fatal start-up failures in service `main()` paths | Only where documented at the use: start-up time, no resources that need orderly release. |
| D9 | 22.10 `errno` | `errno` read right after a POSIX/QNX function (`open`, `read`, `opendir`, `shm_open`, `recv`, ...) reported failure through its return value | POSIX specifies that these functions set `errno` on failure. `errno` is only read immediately after the failure is detected (it is saved before any other call), which is the intent of Rules 22.8–22.10. |

For the C standard library functions that are errno-setting functions in the MISRA sense
(`strtol`, `strtoul`, `strtoll`, `strtoull`, `strtod`, ...) Rules 22.8 and 22.9 are followed
without deviation: `errno` is zeroed before the call and tested after it.
