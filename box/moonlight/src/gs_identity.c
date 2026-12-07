/* SPDX-License-Identifier: GPL-3.0-only */
/* Placeholder: workstream A replaces this file with the client identity store. */
#include "lume_ml_gamestream.h"

#include <errno.h>
#include <stddef.h>

int lume_ml_gs_identity_load_or_create(const char *state_dir, LumeMlGsIdentity **out) {
    (void)state_dir;
    if (out) *out = NULL;
    return -ENOSYS;
}

void lume_ml_gs_identity_free(LumeMlGsIdentity *id) {
    (void)id;
}

int lume_ml_gs_identity_cert_fp(const LumeMlGsIdentity *id, char out_hex[LUME_ML_SHA256_HEX_LEN + 1u]) {
    (void)id;
    if (out_hex) out_hex[0] = '\0';
    return -ENOSYS;
}
