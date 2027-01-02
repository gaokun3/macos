// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Profile.h"
#include <IOKit/IOKitLib.h>
#include <cstdio>
int main() {
    auto service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AGXAccelerator"));
    if (!service) return 2;
    io_connect_t c = 0;
    auto rc = IOServiceOpen(service, mach_task_self(), 0x4147, &c);
    IOObjectRelease(service);
    if (rc) { std::fprintf(stderr,"open %x\n",rc); return 3; }
    NativeAdrenoAbiParams p{};
    NativeAdrenoAbiDeviceInfo d{};
    size_t pn = sizeof p, dn = sizeof d;
    auto qp = IOConnectCallStructMethod(c, NativeAdrenoMethodQuery, nullptr, 0, &p, &pn);
    auto qd = IOConnectCallStructMethod(c, NativeAdrenoMethodGetDeviceInfo, nullptr, 0, &d, &dn);
    IOServiceClose(c);
    if (qp || qd || pn != sizeof p || dn != sizeof d) {
        std::fprintf(stderr,"query=%x/%zu info=%x/%zu\n",qp,pn,qd,dn);
        return 4;
    }
    std::printf("abi=%u input=%u chip=%08x gmem=%u hbb=%u UBWC=%u swizzle=%u tile=%u clientVA=%d align=%llu apertureMiB=%llu trapMatch=%d flags=%x\n",
          p.abi_version,p.input_bits,d.chip_id,d.gmem_bytes,d.highest_bank_bit,d.ubwc_version,
          d.ubwc_swizzle,d.macrotile_mode,!!(d.flags & NativeAdrenoDeviceClientIova),
          d.va_start%gktm::page,d.va_size>>20,d.uche_trap_base==gktm::trap,p.flags);
    std::printf("abiExpected=%u chipExpected=%x maxBO=%llu gmemBase=%llx vaStart=%llx vaEnd=%llx\n",NativeAdrenoAbiVersion,gktm::chip,p.max_bo_bytes,d.gmem_base,d.va_start,d.va_start+d.va_size);
    gktm::Profile profile;
    return profile.init(p,d) ? 0 : 5;
}
