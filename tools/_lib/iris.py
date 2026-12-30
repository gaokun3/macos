# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the SC8280XP adapter from pinned UniXNU and Linux sources."""
from pathlib import Path
import re
import subprocess as sp
import tomllib

from paths import ROOT, SOURCES_LOCK, upstream_repo, firmware_file


def firmware_policy(out: Path):
    from d30 import PROFILE, digest, require
    fw = firmware_file("qcvss8280.mbn")
    sha = PROFILE["firmware_sha256"][fw.name]
    require(digest(fw) == sha, "unknown video firmware")
    (out / "IrisFirmware.inc").write_text(
        f"constexpr unsigned kIrisBytes = {fw.stat().st_size};\n"
        "constexpr unsigned char kIrisSha256[32] = {" +
        ",".join(map(str, bytes.fromhex(sha))) + "};\n")


def source(repo, path):
    rev = tomllib.loads(SOURCES_LOCK.read_text())["upstream"][repo]["commit"]
    aliases = {"gaokun3/linux": "gaokun3-linux", "UniXNU/UniXNU-sheng": "UniXNU-sheng-latest"}
    directory = upstream_repo(aliases.get(repo, repo.split("/")[1]))
    return sp.check_output(["git", "-C", directory, "show", f"{rev}:{path}"])


def scm_info(out: Path):
    """Only the capability IDs needed by the Linux PIL + TZMem transports."""
    raw = source("gaokun3/linux", "drivers/firmware/qcom/qcom_scm.h").decode()
    names = ("SVC_INFO", "INFO_IS_CALL_AVAIL", "PIL_PAS_GET_RSCTABLE",
             "MP_SHM_BRIDGE_ENABLE", "MP_SHM_BRIDGE_DELETE", "MP_SHM_BRIDGE_CREATE", "MP_ASSIGN")
    lines = [raw.splitlines()[0]]
    for name in names:
        pattern = rf"^#define\s+QCOM_SCM_{name}\s+(0x[0-9a-fA-F]+)\s*$"
        value, = re.findall(pattern, raw, re.M)
        lines.append(f"#define GK_SCM_{name} {value}u")
    (out / "IrisInfo.h").write_text("\n".join(lines) + "\n")


def clocks(out: Path):
    """Use the same clock implementation and adaptation in host and kernel tests."""
    out.mkdir(parents=True, exist_ok=True)
    for ext in ("h", "c"):
        name = "Sm8550VideoCc." + ext
        (out / name).write_bytes(source("UniXNU/UniXNU-sm8550-common", "kits/Sm8550Platform/" + name))
    patch = ROOT / "board/gaokun3/patches/iris/video-cc.patch"
    sp.run(["git", "apply", "--no-index", patch], cwd=out, check=True)
    return out / "Sm8550VideoCc.c"


def section(code, first, stop):
    start = code.index(first)
    return code[start:code.index(stop, start)]


def common(out: Path):
    """VPU2 uses the same MMU and shared queues as sheng, with different packets."""
    out.mkdir(parents=True, exist_ok=True)
    repo = "UniXNU/QcomIris"
    for path in ("include/QcomIrisMmu.h", "include/QcomIrisIova.h", "src/IrisIova.c", "src/IrisMmu.c"):
        (out / Path(path).name).write_bytes(source(repo, path))
    # Gen1 VPU2 is not dma-coherent. Match Linux io-pgtable-arm.c for
    # !IOMMU_CACHE and ArmSmmu4K's MAIR 0xff44 (index 0 NC, outer shareable).
    mmu = out / "IrisMmu.c"
    text = mmu.read_text()
    policy = "ArmSmmu4KRead | ArmSmmu4KWrite, 1, 3};"
    if text.count(policy) != 1:
        raise ValueError("review QcomIris range attributes")
    mmu.write_text(text.replace(policy, "ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};"))
    h = source(repo, "include/QcomIrisHfi.h").decode()
    c = source(repo, "src/IrisHfi.c").decode()
    # Extract just the transport. In particular do not pull Gen2 commands,
    # property numbers or its variable length packet writer into the kernel.
    include = (h.splitlines()[0] + '\n#pragma once\n#include <stdint.h>\n#include <stddef.h>\n'
               '#ifdef __cplusplus\nextern "C" {\n#endif\n')
    (out / "IrisQueues.h").write_text(
        include + section(h, "/* iris_core.h, iris_hfi_queue.h */", "/* iris_hfi_gen2_packet.h */")
        + "#ifdef __cplusplus\n}\n#endif\n")
    transport = (section(c, "/* SPDX", "_Static_assert(sizeof(struct qcom_iris_hfi_header)") +
                 section(c, "static void copy_in", "void qcom_iris_hfi_begin"))
    # Firmware owns one index on each ring. Validate in words before the
    # byte conversion (0x40000000 words aliases zero in uint32_t).
    indices = "const uint32_t write_idx = h->write_idx * 4, read_idx = h->read_idx * 4;"
    if transport.count(indices) != 2:
        raise ValueError("review updated QcomIris queue layout")
    transport = transport.replace(indices, """const uint32_t wi = h->write_idx, ri = h->read_idx;
    if (wi >= QCOM_IRIS_IFACEQ_QUEUE_SIZE/4 || ri >= QCOM_IRIS_IFACEQ_QUEUE_SIZE/4) return -1;
    const uint32_t write_idx = wi * 4, read_idx = ri * 4;""")
    transport = transport.replace("if (size <= QCOM_IRIS_CORE_PKT_SIZE && size <= capacity) {",
        """const uint32_t used = write_idx >= read_idx ? write_idx - read_idx :
                          QCOM_IRIS_IFACEQ_QUEUE_SIZE - read_idx + write_idx;
    if (packet && !(size & 3) && size <= used && size <= QCOM_IRIS_CORE_PKT_SIZE && size <= capacity) {""")
    (out / "IrisQueues.c").write_text(transport.replace('"QcomIrisHfi.h"', '"IrisQueues.h"'))
    return [out / name for name in ("IrisMmu.c", "IrisIova.c", "IrisQueues.c")]


def sheng_memory(out: Path):
    """Use sheng's wired table provider and scatter/gather mapper verbatim."""
    code = source("UniXNU/UniXNU-sheng", "package/VideoProbe.cpp").decode()
    (out / "IrisCache.inc").write_text(code.splitlines()[0] + "\n" +
              section(code, "void barrier()", "uint32_t rd("))
    pieces = [code.splitlines()[0], '/* UniXNU-sheng/package/VideoProbe.cpp */', '#include "IrisCache.inc"',
              section(code, "void cleanToPoc(", "void fail("),
              section(code, "struct TablePages {", "struct Video {"),
              section(code, "void *hostAllocate", "int mapPrepared(")]
    (out / "IrisPages.inc").write_text("\n".join(pieces))
    start = code.index("int mapPrepared(")
    (out / "IrisMap.inc").write_text(code.splitlines()[0] + "\n" +
                                     code[start:code.index("\n}", start)+2] + "\n")


def iris2_halt():
    """Adapt Linux Venus v6 venus_halt_axi(), IS_IRIS2 (sm8250-venus)."""
    root = "drivers/media/platform/qcom/venus/"
    venus = source("gaokun3/linux", root+"hfi_venus.c").decode()
    io = source("gaokun3/linux", root+"hfi_venus_io.h").decode()
    fn = section(venus, "static int venus_halt_axi(", "if (IS_V4(hdev->core))")
    body = section(fn, "writel(0x3, cpu_cs_base", "return 0;")
    # SC8280XP uses the SM8250 IRIS2 path, not the 2.1 no-AON variant.
    body = re.sub(r"if \(IS_IRIS2_1\(hdev->core\)\)\s+goto skip_aon_mvp_noc;", "", body)
    body = body.replace("skip_aon_mvp_noc:", "")
    ops = re.findall(r"(writel|readl_poll_timeout)\((.*?)\);", body, re.S)
    order = ["CPU_CS_X2RPMH_V6", "AON_WRAPPER_MVP_NOC_LPI_CONTROL",
             "AON_WRAPPER_MVP_NOC_LPI_STATUS", "WRAPPER_DEBUG_BRIDGE_LPI_CONTROL_V6",
             "WRAPPER_DEBUG_BRIDGE_LPI_CONTROL_V6", "WRAPPER_DEBUG_BRIDGE_LPI_STATUS_V6"]
    names = [re.search(r"\+ (\w+)", args)[1] for _, args in ops]
    if names != order or "mask_val = (BIT(2) | BIT(1) | BIT(0));" not in body:
        raise ValueError("review IRIS2 AXI stop")
    def constant(text, name):
        value, = re.findall(r"^#define\s+"+name+r"\s+(\w+)", text, re.M)
        return int(value, 0)
    delay = constant(venus, "POLL_INTERVAL_US")
    timeout = constant(io, "VBIF_AXI_HALT_ACK_TIMEOUT_US")
    if delay!=50 or timeout!=500000:
        raise ValueError("review IRIS2 poll budget")
    c = ["/* gaokun3/linux hfi_venus.c: venus_halt_axi, IRIS2 */",
         "int qcom_iris_vpu_power_off_controller(const struct qcom_iris_vpu_io *io)", "{"]
    for (op, args), name in zip(ops, names):
        offset = constant(io, name)
        base = {"cpu_cs_base": "CPU_CS", "aon_base": "AON", "wrapper_base": "WRAPPER"}
        reg = base[re.search(r"(\w+_base) \+ ", args)[1]]+f" + {offset:#x}u"
        if op == "writel":
            value = {"0x3": 3, "0x1": 1, "mask_val": 7, "0x00": 0}[args.split(",")[0]]
            c.append(f"    wr(io, {reg}, {value}u);")
        else:
            cond = args.split(",")[2].strip()
            mask, value, step = {"val & BIT(0)": ("1u", 1, 1), "val == 0": ("UINT32_MAX", 0, 3)}[cond]
            c.append(f"    if (!poll(io, {reg}, {mask}, {value}, {delay}, {timeout})) return {step};")
    return "\n".join(c+["    return 0;", "}", ""])


def iris2_bridge():
    """Match the three bridge writes in iris_vpu_set_hwmode before enabling MVS0 HW control."""
    common = source("gaokun3/linux", "drivers/media/platform/qcom/iris/iris_vpu_common.c").decode()
    reset = section(common, "int iris_vpu_set_hwmode(", "return dev_pm_genpd_set_hwmode(")
    writes = re.findall(r"writel\(([^,]+),\s*core->reg_base \+ CPU_CS_AHB_BRIDGE_SYNC_RESET\);", reset)
    if writes != ["CORE_BRIDGE_SW_RESET | CORE_BRIDGE_HW_RESET_DISABLE", "CORE_BRIDGE_HW_RESET_DISABLE", "0x0"]:
        raise ValueError("review IRIS2 AHB bridge reset")
    out = ["bool gk_iris_reset_bridge(const struct qcom_iris_vpu_io *io)", "{",
           "    if (rd(io, CPU_CS_AHB_BRIDGE_SYNC_RESET) != 0) return false;"]
    out.extend(f"    wr(io, CPU_CS_AHB_BRIDGE_SYNC_RESET, {value});" for value in writes)
    out += ["    return rd(io, CPU_CS_AHB_BRIDGE_SYNC_RESET) == 0;", "}"]
    return "\n".join(out)+"\n"


def iris2_interframe(commands):
    """The Gen1 SYS_SET_PROPERTY packet is fixed size, use bounded stack storage."""
    code=section(commands, "static int iris_hfi_gen1_sys_interframe_powercollapse(",
                  "static int iris_hfi_gen1_sys_pc_prep(")
    begin=code.index("packet_size = struct_size(")
    end=code.index("hfi = (struct hfi_enable",begin)
    code=code[:begin]+"""uint32_t words[5]{};
    static_assert(sizeof(*pkt)+sizeof(uint32_t)+sizeof(*hfi)==sizeof(words));
    packet_size=sizeof(words);
    pkt=reinterpret_cast<hfi_sys_set_property_pkt *>(words);
    """+code[end:]
    return code.replace("u32 packet_size;", "uint32_t packet_size;").replace("kfree(pkt);","")


def iris2_debug():
    """Share Venus's bounded debug packet and its wire constants, Linux fc0dc32e."""
    def read(name):
        return source("gaokun3/linux","drivers/media/platform/qcom/venus/"+name).decode()

    header, messages = read("hfi_helper.h"), read("hfi_msgs.h")
    commands = read("hfi_cmds.c")
    code = commands[:commands.index("#include")]
    for key in ("HFI_DEBUG_MSG_ERROR","HFI_DEBUG_MSG_FATAL","HFI_DEBUG_MODE_QUEUE",
                "HFI_PROPERTY_SYS_DEBUG_CONFIG","HFI_MSG_SYS_DEBUG"):
        literal, = re.findall(r"^#define\s+"+key+r"\s+(0x[0-9a-fA-F]+)\s*$",header+"\n"+messages,re.M)
        code += f"constexpr uint32_t {key}={literal};\n"
    code += section(header,"struct hfi_debug_config {","struct hfi_ubwc_config {")
    code += section(commands,"void pkt_sys_debug_config(","void pkt_sys_coverage_config(")
    return (code.replace("u32","uint32_t").replace("void pkt_sys_debug_config","inline void pkt_sys_debug_config")
            .replace("struct_size(pkt, data, 1)", "(sizeof(*pkt)+sizeof(pkt->data[0]))"))


def gen1(out: Path, *, test=False):
    """Share the wrapper and transport. Use SC8280XP's Gen1 command definitions."""
    out.mkdir(parents=True, exist_ok=True)
    repo = "UniXNU/QcomIris"
    header = source(repo, "include/QcomIrisVpu.h").decode()
    body = source(repo, "src/IrisVpu.c").decode()
    # QcomIris exposes the same boot loop and doorbells. Its VPU3 hardware
    # shutdown differs. Use the IRIS2 AXI halt from the same Linux tree.
    header = header[:header.index("/* iris_vpu3_power_off_hardware")] + (
        "bool gk_iris_reset_bridge(const struct qcom_iris_vpu_io *);\n"
        "int qcom_iris_vpu_power_off_controller(const struct qcom_iris_vpu_io *);\n"
        "#ifdef __cplusplus\n}\n#endif\n#endif\n")
    (out / "QcomIrisVpu.h").write_text(header)
    body = body[:body.index("void qcom_iris_vpu3_power_off_hardware")] + body[
        body.index("void qcom_iris_vpu_power_off_controller"):]
    # Gen1's core_arch is zero in iris_hfi_gen1.c, despite HFI_VIDEO_ARCH_OX
    # being one in SYS_INIT. These two fields are not interchangeable.
    body = re.sub(r"^#define SFR_ARCH_OFFSET 1u .*", "#define SFR_ARCH_OFFSET 0u",
                  body, flags=re.M)
    if "#define SFR_ARCH_OFFSET 0u" not in body:
        raise ValueError("unexpected IrisVpu.c")
    # On VPU2 the additional CPU LPI status at 0xb0060 never asserts.
    # Preserve the Venus AON and debug bridge fences, including timeout.
    body = body[:body.index("void qcom_iris_vpu_power_off_controller")] + iris2_halt() + iris2_bridge()
    old = "if ((rd(io, offset) & mask) == value) return true;"
    if body.count(old) != 1:
        raise ValueError("review QcomIris controller poll")
    body = body.replace(old, "uint32_t sample = rd(io, offset);\n"
                        "        if (sample == UINT32_MAX) return false;\n"
                        "        if ((sample & mask) == value) return true;")
    (out / "IrisVpu.c").write_text(body)
    if test:
        fixture = source(repo, "tests/vpu_host.c").decode()
        end = fixture.index("assert(qcom_iris_vpu_watchdog(qcom_iris_vpu_clear")
        fixture = fixture[:fixture.index(";", end)+1].replace("0x30400001", "0x30400000")
        fixture = fixture.replace("static unsigned delays;", "static unsigned delays, blocked, fail, mask_seen, pulses;")
        fixture = fixture.replace("if (o == 0xe0004", "if (o == blocked) return fail;\n    if (o == 0xe0004")
        fixture = fixture.replace("regs[o / 4] = v;}", """
    assert(o!=0xb005c && o!=0xc0014 && o!=0xc0018);
    if (o==0xa0160) {const unsigned values[]={3,2,0};assert(pulses<3 && values[pulses++]==v);}
    if (o==0xb0054) {if (v==7) ++mask_seen; else assert(!v && mask_seen);}
    regs[o / 4] = v;}""")
        fixture += """
    assert(gk_iris_reset_bridge(&io) && pulses==3 && !regs[0xa0160/4]);
    regs[0xa0160/4]=1;assert(!gk_iris_reset_bridge(&io) && pulses==3);regs[0xa0160/4]=0;
    const unsigned lpi[] = {0xe0004, 0xb0058};
    for (unsigned i=0;i<2;++i) {
        blocked=lpi[i];
        fail=i==1 ? 1 : 0;
        assert(qcom_iris_vpu_power_off_controller(&io)==(i ? 3 : 1));
        fail=UINT32_MAX;
        assert(qcom_iris_vpu_power_off_controller(&io)==(i ? 3 : 1));
    }
    blocked=0;
    assert(!qcom_iris_vpu_power_off_controller(&io));
    assert(regs[0xa0168 / 4]==3 && regs[0xe0000/4]==1 && mask_seen==3 && !regs[0xb0054/4]);
    puts("PASS VPU2 Gen1 SFR, IRQ, watchdog and IRIS2 AXI halt, AON and debug bridge");
}
"""
        (out / "vpu_host.c").write_text(fixture)
    path = "drivers/media/platform/qcom/iris/"
    fw = source("gaokun3/linux", path+"iris_firmware.c").decode()
    registers = section(fw, "#define WRAPPER_TZ_BASE_OFFS", "static void iris_reset_cpu_no_tz(")
    if not all(registers.count("WRAPPER_" + k) == 1 for k in (
            "TZ_XTSS_SW_RESET", "CPA_START_ADDR", "CPA_END_ADDR", "FW_START_ADDR",
            "FW_END_ADDR", "NONPIX_START_ADDR", "NONPIX_END_ADDR")):
        raise ValueError("review SC8280XP wrapper registers")
    # Consume the active VPU2 branch of iris_reset_cpu_no_tz() and the
    # platform's exact CP aperture, without importing Linux MMIO helpers.
    regs = section(fw, "static void iris_reset_cpu_no_tz(", "static int iris_set_hw_state_no_tz(")
    regs = regs.split("} else {", 1)[0]
    pattern = r"writel\((.*?),\s*core->reg_base \+ (WRAPPER_\w+)\);"
    writes = re.findall(pattern, regs, re.S)
    expected = ["FW_START", "FW_END", "CPA_START", "CPA_END", "NONPIX_START", "NONPIX_END"]
    if [name for _, name in writes] != ["WRAPPER_"+n+"_ADDR" for n in expected]:
        raise ValueError("review Iris VPU2 firmware window order")
    platform = source("gaokun3/linux", path+"iris_platform_vpu2.c").decode()
    cp = section(platform, "static const struct tz_cp_config tz_cp_config_vpu2[]", "\n};")
    fields = dict(re.findall(r"\.(cp_\w+)\s*=\s*(0x[\da-fA-F]+|0),", cp))
    values = []
    for value, name in writes:
        value = value.replace("fw_size", "kFwRegionSize")
        value = re.sub(r"cp->(cp_\w+)", lambda m: fields[m[1]]+"u", value)
        if not re.fullmatch(r"(?:kFwRegionSize|0|0x[0-9a-fA-F]+u|0u)(?: \+ (?:0x[0-9a-fA-F]+u|0u))?", value):
            raise ValueError("review firmware range " + value)
        values.append("    {" + name + ", " + value + "},")
    registers = registers.replace("BIT(0)", "1u")
    (out / "IrisWrapper.h").write_text(fw.splitlines()[0] + "\n#pragma once\n" + registers)
    (out / "IrisWindows.inc").write_text(fw.splitlines()[0]+"\n"+"\n".join(values)+"\n")
    defs = source("gaokun3/linux", path+"iris_hfi_gen1_defines.h").decode()
    defs = defs.replace("#include <linux/types.h>", "#include <stdint.h>")
    for key, val in (("u8", "uint8_t"), ("u32", "uint32_t"), ("s32", "int32_t")):
        defs = re.sub(r"\b" + key + r"\b", val, defs)
    (out / "iris_hfi_gen1_defines.h").write_text(defs)
    # The Gen1 response handler bounds the image version by this core ABI,
    # independently of how much of the string the status line retains.
    core = source("gaokun3/linux", path+"iris_core.h").decode()
    size, = re.findall(r"^#define\s+IRIS_FW_VERSION_LENGTH\s+([0-9]+)\s*$", core, re.M)
    commands = source("gaokun3/linux", path+"iris_hfi_gen1_command.c").decode()
    (out / "IrisSystem.inc").write_text(commands[:commands.index("#include")] +
        f"constexpr unsigned firmwareVersionBytes = {size};\n" +
        section(commands, "static int iris_hfi_gen1_sys_init(", "static int iris_hfi_gen1_sys_interframe_powercollapse(") +
        iris2_interframe(commands) + iris2_debug() +
        section(commands, "static int iris_hfi_gen1_sys_pc_prep(", "static int iris_hfi_gen1_session_open(").replace(
            "static int iris_hfi_gen1_sys_pc_prep", "static inline int iris_hfi_gen1_sys_pc_prep"))
    # Session state, codec selection and completion live in the adapter.
    # Take the actual wire encoders from Linux.
    session = section(commands, "static int iris_hfi_gen1_session_open(", "static void iris_hfi_gen1_packet_session_cmd(")
    packet = section(commands, "static void iris_hfi_gen1_packet_session_cmd(", "\n}") + "\n}\n"
    (out / "IrisSession.inc").write_text(commands[:commands.index("#include")] +
        "static hfi_session_open_pkt session_open_packet(const iris_inst *inst, uint32_t codec)\n{\n"
        "\tstruct hfi_session_open_pkt packet;\n" +
        section(session, "\tpacket.shdr.hdr.size =", "\treinit_completion(") +
        "\treturn packet;\n}\n\n" + packet.replace("u32 ptype", "uint32_t ptype"))
    sheng = source("UniXNU/UniXNU-sheng", "package/VideoProbe.cpp").decode()
    # Serialize at the video owner's entry. Drop the sheng-specific globals.
    scm = section(sheng, "struct ScmResult {", "// ---- RPMh:")
    scm = re.sub(r"^.*native_video_stats.*\n", "", scm, flags=re.M)
    # Match the A690 PAS transport's memory ordering and clobbers.
    if scm.count('"smc #0"') != 1 or scm.count('"x17", "memory"') != 1:
        raise ValueError("unexpected sheng SCM transport")
    scm = scm.replace('"smc #0"', r'"dsb sy\n\tsmc #0\n\tisb"')
    scm = scm.replace('"x17", "memory"', '"x17", "cc", "memory"')
    (out / "IrisScm.inc").write_text(sheng.splitlines()[0]+"\n"+scm)
    scm_info(out)
    return out / "IrisVpu.c"
