/* SPDX-License-Identifier: GPL-3.0-only */
/* Placeholder: workstream A replaces this file with the GameStream client. */
#include "lume_ml_gamestream.h"

#include <errno.h>

int lume_ml_gs_pair(const LumeMlGsHost *host, const LumeMlGsIdentity *id, const char *pin,
                    const char *device_name, uint32_t pin_wait_ms, const volatile int *cancel_flag,
                    LumeMlTrustStore *store, LumeMlGsPairResult *out) {
    (void)host; (void)id; (void)pin; (void)device_name; (void)pin_wait_ms; (void)cancel_flag;
    (void)store; (void)out;
    return -ENOSYS;
}

int lume_ml_gs_serverinfo(const LumeMlGsHost *host, const LumeMlGsIdentity *id,
                          const char *expected_server_fp, LumeMlGsServerInfo *out) {
    (void)host; (void)id; (void)expected_server_fp; (void)out;
    return -ENOSYS;
}

int lume_ml_gs_find_app(const LumeMlGsHost *host, const LumeMlGsIdentity *id,
                        const char *expected_server_fp, const char *title, uint32_t *app_id_out) {
    (void)host; (void)id; (void)expected_server_fp; (void)title; (void)app_id_out;
    return -ENOSYS;
}

int lume_ml_gs_launch(const LumeMlGsHost *host, const LumeMlGsIdentity *id,
                      const char *expected_server_fp, const LumeMlGsLaunchRequest *req,
                      LumeMlGsLaunchResult *out) {
    (void)host; (void)id; (void)expected_server_fp; (void)req; (void)out;
    return -ENOSYS;
}

const char *lume_ml_gs_strerror(int err) {
    (void)err;
    return "not_implemented";
}
