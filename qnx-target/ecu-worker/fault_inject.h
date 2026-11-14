/*
 * Fault injection used to build deliberately broken "v2" packages for the demo.
 * Select at build time: -DECU_INJECT=ECU_INJECT_SEGV (or HANG, LATENCY, LEAK,
 * MALICIOUS). The fault triggers inject_after_ms after the worker starts. The
 * harness only announces itself at notice level: ota-core must detect the
 * symptoms.
 */
#ifndef ECU_FAULT_INJECT_H
#define ECU_FAULT_INJECT_H

#define ECU_INJECT_NONE 0
#define ECU_INJECT_SEGV \
    1 /* NULL pointer write -> SIGSEGV -> HAM CONDDEATH          */
#define ECU_INJECT_HANG \
    2 /* holds the data lock forever -> requests time out        */
#define ECU_INJECT_LATENCY \
    3 /* busy-waits 4.5..5.5 ms per cycle -> deadline misses     */
#define ECU_INJECT_LEAK \
    4 /* leaks 16 KiB per cycle -> procfs memory growth check    */
#define ECU_INJECT_MALICIOUS \
    5 /* tries to kill the other vehicle functions -> EPERM       */

#ifndef ECU_INJECT
#define ECU_INJECT ECU_INJECT_NONE
#endif

#endif /* ECU_FAULT_INJECT_H */
