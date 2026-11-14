#ifndef OTA_PLATFORM_QNX_H
#define OTA_PLATFORM_QNX_H

#include "ota_engine.h"

#include <sys/neutrino.h>

/* Pulse code of HAM notifications on the ota-core channel; value =
 * OTA_HAM_VALUE(). */
#define OTA_HAM_PULSE_CODE (_PULSE_CODE_MINAVAIL + 2)

void ota_qnx_log_init(void);
/* chid: ota-core's channel, target of HAM notify pulses. Returns 1 if HAM is
 * available. */
int ota_qnx_platform(ota_platform_t *p, int chid);
/* 1 if a pulse received on scoid was sent by the HAM process (anyone may
 * connect to ota-core). */
int ota_qnx_pulse_from_ham(int scoid);

#endif /* OTA_PLATFORM_QNX_H */
