// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "qbt.h"
#ifdef __cplusplus
extern "C" {
#endif
struct qbt *gk_runtime_attach(const struct qbt_platform *ops);
void gk_runtime_track(struct qbt *q);
void gk_runtime_detach(struct qbt *q);
bool gk_runtime_boundary(const struct qbt *q);
bool gk_runtime_idle(const struct qbt *q);
bool gk_runtime_failed(const struct qbt *q);
void gk_runtime_counts(const struct qbt *,unsigned *wake,unsigned *sleep,unsigned *ack);
#ifdef __cplusplus
}
#endif
