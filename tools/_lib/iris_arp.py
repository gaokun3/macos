# SPDX-License-Identifier: GPL-2.0-only
"""Extract the CP non-pixel assignment ABI from the board's pinned Linux."""
from pathlib import Path
import re
import iris
from iris_decode import edit, function


def stage(out: Path) -> None:
    def read(name):
        return iris.source("gaokun3/linux", name).decode()
    fw = "drivers/firmware/qcom/"
    scm = read(fw+"qcom_scm.c")
    smc = read(fw+"qcom_scm-smc.c")
    tz = read(fw+"qcom_tzmem.c")
    header = read(fw+"qcom_scm.h")
    vm = read("include/dt-bindings/firmware/qcom,scm.h")
    public = read("include/linux/firmware/qcom/qcom_scm.h")
    raw = "// SPDX-License-Identifier: GPL-2.0-only\n"
    for src, names in ((vm, ("QCOM_SCM_VMID_HLOS","QCOM_SCM_VMID_SELF_OWNER")),
                       (public, ("QCOM_SCM_PERM_READ","QCOM_SCM_PERM_WRITE","QCOM_SCM_PERM_EXEC",
                                 "QCOM_SCM_PERM_RW","QCOM_SCM_PERM_RWX")),
                       (tz, ("QCOM_SHM_BRIDGE_SELF_OWNER","QCOM_SHM_BRIDGE_SELF_OWNER_PERM_SHIFT",
                             "QCOM_SHM_BRIDGE_NUM_VM_SHIFT")),
                       (smc, ("SCM_SMC_N_REG_ARGS","SCM_SMC_FIRST_EXT_IDX","SCM_SMC_N_EXT_ARGS")),
                       (header, ("QCOM_SCM_SVC_MP","QCOM_SCM_MP_ASSIGN","MAX_QCOM_SCM_ARGS"))):
        for name in names:
            line, = re.findall(r"^#define[ \t]+" + name + r"[ \t]+[^\n]+", src, re.M)
            raw += line+"\n"
    raw += iris.section(header, "enum qcom_scm_arg_types {", "#define QCOM_SCM_ARGS(...)")
    raw += next(l for l in header.splitlines() if l.startswith("#define QCOM_SCM_ARGS(...)"))+"\n"
    raw += iris.section(scm, "struct qcom_scm_current_perm_info {", "\n/**")+"\n"
    shm = function(tz[tz.index("int qcom_tzmem_shm_bridge_create("):], "qcom_tzmem_shm_bridge_create")
    start = shm.index("\tpfn_and_ns_perm =")
    end = shm.index("\tret = qcom_scm_shm_bridge_create")
    create = edit(shm[start:end], "qcom_tzmem_vmid == QCOM_SCM_VMID_SELF_OWNER","true")
    raw += """static bool prepare_bridge(uint64_t paddr, uint64_t size, uint64_t args[4]) {
    uint64_t pfn_and_ns_perm, ipfn_and_s_perm, size_and_flags;
    uint64_t ns_vmids = QCOM_SCM_VMID_SELF_OWNER;
    if (!paddr || (paddr & 16383u) || size != 16384 || paddr > UINT64_MAX-size) return false;
""" + create + """
    args[0]=pfn_and_ns_perm; args[1]=ipfn_and_s_perm; args[2]=size_and_flags; args[3]=ns_vmids;
    return true;
}
"""
    pack = function(scm[scm.index("\nint qcom_scm_assign_mem("):], "qcom_scm_assign_mem")
    # A single pre-zeroed 16 KiB WC page contains the three cacheline-aligned
    # lists and the SMCCC extension. No heap pointers cross the firmware ABI.
    body = iris.section(pack, "\t/* Fill source vmid detail */", "\tret = __qcom_scm_assign_mem")
    body = edit(body,"src = ptr;","src = reinterpret_cast<u32 *>(ptr);")
    body = edit(body,"mem_to_map = ptr + ALIGN(src_sz, SZ_64);",
                "mem_to_map = reinterpret_cast<qcom_scm_mem_map_info *>(ptr + ALIGN(src_sz, SZ_64));")
    body = edit(body,"destvm = ptr + ALIGN(mem_to_map_sz, SZ_64) + ALIGN(src_sz, SZ_64);",
                "destvm = reinterpret_cast<qcom_scm_current_perm_info *>(ptr + ALIGN(mem_to_map_sz, SZ_64) + ALIGN(src_sz, SZ_64));")
    body = edit(body,"\tnext_vm = 0;\n","")
    body = edit(body,"\t\tnext_vm |= BIT(newvm->vmid);\n","")
    shape = iris.section(scm[scm.index('static int __qcom_scm_assign_mem('):],".arginfo = ","),\n\t\t.args[0]")
    raw += "constexpr u32 kAssignInfo = " + shape.split(" = ",1)[1] + ");\n"
    raw += "static void pack_acl(unsigned char *ptr,u64 ptr_phys,u64 mem_addr,u64 mem_sz,\n"
    raw += """                     u64 srcvm_bits, const Access *newvm, int dest_cnt, u64 args[4]) {
    u32 *src;
    int i,b;
    auto *mem_to_map = static_cast<qcom_scm_mem_map_info *>(nullptr);
    auto *destvm = static_cast<qcom_scm_current_perm_info *>(nullptr);
    const u64 src_sz=__builtin_popcountll(srcvm_bits)*sizeof(*src);
    const u64 mem_to_map_sz=sizeof(*mem_to_map), dest_sz=dest_cnt*sizeof(*destvm);
    u64 mem_to_map_phys,dest_phys;
""" + body + """
    u64 words[MAX_QCOM_SCM_ARGS]={mem_to_map_phys,mem_to_map_sz,ptr_phys,src_sz,dest_phys,dest_sz,0};
    auto *extra=reinterpret_cast<u64 *>(ptr+192);
    for (unsigned j=0;j<SCM_SMC_N_EXT_ARGS;++j) extra[j]=words[SCM_SMC_FIRST_EXT_IDX+j];
    args[0]=words[0]; args[1]=words[1]; args[2]=words[2]; args[3]=ptr_phys+192;
}
"""
    (out/"IrisArpAcl.inc").write_text(raw)
    sheng=iris.source("UniXNU/UniXNU-sheng","package/QcomDevAuth.cpp").decode()
    transport=iris.section(sheng,"struct ScmRes {","struct DmaBuf {")
    transport=edit(transport,'"smc #0"',r'"dsb sy\n\tsmc #0\n\tisb\n\tdsb sy"')
    transport=edit(transport,'"x17", "memory"','"x17", "cc", "memory"')
    defs=re.findall(r'^constexpr int64_t kScm(?:Interrupted|Busy) = [^;]+;',sheng,re.M)
    assert len(defs)==2
    (out/"IrisArpScm.inc").write_text(sheng.splitlines()[0]+"\n"+"\n".join(defs)+"\n"+transport)


def check(out: Path) -> None:
    import subprocess
    from paths import ROOT
    out.mkdir()
    stage(out)
    exe = out/"arp-abi-host"
    subprocess.run(["xcrun", "clang++", "-std=c++20", "-Wall", "-Wextra", "-Werror",
                    "-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", out, "-I", ROOT/"board/gaokun3/native/iris",
                    ROOT/"tests/iris_arp_host.cpp", "-o", exe], check=True)
    subprocess.run([exe], check=True, timeout=30)
    from platform_a690 import MMU
    native = ROOT/"board/gaokun3/native"
    flags = ["-Wall", "-Wextra", "-Werror", "-O1", "-g", "-fsanitize=address,undefined",
             "-fno-sanitize-recover=all", "-I", MMU, "-I", out]
    obj = []
    for src in (stage_bank(out), MMU/"ArmSmmu4K.c"):
        obj.append(out/(src.stem+".o"))
        subprocess.run(["xcrun", "clang", "-std=c11", *flags, "-c", src, "-o", obj[-1]], check=True)
    # Compile the very same scoped transport as XNU. A mock of the kit
    # alone would miss the order between reading TTBRs and claiming SMRs.
    transport = (native/"GaokunVideoDma.cpp").read_text()
    body = iris.section(transport, "template<unsigned Bank>\nstruct DomainIo {",
                        "    bool put(uint32_t off, uint32_t val)")
    (out/"IrisCpTransport.inc").write_text(transport.splitlines()[0]+"\n"+body+"};\n")
    bank = out/"cp-bank-host"
    subprocess.run(["xcrun", "clang++", "-std=c++20", *flags, "-I", native, "-I", native/"iris",
                    ROOT/"tests/iris_cp_bank_host.cpp", *obj, "-o", bank], check=True)
    subprocess.run([bank], check=True, timeout=30)


def stage_bank(out: Path) -> Path:
    """Give only the encoder an isolated copy of the kit's CBAR policy."""
    from platform_a690 import MMU
    smmu = iris.source("gaokun3/linux", "drivers/iommu/arm/arm-smmu/arm-smmu-qcom.c").decode()
    regs = iris.source("gaokun3/linux", "drivers/iommu/arm/arm-smmu/arm-smmu.h").decode()
    if not re.search(r"^#define\s+ARM_SMMU_CB_FSR_FORMAT\s+GENMASK\(10,\s*9\)\s*$", regs, re.M):
        raise ValueError("review SC8280XP context fault status format")
    vals = {"FSR_FORMAT": 3 << 9}
    for name in ("CB_IDX", "CBAR", "SID", "SID_MASK", "SMMU_BASE", "IOVA_START", "IOVA_END"):
        v, = re.findall(r"^#define\s+QCOM_CPNP_"+name+r"\s+(\w+)", smmu, re.M)
        vals[name] = int(v.rstrip("UL"), 0)
    if vals["CBAR"] != 0x1a20b or vals["CB_IDX"] != 15:
        raise ValueError("review SC8280XP CP non-pixel ownership")
    (out/"IrisCpPins.h").write_text("#pragma once\n"+"".join(
        f"#define GK_CPNP_{k} 0x{v:x}u\n" for k,v in vals.items()))
    # Same isolation as IrisStreams. Do not change the regular kit, its
    # encodings, or the GPU stream policy. Retain its exact readback checks.
    units = ("Context", "Program", "Streams", "Audit")
    ctx = (MMU/"ArmSmmu4KContext.c").read_text()
    ctx = edit(ctx, "v.cbar=0x1f300;", """if (c->asid!=GK_CPNP_CB_IDX || !c->lower || c->upper || c->ttbr0_switched)
        return ArmSmmu4KArgument;
    v.cbar=GK_CPNP_CBAR;""")
    names = [name for u in units for name in re.findall(
        r"^ArmSmmu4KStatus ArmSmmu4K(\w+)\(", (MMU/f"ArmSmmu4K{u}.c").read_text(), re.M)]
    dest = out/"IrisCpKit.c"
    dest.write_text('/* SPDX-License-Identifier: MIT */\n#include "IrisCpPins.h"\n'+
                    "".join(f"#define ArmSmmu4K{n} GkCp{n}\n" for n in names)+ctx+"\n"+
                    "".join(f'#include "ArmSmmu4K{u}.c"\n' for u in units[1:]))
    return dest
