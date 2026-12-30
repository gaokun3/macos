// SPDX-License-Identifier: BSD-2-Clause-Patent
// Hardware flags alone cannot distinguish the board from another VT
// implementation. Require a complete isolated run on the board too.
#pragma once
#include <stdio.h>
#include <stdbool.h>
#include <string.h>

struct GkVtStats {
    unsigned up, mask, state, runs;
    int result;
    unsigned fault, maps;
    unsigned long long bytes;
    unsigned rx, late, pv, opens, messages, created, closed;
    unsigned in, out, pic, queued, errors, hosterr, sessionerr;
    unsigned dropped, skipped, hoststage, dbufcancel;
    int hostvalue;
};

static inline bool gk_stats_parse(const char *line,struct GkVtStats *s) {
    int used=0;
    if (!line || !s) return false;
    int n=sscanf(line,
        "GK3VT up=%u mask=%x state=%u runs=%u errno=%d fault=%x maps=%u bytes=%llu rx=%u late=%u "
        "pv=%u opens=%u messages=%u sessions=%u/%u in=%u out=%u pic=%u queued=%u errors=%u hosterr=%u sessionerr=%u "
        "dropped=%u skipped=%u hoststage=%u/%d dbufcancel=%u%n",
        &s->up,&s->mask,&s->state,&s->runs,&s->result,&s->fault,&s->maps,&s->bytes,&s->rx,&s->late,
        &s->pv,&s->opens,&s->messages,&s->created,&s->closed,&s->in,&s->out,&s->pic,&s->queued,
        &s->errors,&s->hosterr,&s->sessionerr,&s->dropped,&s->skipped,&s->hoststage,&s->hostvalue,&s->dbufcancel,&used);
    return n==27 && used>0 && !line[used];
}

static inline bool gk_stats_idle(const struct GkVtStats *s) {
    return s && s->up==1 && s->pv==2 && !s->state && !s->fault && !s->result &&
           s->created==s->closed && !s->maps && !s->bytes;
}

// A clean pre-power refusal can precede a new attempt. A completed test
// still needs an error-free, idle final state and all frame counter deltas.
static inline bool gk_stats_can_start(const struct GkVtStats *s) {
    if (!s || s->result != -102) return gk_stats_idle(s);
    struct GkVtStats copy=*s;
    copy.result=0;
    return gk_stats_idle(&copy);
}

static inline bool gk_stats_match(const struct GkVtStats *a,const struct GkVtStats *b,
                                  unsigned count,bool hevc) {
    if (!gk_stats_can_start(a) || !gk_stats_idle(b) || !count || count>2048 ||
        (hevc ? (a->mask&7)!=7 : !(a->mask&1)) || a->mask!=b->mask) return false;
    return b->runs>a->runs && b->opens && b->messages>a->messages && b->rx>a->rx &&
           b->created>a->created && b->late==a->late && b->errors==a->errors &&
           b->hosterr==a->hosterr && b->sessionerr==a->sessionerr &&
           b->dropped==a->dropped && b->skipped==a->skipped && b->dbufcancel==a->dbufcancel &&
           b->in-a->in==count && b->out-a->out==count && b->pic-a->pic==count;
}
