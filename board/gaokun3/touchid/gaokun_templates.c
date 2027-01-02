/* SPDX-License-Identifier: LGPL-2.1-or-later
 * GDIX5125 decoding and thresholds adapted from libfprint-gaokun
 * drivers/gaokun3_fpcmd/gaokun3_fpcmd.c. One frame per distinct press.
 */
#include "gaokun_templates.h"
#include <math.h>
#include <string.h>

#define GK_MIN_RIDGE_RMS 20.0
#define GK_GAIN 50.0
#define smaller(a,b) ((a) < (b) ? (a) : (b))
#define larger(a,b) ((a) > (b) ? (a) : (b))

void gk_erase(void *p, size_t n)
{
    volatile uint8_t *v = p;
    while (n--) *v++ = 0;
}

static bool
gx_in_range (const uint16_t *v)
{
  for (size_t i = 0; i < GK_PIXELS; i++)
    if (v[i] > 4095)
      return false;
  return true;
}

static double
gx_highpass (const uint16_t *raw, const uint16_t *base, double *hp)
{
  const int w = GK_WIDTH, h = GK_HEIGHT, box = 3;
  double d[GK_PIXELS];
  double sum2 = 0.0;

  for (size_t i = 0; i < GK_PIXELS; i++)
    d[i] = (double) base[i] - (raw ? raw[i] : 0);
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++)
      {
        double sum = 0.0;
        int n = 0;
        int y0 = larger (0, y - box), y1 = smaller (h - 1, y + box);
        int x0 = larger (0, x - box), x1 = smaller (w - 1, x + box);

        for (int yy = y0; yy <= y1; yy++)
          for (int xx = x0; xx <= x1; xx++)
            {
              sum += d[(size_t) yy * w + xx];
              n++;
            }
        double v = d[(size_t) y * w + x] - sum / n;
        hp[(size_t) y * w + x] = v;
        sum2 += v * v;
      }
  gk_erase (d, sizeof d);
  return sqrt (sum2 / GK_PIXELS);
}

static bool
decode (const uint16_t *raw, const uint16_t *base, Gaokun3Frame *frame, double *hp, double *pattern)
{
  double rms;

  if (!gx_in_range (raw) || !gx_in_range (base))
    return false;
  rms = gx_highpass (raw, base, hp);
  if (rms < GK_MIN_RIDGE_RMS)
    return false;

  if (gx_highpass (NULL, base, pattern) > 1.0)
    {
      double dot = 0.0, norm = 0.0;

      for (size_t i = 0; i < GK_PIXELS; i++)
        {
          dot += hp[i] * pattern[i];
          norm += pattern[i] * pattern[i];
        }
      if (dot > 0)
        {
          double share = smaller (0.5, dot / norm);
          double sum2 = 0.0;

          for (size_t i = 0; i < GK_PIXELS; i++)
            {
              hp[i] -= share * pattern[i];
              sum2 += hp[i] * hp[i];
            }
          rms = sqrt (sum2 / GK_PIXELS);
          if (rms < GK_MIN_RIDGE_RMS)
            return false;
        }
    }

  memset (frame, 0, sizeof (*frame));
  frame->width = GK_WIDTH;
  frame->height = GK_HEIGHT;
  for (size_t i = 0; i < GK_PIXELS; i++)
    {
      double v = 128.0 + hp[i] * GK_GAIN / rms + 0.5;

      frame->pixels[i] = v < 0 ? 0 : v > 255 ? 255 : (uint8_t) v;
    }
  return gaokun3_quality_check (frame, NULL, NULL);
}

bool gk_decode(const uint16_t *raw, const uint16_t *base, Gaokun3Frame *frame)
{
    double hp[GK_PIXELS], pattern[GK_PIXELS];
    memset(frame, 0, sizeof *frame);
    bool ok = decode(raw, base, frame, hp, pattern);
    gk_erase(hp, sizeof hp);
    gk_erase(pattern, sizeof pattern);
    if (!ok) gk_erase(frame, sizeof *frame);
    return ok;
}

static bool quality(const Gaokun3Frame *f, float minimum)
{
    float coverage;
    return f->width == GK_WIDTH && f->height == GK_HEIGHT &&
           gaokun3_quality_check(f, &coverage, NULL) && coverage >= minimum;
}

static bool compare(const GkTemplate *t, const Gaokun3FeatureSet *probe, float *best)
{
    *best = 0;
    for (unsigned i = 0; i < t->count; ++i) {
        Gaokun3FeatureSet ref = gaokun3_feature_extract(&t->frames[i]);
        bool valid = ref.n_feats > 0;
        float s = valid ? gaokun3_match_score(probe, &ref) : 0;
        gaokun3_feature_set_free(&ref);
        if (!valid || !isfinite(s)) return false;
        if (s > *best) *best = s;
    }
    return true;
}

bool gk_append(GkTemplate *t, const Gaokun3Frame *frame)
{
    if (t->count >= GK_STEPS || !quality(frame, 0.6f)) return false;
    Gaokun3FeatureSet probe = gaokun3_feature_extract(frame);
    float repeat;
    bool ok = probe.n_feats > 0 && compare(t, &probe, &repeat) && repeat < 60;
    gaokun3_feature_set_free(&probe);
    if (ok) t->frames[t->count++] = *frame;
    return ok;
}

#include <stdio.h>
unsigned gk_identify(const GkTemplate *slots, const Gaokun3Frame *frame)
{
    if (!quality(frame, 0)) {
        fprintf(stderr, "[gaokun-matcher] probe failed quality check\n");
        fflush(stderr);
        return 0;
    }
    Gaokun3FeatureSet probe = gaokun3_feature_extract(frame);
    unsigned best_slot = 0;
    float best_score = 0.0f;
    float scores[GK_SLOTS] = {0};
    for (unsigned i = 0; probe.n_feats > 0 && i < GK_SLOTS; ++i) {
        float score = 0.0f;
        if (!slots[i].count) continue;
        if (slots[i].count != GK_STEPS || !compare(&slots[i], &probe, &score)) {
            best_slot = 0;
            best_score = 0.0f;
            break;
        }
        scores[i] = score;
        if (score > best_score) {
            best_score = score;
            best_slot = i + 1;
        }
    }
    float second_best = 0.0f;
    for (unsigned i = 0; i < GK_SLOTS; ++i) {
        if (i + 1 != best_slot && scores[i] > second_best) second_best = scores[i];
    }
    unsigned result = (best_score >= 22.0f && (second_best < 1.0f || best_score >= second_best * 1.4f)) ? best_slot : 0;
    fprintf(stderr, "[gaokun-matcher] feats=%d scores=[%.1f,%.1f,%.1f,%.1f,%.1f] best=%u(%.1f) -> %u\n",
            probe.n_feats, scores[0], scores[1], scores[2], scores[3], scores[4], best_slot, best_score, result);
    fflush(stderr);
    gaokun3_feature_set_free(&probe);
    return result;
}

/* Fixed-size v1. No pointers, structure padding or unused pixel tails. */
static void header(uint8_t out[16], uint32_t uid, unsigned slot)
{
    memcpy(out, "GK3GDX01", 8);
    for (int i = 0; i < 4; ++i) out[8+i] = (uint8_t)(uid >> (8*i));
    out[12] = (uint8_t)slot;
    out[13] = GK_STEPS;
    out[14] = GK_WIDTH;
    out[15] = GK_HEIGHT;
}

bool gk_pack(const GkTemplate *t, uint32_t uid, unsigned slot, uint8_t *out, size_t len)
{
    if (len != GK_BYTES || !slot || slot > GK_SLOTS || t->count != GK_STEPS) return false;
    for (unsigned i = 0; i < GK_STEPS; ++i)
        if (!quality(&t->frames[i], 0.6f)) return false;
    header(out, uid, slot);
    for (unsigned i = 0; i < GK_STEPS; ++i)
        memcpy(out + 16 + i * GK_PIXELS, t->frames[i].pixels, GK_PIXELS);
    return true;
}

bool gk_unpack(GkTemplate *t, uint32_t uid, unsigned slot, const uint8_t *in, size_t len)
{
    uint8_t expected[16];
    gk_erase(t, sizeof *t);
    header(expected, uid, slot);
    if (len != GK_BYTES || !slot || slot > GK_SLOTS || memcmp(in, expected, 16)) return false;
    for (unsigned i = 0; i < GK_STEPS; ++i) {
        Gaokun3Frame *f = &t->frames[i];
        f->width = GK_WIDTH;
        f->height = GK_HEIGHT;
        memcpy(f->pixels, in + 16 + i * GK_PIXELS, GK_PIXELS);
        if (!quality(f, 0.6f)) {
            gk_erase(t, sizeof *t);
            return false;
        }
    }
    t->count = GK_STEPS;
    return true;
}
