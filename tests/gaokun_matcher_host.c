/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "../board/gaokun3/touchid/gaokun_templates.h"

static uint16_t base[GK_PIXELS], raw[GK_PIXELS];
static GkTemplate slots[GK_SLOTS], restored;
static uint8_t record[GK_BYTES];

/* A repeatable synthetic ridge field. Each placement scrolls the same
 * field through the sensor, with independent read noise on verification. */
static Gaokun3Frame sample(int offset, int type, int noise)
{
    for (int i = 0; i < GK_PIXELS; i++) {
        double x = i % GK_WIDTH, y = i / GK_WIDTH + offset;
        double phase = type == 0 ? x : type == 1 ? y : .7*x + .8*y;
        double ridge = 0;
        for (int k = 1; k <= 12; ++k) {
            double a = k * (1.74 + type);
            ridge += 76 * cos(phase + .46*x*sin(a) + .46*y*cos(a));
        }
        raw[i] = (uint16_t)(base[i] - 900 + ridge + noise*((i*17)%13 - 6));
    }
    Gaokun3Frame f;
    assert(gk_decode(raw, base, &f));
    return f;
}

/* Preserve each (keypoint, descriptor) pair and all ridge pixels. Changing
 * enumeration alone used to drop this positive below the match threshold
 * when qsort put a tilted pose first among 100+ equal-support proposals. */
static void check_feature_order(const Gaokun3Frame *probe, const Gaokun3Frame *ref)
{
    Gaokun3FeatureSet a = gaokun3_feature_extract(probe);
    Gaokun3FeatureSet b = gaokun3_feature_extract(ref);
    assert(a.n_feats > 1 && b.n_feats > 1);
    uint32_t state = 1;
    float minimum = 100;
    for (int pass = 0; pass < 32; ++pass) {
        for (int j = a.n_feats - 1; j > 0; --j) {
            state = 1664525u * state + 1013904223u;
            int k = (int)((state >> 8) % (unsigned)(j + 1));
            if (j == k) continue;
            Gaokun3Keypoint kp = a.kps[j];
            a.kps[j] = a.kps[k];
            a.kps[k] = kp;
            unsigned char tmp[sizeof *a.descs];
            memcpy(tmp, a.descs[j], sizeof tmp);
            memcpy(a.descs[j], a.descs[k], sizeof tmp);
            memcpy(a.descs[k], tmp, sizeof tmp);
        }
        float score = gaokun3_match_score(&a, &b);
        if (!(score >= 37 && score <= 100))
            fprintf(stderr, "pass=%d features=%d/%d score=%.4f\n",
                    pass, a.n_feats, b.n_feats, score);
        assert(score >= 37 && score <= 100);
        if (score < minimum) minimum = score;
    }
    printf("PASS 32 keypoint permutations, minimum score %.4f\n", minimum);
    gaokun3_feature_set_free(&a);
    gaokun3_feature_set_free(&b);
}

int main(void)
{
    Gaokun3Frame f;
    for (int i = 0; i < GK_PIXELS; i++) base[i] = 2900 + (i*7)%17;
    assert(!gk_decode(base, base, &f));
    raw[0] = 4096;
    assert(!gk_decode(raw, base, &f));
    assert(!gk_pack(slots, 501, 1, record, sizeof record));
    for (int type = 0; type < 2; ++type) {
        GkTemplate *t = slots + type;
        for (int i = 0; i < GK_STEPS; ++i) {
            f = sample(i * 151, type, 0);
            assert(gk_append(t, &f));
            assert(!gk_append(t, &f));
        }
        assert(t->count == GK_STEPS);
    }
    puts("PASS decode range, flat rejection, enrollment and duplicate rejection");
    assert(gk_pack(slots + 1, 501, 2, record, sizeof record));
    assert(gk_unpack(&restored, 501, 2, record, sizeof record));
    assert(!memcmp(&restored, slots + 1, sizeof restored));
    slots[1] = restored;
    assert(!gk_unpack(&restored, 502, 2, record, sizeof record) && !restored.count);
    assert(!gk_unpack(&restored, 501, 1, record, sizeof record));
    assert(!gk_unpack(&restored, 501, 2, record, sizeof record - 1));
    record[15] ^= 1;
    assert(!gk_unpack(&restored, 501, 2, record, sizeof record));
    puts("PASS serialized template round trip, UID, slot, length and geometry");
    f = sample(3, 0, 2);
    assert(gk_identify(slots, &f) == 1);
    check_feature_order(&f, &slots[0].frames[0]);
    f = sample(151 + 3, 1, 2);
    assert(gk_identify(slots, &f) == 2);
    slots[2] = slots[1];
    assert(!gk_identify(slots, &f));
    slots[2].count = GK_STEPS - 1;
    assert(!gk_identify(slots, &f));
    slots[2].count = 0;
    f = sample(0, 2, 2);
    assert(!gk_identify(slots, &f));
    puts("PASS shifted noisy 1:N positives, ambiguous and negative rejection");
}
