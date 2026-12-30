# SPDX-License-Identifier: GPL-2.0-only
"""Stage SC8280XP Gen1 encoder packets in an isolated host fixture only."""
from pathlib import Path
import re

import iris
import iris_decode as dec
from paths import ROOT


def stage(out: Path, *, refresh=False) -> Path:
    # Do not touch the runtime decoder staging directory or its capability checks.
    if out.exists() and not refresh:
        raise ValueError("encoder fixture requires a fresh directory")
    out.mkdir(exist_ok=refresh)
    calc, = dec.stage(out)
    root = out / "video-gen1"
    shim = root / "iris_instance.h"
    text = dec.edit(shim.read_text(), "u32 session_id; bool source_changed;",
                    "u32 session_id, enc_raw_width, enc_raw_height, enc_scale_width, "
                    "enc_scale_height, frame_rate; bool source_changed;")
    text = dec.edit(text, "struct iris_platform_data {",
                    "struct iris_platform_data { const struct tz_cp_config *tz_cp_config_data;")
    text = dec.edit(text, "struct iris_core {", "struct iris_core { void *dev;")
    shim.write_text(text)
    cmd = dec.linux("iris_hfi_gen1_command.c")
    # Use the production wire sink and the real Linux encoder variants, including
    # raw timestamps in us and separate visible/allocated dimensions.
    adapter = (ROOT / "board/gaokun3/native/GaokunVideoPackets.c").read_text()
    body = iris.section(adapter, '#include "GaokunVideoPackets.h"', '#include "video-gen1/IrisCommands.inc"')
    body = dec.edit(body, "u64 timestamp;", "u64 timestamp;\n    u32 flags, cp_slot, cp_dma;\n    u64 cp_phys;")
    body += """
#define div_u64(n,d) ((n)/(d))
#define NSEC_PER_USEC 1000ULL
"""
    resolution = dec.edit(dec.function(cmd, "iris_hfi_gen1_set_resolution"),
        "!iris_drc_pending(inst) && !(inst->sub_state & IRIS_INST_SUB_FIRST_IPSC)",
        "!inst->source_changed")
    body += "static " + dec.function(dec.linux("iris_utils.c"), "iris_fmt_is_10bit") + resolution
    # The capture-side call is the one that carries the Q16 frame rate.
    body += dec.edit(dec.function(cmd, "iris_hfi_gen1_set_frame_rate"),
                     "\tif (V4L2_TYPE_IS_OUTPUT(plane))\n\t\treturn 0;\n", "")
    for name in ("set_stride", "set_raw_format", "set_num_bufs", "queue_input_buffer",
                 "queue_output_buffer", "buf_type_from_driver"):
        body += dec.function(cmd, "iris_hfi_gen1_" + name)
    body += dec.function(dec.commands(), "iris_hfi_gen1_queue_internal_buffer")
    table = dec.linux("iris_hfi_gen1.c")
    body += iris.section(table, "static const u32 sm8250_enc_ip_int_buf_tbl[]", "};") + "};\n"
    # Extract shared stream/window constants from the same pinned tree as HFI.
    smmu = iris.source("gaokun3/linux", "drivers/iommu/arm/arm-smmu/arm-smmu-qcom.c").decode()
    buf = dec.linux("iris_buffer.c")
    for name in ("QCOM_CPNP_CB_IDX", "QCOM_CPNP_SID", "QCOM_CPNP_SID_MASK",
                 "QCOM_CPNP_IOVA_START", "QCOM_CPNP_IOVA_END", "QCOM_VMID_CP_NON_PIXEL",
                 "IRIS_ENC_ARP_CP_SLOT_SIZE", "IRIS_ENC_ARP_CP_SLOTS", "IRIS_VMID_CP_NON_PIXEL"):
        src = smmu if name.startswith("QCOM") else buf
        value, = re.findall(r"^#define\s+" + name + r"\s+(\w+)", src, re.M)
        if value == "SZ_256K":
            value = "(256u * 1024u)"
        body += f"#define {name} {value}\n"
    (out / "IrisEncoder.inc").write_text(body)
    # Keep the Linux ownership/rollback sequence intact. Only test doubles
    # for IDA, SCM and IOMMU are supplied by the host test.
    cp = dec.function(buf, "iris_enc_arp_to_cp_nonpixel")
    cp += dec.function(buf, "iris_enc_arp_from_cp_nonpixel")
    (out / "IrisEncoderArp.inc").write_text(cp)
    return calc


def check(out: Path) -> None:
    import subprocess

    flags = ["-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
             "-Wno-unused-parameter", "-Wno-unused-function",
             "-I", ROOT / "board/gaokun3/native", "-I", out]
    calc = stage(out)
    exe = out / "encoder-host"
    subprocess.run(["xcrun", "clang", *flags, ROOT / "tests/video_encode_host.c", calc,
                    "-o", exe], check=True)
    subprocess.run([exe], check=True, timeout=30)


if __name__ == "__main__":
    import tempfile

    with tempfile.TemporaryDirectory() as td:
        check(Path(td) / "encoder")


def picture(out: Path, *, live=False) -> list[Path]:
    """Keep Gen1 encoder layout, C symbols and shims private to this trial."""
    if out.name!="iris-avc" or out.is_symlink():
        raise ValueError("invalid AVC staging directory")
    calc = stage(out, refresh=True)
    inc = out / "IrisEncoder.inc"
    body = inc.read_text()
    body += dec.function(dec.linux("iris_hfi_gen1_command.c"), "iris_hfi_gen1_session_drain")
    if live:
        body += dec.function(dec.linux("iris_ctrls.c"),"iris_h264_level_hfi")
        body += dec.function(dec.linux("iris_ctrls.c"),"iris_hevc_level_hfi")
        venus = iris.source("gaokun3/linux","drivers/media/platform/qcom/venus/hfi_helper.h").decode()
        idr, = re.findall(r"^#define\s+HFI_PROPERTY_CONFIG_VENC_IDR_PERIOD\s+(0x\w+)", venus, re.M)
        if int(idr,0)!=0x2006002:
            raise ValueError("review Gen1 IDR period ABI")
        body += "#define HFI_PROPERTY_CONFIG_VENC_IDR_PERIOD " + idr + "\n"
    inc.write_text(body)
    src = ROOT/"board/gaokun3/native/iris"/("GaokunAvcLive.c" if live else "GaokunAvcPackets.c")
    syms = set(re.findall(r"^(?:inline\s+)?(?:bool|u32|int|uint32_t|void|u64)\s+(\w+)\(",
                          calc.read_text()+"\n"+(calc.parent/"IrisBuffers.inc").read_text(), re.M))
    if not {"iris_vpu_buf_size","iris_get_buffer_size","qcom_iris_buffer_size","is_scaling_enabled"} <= syms:
        raise ValueError("review encoder symbol namespace")
    prefix = "".join(f"#define {name} gk_avc_{name}\n" for name in sorted(syms))
    units = []
    for inp, stem in [(calc, "IrisAvcBuffers"), (src, "IrisAvcPackets")]:
        dest = inp.with_name(stem+".c") if inp==calc else out/(stem+".c")
        dest.write_text("// SPDX-License-Identifier: GPL-2.0-only\n"+prefix+inp.read_text())
        units.append(dest)
    return units
