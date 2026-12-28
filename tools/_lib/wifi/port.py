"""Pinned Tab S8 macOS network stack. No SM8450 controller, MSI or DRAM addresses."""
import hashlib
import json
import subprocess as sp
from tempfile import TemporaryDirectory
from pathlib import Path

from .ath11k import OUT, MODULE, MODULE_REV, require
from .upstream import GTS, GTS_REV, export


def adapt(src):
    """Use the upstream allocator, config helpers and privileged control socket verbatim
    except for bounded DMA translation, heap overflow and our own health checks.
    Keep the polling worker independent of the Tab's optional MSI controller.
    """
    def part(a, b):
        return src[src.index(a):src.index(b, src.index(a))]

    code = (part("// SPDX", "// Scan test") + part("#include <stdint.h>", "#define LOG") +
            '#define LOG(...) ((void)0)\n' +
            part("namespace {", "// ---- the endpoint") +
            '#include "GaokunAthWorker.inc"\n' +
            part("void *heapAlloc", "// A line equal") +
            part("int macFile", "  static const char *const kNames") +
            '  return gaokun_ath_file(base, data, size);\n}\n' +
            part("// ---- configuration space", "// ---- the scan test") +
            part("// ---- the kernel control", "// gts8-wifi-oslog=") +
            '}\nextern "C" void sheng_wifi_wake(void) { gaokun_wifi_wake_irq(); }\n'
            'extern "C" void gaokun_wifi_msi_quiesce(void) { msiQuiesce(); }\n'
            'extern "C" void native_wifi_logf(int, const char *, ...) {}\n' +
            part('extern "C" int sheng_wifi_file(const char *name, const uint8_t **data, size_t *size) {', "// Called on") +
            part("// Called on", "  uint32_t oslog") +
            '#include "GaokunAthRun.inc"\n}\n')
    # Preserve Tab S8's single IOVA free list. Translate the CPU side of each
    # allocation to one of the ten independent, virtually disjoint WC slabs.
    sig = "uint8_t *window, uint64_t windowPa"
    require(code.count(sig) == 2, "Tab S8 window ABI drift")
    code = '#include <IOKit/IOPlatformExpert.h>\n#include "GaokunAthDma.h"\n' + code.replace(sig, "GaokunAthDma *window, uint64_t windowPa")
    for old, new in (
        # TX and MSI use one sticky wait event. A second flag costs an extra
        # empty pump after each wake and has no independent consumer here.
        ("volatile uint32_t gWake;", ""),
        ("struct { uint8_t *va; uint64_t pa;", "struct { GaokunAthDma *va; uint64_t pa;"),
        ("bool memInit(uint8_t *va, uint64_t pa, uint32_t bytes) {",
         "bool memInit(GaokunAthDma *va, uint64_t pa, uint32_t bytes) {\n"
         "  if (!va || !va->valid(pa, bytes)) return false;"),
        ("bzero(va, 4096);", "bzero(va->base[0], GaokunAthDma::msi);"),
        ("!want || want > gMem.bytes", "!want || want > GaokunAthDma::slab"),
        ("start = (b.off + align - 1) & ~(align - 1)", "start = GaokunAthDma::start(b.off, align, n)"),
        ("    const uint32_t tail = b.size - pad - n;",
         "    auto *cpu = gMem.va->at(start, n);\n    if (!cpu) return nullptr;\n"
         "    const uint32_t tail = b.size - pad - n;"),
        ("bzero(gMem.va + start, n);", "bzero(cpu, n);"),
        ("return gMem.va + start;", "return cpu;"),
        ("  if (!q || q < gMem.va || q >= gMem.va + gMem.bytes) return;\n"
         "  const uint32_t off = uint32_t(q - gMem.va);",
         "  const uint32_t off = gMem.va->offset(q, 1);\n  if (off == gMem.bytes) return;"),
        ("memMap(void *p, size_t, int)", "memMap(void *p, size_t len, int)"),
        ("  return q >= gMem.va && q < gMem.va + gMem.bytes ? gMem.pa + uint64_t(q - gMem.va) : 0;",
         "  const uint32_t off = gMem.va->offset(q, len);\n  return off < gMem.bytes ? gMem.pa + off : 0;"),
        ("void *heapAlloc(size_t n) {", "void *heapAlloc(size_t n) {\n  if (n > SIZE_MAX - 16) return nullptr;"),
        ("  const uint32_t o = cfgOffset(off), w", "  if (!v || !cfgValid(cfgOffset(off), size)) return EINVAL;\n  const uint32_t o = cfgOffset(off), w"),
        ("  const uint32_t o = cfgOffset(off), at", "  if (!cfgValid(cfgOffset(off), size)) return EINVAL;\n  const uint32_t o = cfgOffset(off), at"),
    ):
        require(code.count(old) == 1, "Tab S8 adapter drift: " + old)
        code = code.replace(old, new)
    return code


def adapt_net(src):
    """Adapt Tab S8's Gts8WifiNet.cpp for gaokun3:
    1. Tap inbound Ethernet frames into /dev/bpf via bpf_tap_in() before stripping
       the 14-byte header so IPConfiguration's router ARP probe completes immediately
       instead of stalling IPv4/DNS publish for 60 s.
    2. Make APPLE80211_IOC_POWER (power=1) idempotent when the radio is already on.
       Otherwise `nw_wifi_power(1)` unconditionally calls `clear_connection(NW_STA_IDLE)`,
       dropping active associations or aborting in-flight auto-join scans on redundant
       `setairportpower en0 on` / airportd power assertions.
    """
    rx_old = (
        '  mbuf_pkthdr_setlen(m, length); mbuf_pkthdr_setrcvif(m, gIf);\n'
        '  mbuf_pkthdr_setheader(m, mbuf_data(m)); mbuf_adj(m, 14);   // the stack wants the Ethernet header apart from the payload'
    )
    rx_new = (
        '  mbuf_pkthdr_setlen(m, length); mbuf_pkthdr_setrcvif(m, gIf);\n'
        '  // Deliver inbound Ethernet frames to /dev/bpf before stripping the 14-byte header:\n'
        '  // ifnet_input() does not call bpf_tap_in(), and macOS IPConfiguration\'s arp_client_detect()\n'
        '  // reads router ARP replies via /dev/bpf (without this tap, RouterARP stalls IPv4/DNS\n'
        '  // publish for 60 s). Lock-free early return when no BPF listener is attached.\n'
        '  bpf_tap_in(gIf, DLT_EN10MB, m, nullptr, 0);\n'
        '  mbuf_pkthdr_setheader(m, mbuf_data(m)); mbuf_adj(m, 14);   // the stack wants the Ethernet header apart from the payload'
    )
    require(src.count(rx_old) == 1, "Tab S8 wifi-net rx bpf_tap_in drift")
    old = (
        '    case kPower: { uint32_t in[6]; if (copy_in(rq, in, sizeof in)) return EFAULT; '
        'gUserJoin = true; gPower = in[2] != 0; log(6, "wifi-net: power set %u", in[2]); '
        'if (!gPower) disconnect_user(); nw_wifi_power(gPower); sheng_wifi_wake(); '
        'post_event(kEvPowerChanged, nullptr, 0); return 0; }'
    )
    new = (
        '    case kPower: {\n'
        '      uint32_t in[6]; if (copy_in(rq, in, sizeof in)) return EFAULT;\n'
        '      gUserJoin = true;\n'
        '      const bool want = in[2] != 0;\n'
        '      nw_wifi_status raw{}; nw_wifi_status_get(&raw);\n'
        '      if (want && gPower && raw.state != NW_STA_OFF) {\n'
        '        log(6, "wifi-net: power set 1 (already on, state=%u)", unsigned(raw.state));\n'
        '        post_event(kEvPowerChanged, nullptr, 0);\n'
        '        return 0;\n'
        '      }\n'
        '      gPower = want;\n'
        '      log(6, "wifi-net: power set %u", in[2]);\n'
        '      if (!gPower) disconnect_user();\n'
        '      nw_wifi_power(gPower); sheng_wifi_wake();\n'
        '      post_event(kEvPowerChanged, nullptr, 0); return 0;\n'
        '    }'
    )
    require(src.count(old) == 1, "Tab S8 wifi-net kPower drift")
    # Use the same Apple80211 notification as Tab S8's power ioctl.
    # The poller already sees a powered, idle radio. Do not cycle it.
    return (
        src.replace(rx_old, rx_new).replace(old, new)
        + '\nextern "C" void gaokun_wifi_power_ready(void);\n'
        + 'extern "C" void gaokun_wifi_power_ready(void) {\n'
        + '  if (gIf) post_event(kEvPowerChanged, nullptr, 0);\n}\n'
    )


def objects(tree, out, cc, includes):
    archive = OUT / "libAth11kCore.a"
    report = json.loads((OUT / "ath11k.json").read_text())
    require(report["gts8wifi"] == GTS_REV and report["module"] == MODULE_REV and
            report["objects"] == 110 and not report["unresolved"] and
            report["sha256"] == hashlib.sha256(archive.read_bytes()).hexdigest(), "Rebuild ath11k-core")
    joined = out / "GaokunAthCore.o"
    # ld -r -all_load drops arm64e.kernel archive members on Xcode 27.
    # Pass every object explicitly, as in the upstream relocatable link.
    with TemporaryDirectory(dir=out) as unpack:
        sp.run(["xcrun", "ar", "-x", archive], cwd=unpack, check=True)
        objects = sorted(Path(unpack).glob("*.o"))
        require(len(objects) == report["objects"], "Incomplete core")
        sp.run(["xcrun", "ld", "-arch", "arm64e", "-r", "-platform_version", "ios",
                "27.0", "27.0",
                # XNU links __DATA,__const into read-only __DATA_CONST.
                "-rename_section", "__TEXT", "__const", "__DATA", "__const",
                "-rename_section", "__TEXT", "__cstring", "__DATA", "__const",
                "-o", joined, *objects], check=True)
        require("_nw_wifi_start" in sp.check_output(["xcrun", "nm", "-gj", "-U", joined],
                text=True).splitlines(), "Core dropped by linker")
    result = [joined]
    with TemporaryDirectory(dir=out) as td:
        tmp = Path(td)
        export(GTS, GTS_REV, tmp / "tab", *("package/" + f for f in
               ("Gts8WifiNet.cpp", "Gts8WifiStack.cpp", "WifiScan.h", "WifiScanResult.h", "WifiScanPolicy.h")))
        export(MODULE, MODULE_REV, tmp / "linux", "include")
        pkg = tmp / "tab/package"
        stack = pkg / "Gts8WifiStack.cpp"
        stack.write_text(adapt(stack.read_text()))
        net = pkg / "Gts8WifiNet.cpp"
        net.write_text(adapt_net(net.read_text()))
        for src in [stack, net]:
            obj = out / (src.stem + ".o")
            cc(tree, src, obj, [*includes, f"-I{tmp}/linux/include", f"-ffile-prefix-map={tmp}=.",
                                "-Wno-sign-conversion", "-Wno-shadow"])
            result.append(obj)
    return result
