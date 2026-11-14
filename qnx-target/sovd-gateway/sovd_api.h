/*
 * ASAM SOVD resource model of the gateway (portable, host-tested).
 * Resource names and response shapes follow the public Eclipse OpenSOVD
 * reference implementation (see DESIGN.md §12).
 */
#ifndef SOVD_API_H
#define SOVD_API_H

#include "ratelimit.h"
#include "fault_store.h"
#include "http.h"
#include "sovd_backend.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SOVD_BASE "/sovd/v1"
#define SOVD_VERSION_INFO "/sovd/version-info"
#define SOVD_COMPONENT_ID "hpc"

typedef struct {
    const sovd_backend_t *backend;
    fault_store_t *faults;
    const char *www_dir;      /* NULL: no static files                */
    const char *token;        /* NULL: PUT/DELETE without auth        */
    const char *cors_origin;  /* NULL: no CORS headers                */
    const char *version;      /* gateway version for version-info     */
    ratelimit_t *write_limit; /* NULL: PUT/DELETE/POST not rate limited */
} sovd_api_t;

/* http_handler_t compatible: user = sovd_api_t*. */
void sovd_api_handle(void *api, const http_request_t *req,
                     http_response_t *resp);

#ifdef __cplusplus
}
#endif

#endif /* SOVD_API_H */
