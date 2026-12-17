// SPDX-License-Identifier: BSD-2-Clause-Patent
// No SCM instructions or physical writes. Use the actual pinned MBN and
// instrument the boundary between the image parser and the PAS transport.
#include "GaokunZap.h"
#include "QcomScm.h"
#include <cassert>
#include <cstdio>
#include <cstring>
namespace {
using namespace gaokun;
unsigned phase, failAt;
const Device *active;
int ok(void *) { return 0; }
int publish(void *, const Span *s) {
    assert(!phase && s->bytes == 16384 && s->pa == active->in.command.pa + 0x10000);
    assert(!memcmp(s->cpu, active->metadata, 6708));
    auto *p = static_cast<uint8_t *>(s->cpu);
    for (unsigned i=6708; i<16384; ++i) assert(!p[i]);
    phase = 1;
    return failAt == 1;
}
bool pas(uint32_t op, uint32_t types, uint64_t id, uint64_t b, uint64_t c, int64_t *monitor, uint64_t *result) {
    assert(id == 13);
    if (phase == 1) {
        assert(op == QCOM_SCM_PAS_INIT_IMAGE && types == 0x82 && b == active->in.command.pa + 0x10000 && !c);
    } else if (phase == 2) {
        assert(op == QCOM_SCM_PAS_MEM_SETUP && types == 3 && b == 0x8bf00000 && c == 4096);
    } else {
        assert(phase == 4 && op == QCOM_SCM_PAS_AUTH_AND_RESET && types == 1 && !b && !c);
    }
    ++phase;
    *monitor = (failAt == phase && phase == 2) ? -1 : 0;
    *result = failAt == phase && phase != 2 ? 5 : 0;
    return true;
}
int stage(void *, uint64_t pa, Image payload, size_t extent) {
    assert(phase == 3 && pa == 0x8bf00000 && extent == 4096);
    assert(payload.data == active->in.zap.data + 0x3000 && payload.bytes == 0x838);
    ++phase;
    return failAt == 4;
}
} // namespace

void zapTests(const gaokun::Device &prepared) {
    using namespace gaokun;
    Device d = prepared;
    active = &d;
    d.step = Step::CpZap;
    d.retain = d.claimed = 1;
    d.owner.healthy = d.owner.barrier = ok;
    d.owner.publish = publish;
    auto *raw = static_cast<uint8_t *>(d.in.command.cpu);
    uint8_t next = raw[0x14000];
    raw[0xffff] = 0x5a;
    for (failAt=0; failAt<=6; failAt++) {
        phase = 0;
        Zap z{pas, stage, nullptr, Zap::Empty, 0, 0};
        d.zap.segment[2].file_offset = failAt == 6 ? 0x3001 : 0x3000;
        int rc = authenticate(d,z);
        assert((rc == 0) == !failAt && (z.stage == Zap::Verified) == !failAt);
        const unsigned expected = failAt == 6 ? 0 : failAt ? failAt : 5;
        assert(phase == expected && raw[0xffff] == 0x5a && raw[0x14000] == next);
        assert(authenticate(d,z) && phase == expected);
    }
    active = nullptr;
    puts("PASS host-only PAS13 ordering, 4 KiB staging, 16 KiB metadata isolation, 6 rejection paths");
}
