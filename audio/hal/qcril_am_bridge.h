/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef JOAN_QCRIL_AM_BRIDGE_H
#define JOAN_QCRIL_AM_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int32_t (*qcril_am_set_params_fn)(void *ctx, const char *kvpairs);
typedef void (*qcril_am_get_params_fn)(void *ctx, const char *keys,
                                       char *reply, size_t reply_len);

void *qcril_am_bridge_start(void *ctx,
                            qcril_am_set_params_fn set_cb,
                            qcril_am_get_params_fn get_cb);
void qcril_am_bridge_stop(void *handle);
void qcril_am_bridge_notify_audio_ready(void *handle);

#ifdef __cplusplus
}
#endif

#endif /* JOAN_QCRIL_AM_BRIDGE_H */
