// SPDX-License-Identifier: MIT
// Independently audit every packet and destination before the p12 run.
#include "pm4_relay.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static uint64_t qword(const uint32_t *p) {
    return p[0] | (uint64_t)p[1] << 32;
}

int main(void) {
    GkBatch b;
    AdrenoPM4Packet packets[3 + GkPixels];
    size_t n = 0;
    assert(gk_encode(&b) == 0);
    assert(AdrenoPM4Plan(b.words, GkWords, packets, 3 + GkPixels, &n) == AdrenoPM4Success);
    assert(n == 67 && GkWords == 453);
    const uint64_t src = GK_SCRATCH_VA + GkSrc * 4, dst = GK_SCRATCH_VA + GkDst * 4;
    assert(GK_SCRATCH_VA == 0x10400c000ULL && src + GkPixels * 4 < dst &&
           dst + GkPixels * 4 < GK_SCRATCH_VA + 4096);

    uint32_t page[GkPageWords];
    gk_seed(page);
    GkCheck c;
    assert(gk_verify(page, &c) && c.src_errors == 64 && c.dst_errors == 64 && !c.guard_errors);
    for (size_t i = 0; i < n; ++i) {
        AdrenoPM4Packet p = packets[i];
        const uint32_t *arg = b.words + p.header_word + 1;
        assert(p.type == 7);
        if (i == 0) {
            assert(p.identifier == 0x3d && p.payload_words == 66 && qword(arg) == src);
            memcpy(page + GkSrc, arg + 2, GkPixels * 4);
        } else if (i == 1 || i == n - 1) {
            assert(p.identifier == 0x12 && !p.payload_words);
        } else {
            assert(p.identifier == 0x73 && p.payload_words == 5 && !arg[0]);
            uint64_t to = qword(arg + 1), from = qword(arg + 3);
            assert(from == src + (i - 2) * 4);
            assert(!(to & 3) && to >= dst && to < dst + GkPixels * 4);
            unsigned index = (to - GK_SCRATCH_VA) / 4;
            assert(page[index] == GK_GUARD);
            page[index] = page[GkSrc + i - 2];
        }
    }
    assert(!gk_verify(page, &c));
    assert(page[GkDst] == gk_pixel(56) && page[GkDst+7] == gk_pixel(0));
    page[1023] ^= 1;
    page[GkSrc] ^= 1;
    page[GkDst+63] ^= 1;
    assert(gk_verify(page, &c) && c.src_errors == 1 && c.dst_errors == 1 && c.guard_errors == 1);
    const uint32_t rgb=0x291763;
    assert(!relay_encode(&b,rgb) && relay_matches(&b,rgb));
    assert(!relay_matches(&b,rgb^1) && !relay_matches(&b,0) && !relay_matches(&b,1u<<24));
    for (unsigned i=0;i<GkWords;++i) {
        b.words[i]^=1;
        assert(!relay_matches(&b,rgb));
        b.words[i]^=1;
    }
    gk_seed(page);
    assert(relay_verify(page,rgb,&c));
    for (unsigned i=0;i<GkPixels;++i) {
        page[GkSrc+i]=b.words[3+i];
        page[GkDst+(i%8)*8+7-i/8]=b.words[3+i];
    }
    assert(!relay_verify(page,rgb,&c) && relay_verify(page,rgb^1,&c));
    puts("PASS 453 single-word mutations and stale RGB rejected");
    puts("PASS 67 PM4 packets, 453 words, one 4 KiB page, stale/corrupt/guard rejection");
}
