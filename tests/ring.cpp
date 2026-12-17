// SPDX-License-Identifier: MIT
// Packet-level test of the patched upstream ring over private host RAM.
#include "AdrenoPM4.h"
#include "NativeAdrenoRing.h"
#include "XnuMemoryFixture.h"
#include <cassert>
#include <cstdio>
static uint32_t regs[65536], rb[8192], mem[1024];
static unsigned doorbells = 0;
static bool drop;
static int wr(void *, uint32_t n, uint32_t v) {
  assert(n < 65536);
  regs[n] = v;
  if (n == 0x807)
    ++doorbells;
  return 0;
}
static int rd(void *, uint32_t n, uint32_t *v) {
  assert(n < 65536);
  *v = regs[n];
  return 0;
}
static int barrier(void *) { return 0; }
static int lost(void *, int clear, uint32_t *value) {
  assert(!clear);
  *value = drop;
  return 0;
}
static int clean(void *, const volatile uint32_t *p, size_t n) {
  assert(p == rb && n == sizeof rb);
  return 0;
}
static int acquire(void *, volatile uint32_t *p, size_t n) {
  assert(p == mem && n == sizeof mem);
  return 0;
}
void cpTests();
int main() {
  cpTests();
  NativeAdrenoRing ring;
  NativeAdrenoRingIo io{nullptr, wr, rd, barrier, nullptr, lost};
  NativeAdrenoRingCache cache{nullptr, clean, acquire};
  constexpr uint64_t base = 0x104000000ull, fence = base + 0x8000;
  assert(ring.attach(&io, &cache, rb, sizeof rb, base, mem, sizeof mem,
                     fence) == 0);
  assert(regs[0x801] == 1 && regs[0x805] == 1 && regs[0x802] == 0x20c);
  assert(ring.setPreempt(1, 2, 3) == kIOReturnUnsupported);
  uint32_t msg[4] = {0, 0x04010000, 1, 49}, ev1 = 0, ev4 = 0, scratch = 0;
  assert(!AdrenoPM4Type7(0x3f, 3, msg) && !AdrenoPM4Type7(0x46, 1, &ev1));
  assert(!AdrenoPM4Type7(0x46, 4, &ev4) && !AdrenoPM4Type4(0x885, 1, &scratch));
  // Force real wraparound at the end of the ring. The fixture supplies
  // consumption only after inspecting each word and observing a pending fence.
  for (unsigned i = 1; i <= 1024; i++) {
    const unsigned pos = regs[0x807];
    uint32_t id = 0;
    assert(!ring.submitFramed(msg, 4, &id) && id == i);
    assert(regs[0x807] == ((pos + 17) & 8191));
    const uint32_t expected[] = {
        ev1,    0x31,       ev1,        0x18,   ev1,     0x19,
        msg[0], msg[1],     msg[2],     msg[3], scratch, id,
        ev4,    0x80000004, 0x04008004, 1,      id};
    for (unsigned k = 0; k < 17; k++)
      assert(rb[(pos + k) & 8191] == expected[k]);
    assert(ring.observeFence(id, nullptr, 0, nullptr) ==
           NativeAdrenoRingFenceTimeout);
    regs[0x806] = regs[0x807];
    mem[1] = id;
    assert(ring.wait(id, nullptr, 0, nullptr) == NativeAdrenoRingFenceComplete);
  }
  const unsigned saved = doorbells;
  uint32_t id = 0;
  ring.setTimeline(true);
  assert(ring.submitFramed(msg, 4, &id) == kIOReturnUnsupported && !id &&
         doorbells == saved);
  ring.setTimeline(false);
  drop = true;
  assert(ring.submitFramed(msg, 4, &id) == kIOReturnIOError && !id &&
         doorbells == saved + 1);
  assert(ring.submitFramed(msg, 4, &id) != 0 && !id && doorbells == saved + 1);
  puts("PASS A690 1024 framed IBs, wrap, 64-bit fences, dropped doorbell "
       "stopped without replay");
}
