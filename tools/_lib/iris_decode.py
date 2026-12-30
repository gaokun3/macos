# SPDX-License-Identifier: GPL-2.0-only
"""Stage the SC8280XP Gen1 decoder using the pinned Linux and QcomIris sources."""
from __future__ import annotations

from pathlib import Path
import re

from iris import source, section


def linux(name: str) -> str:
    return source("gaokun3/linux", "drivers/media/platform/qcom/iris/"+name).decode()


def kit(name: str) -> str:
    return source("UniXNU/QcomIris", name).decode()


def edit(s, old, new):
    if s.count(old) != 1:
        raise ValueError("review Iris source near " + old[:60])
    return s.replace(old, new)


def function(s: str, name: str) -> str:
    i = s.index(name+"(")
    start = s.rfind("\n", 0, i)+1
    return s[start:s.index("\n}", i)+2]+"\n"


def commands() -> str:
    # Linux performs the format negotiation in these functions. Pass the
    # resulting native Gen1 property structs to a bounded packet sink.
    cmd = linux("iris_hfi_gen1_command.c")
    code = cmd[:cmd.index("#include")]
    utils=linux("iris_utils.c")
    uh=linux("iris_utils.h")
    code += section(uh, "#define NUM_MBS_PER_FRAME", "\n\n")+"\n"
    code += 'static '+function(utils,"iris_res_is_less_than")
    code += 'static '+function(utils,"iris_fmt_is_10bit")
    for name in ("decide_core", "set_raw_format", "set_format_constraints",
                 "set_num_bufs", "set_multistream", "set_resolution", "set_bufsize"):
        fn = function(cmd, "iris_hfi_gen1_"+name)
        if name == "set_resolution":
            fn = edit(fn, "!iris_drc_pending(inst) && !(inst->sub_state & IRIS_INST_SUB_FIRST_IPSC)",
                      "!inst->source_changed")
            # Decoder dimensions only. Do not compile an encoder command path.
            start = fn.index("if (inst->domain == ENCODER)")
            end = fn.index("ret = hfi_gen1_set_property", start)
            wh = section(fn[start:end], "fs.width = inst->fmt_src", "\n\t\t}")
            fn = fn[:start]+wh+"\n\t\t"+fn[end:]
            start = fn.index("if (inst->domain == DECODER)")
            end = fn.index("return hfi_gen1_set_property", start)
            wh = section(fn[start:end], "fs.buffer_type = HFI_BUFFER_OUTPUT2", "\n\t}")
            fn = fn[:start]+wh+"\n\t"+fn[end:]
        if name == "set_bufsize":
            # query_buffer_requirements is false on iris_hfi_gen1_data.
            start = fn.index("if (inst->core->iris_firmware_data->query_buffer_requirements)")
            fn = fn[:start]+fn[fn.index("if (iris_split_mode_enabled", start):]
            fn = edit(fn, "inst->core->iris_firmware_desc->get_vpu_buffer_size(inst, BUF_DPB)",
                      "iris_get_buffer_size(inst, BUF_DPB)")
        code += edit(fn, "u32 plane)", "u32 plane __attribute__((unused)))")
    # ETB, FTB, drain and metadata. Carry all zero-initialisation from
    # the downstream queue fixes. Include no raw encoder input path.
    etb = function(cmd, "iris_hfi_gen1_queue_input_buffer")
    etb = edit(etb, "\tstruct hfi_session_empty_buffer_uncompressed_pkt uncom_ip_pkt = {};\n", "")
    code += etb[:etb.index("} else {")]+"}\n\treturn -EINVAL;\n}\n"
    code += function(cmd, "iris_hfi_gen1_queue_output_buffer")
    drain = function(cmd, "iris_hfi_gen1_session_drain")
    code += drain[:drain.index("if (inst->domain == ENCODER)")]+ "return -EINVAL;\n}\n"
    internal = function(cmd, "iris_hfi_gen1_queue_internal_buffer")
    internal = edit(internal, "int_pkt = kzalloc(packet_size, GFP_KERNEL);",
                    "u32 storage[32] = {};\n\tif (packet_size > sizeof(storage)) return -EINVAL;\n"
                    "\tint_pkt = (void *)storage;")
    internal = edit(internal, "kfree(int_pkt);", "")
    internal = edit(internal, "buffer_type == -EINVAL", "buffer_type == (u32)-EINVAL")
    code += function(cmd, "iris_hfi_gen1_buf_type_from_driver")+internal
    # On Gen1 FIRST_IPSC is also a reconfiguration. The decoder gives
    # BIN and SCRATCH_1 back before the host queues the new workspace.
    unset = function(cmd, "iris_hfi_gen1_session_unset_buffers")
    unset = edit(unset, "pkt = kzalloc(packet_size, GFP_KERNEL);",
                 "u32 storage[16] = {};\n\tif (packet_size > sizeof(storage)) return -EINVAL;\n"
                 "\tpkt = (void *)storage;")
    unset = edit(unset, "buffer_type == -EINVAL", "buffer_type == (u32)-EINVAL")
    unset = unset[:unset.index("ret = iris_hfi_queue_cmd_write(")] + (
        "ret = iris_hfi_queue_cmd_write(inst->core, pkt, pkt->shdr.hdr.size);\n\treturn ret;\n}\n")
    code += unset
    order = section(linux("iris_hfi_gen1.c"), "static const u32 sm8250_vdec_input_config_param_default[]", "};")
    return code+order+"};\n"


def stage(out: Path) -> list[Path]:
    root = out/"video-gen1"
    (root/"linux").mkdir(parents=True, exist_ok=True)
    (out/"QcomIrisBuffers.h").write_text(kit("include/QcomIrisBuffers.h"))
    (root/"linux/types.h").write_text(kit("shim/linux/types.h"))
    shim = kit("shim/iris_instance.h").replace("#include <linux/types.h>", '#include "linux/types.h"')
    shim = edit(shim, "struct iris_core {", "struct iris_core { const struct gk_gen1_channel *channel;")
    shim = edit(shim, "struct iris_inst {", "struct iris_inst { u32 session_id; bool source_changed;")
    (root/"iris_instance.h").write_text(shim)
    for h in ("iris_vpu_buffer.h", "iris_hfi_gen1_defines.h", "iris_hfi_gen2_defines.h"):
        (root/h).write_text(linux(h).replace("<linux/types.h>", '"linux/types.h"'))
    calc = linux("iris_vpu_buffer.c")
    calc = edit(calc, "#define HFI_MAX_COL_FRAME", "static "+function(linux("iris_utils.c"),
                  "iris_fmt_is_10bit")+"#define HFI_MAX_COL_FRAME")
    (root/"IrisVpuBuffer.c").write_text(calc)
    buffers = kit("src/IrisBuffers.c")
    # Omit QcomIris's vpu30_4v-specific HEVC persist padding. Use the
    # SC8280XP kernel's own table including its Gen1 SCRATCH_1 aggregation.
    a = buffers.index("    /* The HEVC decoder's persist buffer")
    buffers = buffers[:a]+buffers[buffers.index("    return size;", a):]
    buffers = buffers.replace("if (!q || type <", "if (!q || q->encoder || (unsigned)q->codec > QcomIrisCodecVp9 || type <")
    (root/"IrisBuffers.inc").write_text(buffers)
    (root/"IrisCommands.inc").write_text(commands())
    return [root/"IrisVpuBuffer.c"]


def probes(out: Path):
    """Fixed, generated one-frame inputs. The software pictures never enter the driver."""
    import hashlib
    from paths import ROOT
    d = ROOT/"tests/fixtures/iris"
    import json
    cases = []
    vectors=json.loads((d/"vectors.json").read_text())
    for suffix in ("", "-4"):
        for name in ("h264", "hevc", "main10"):
            file = name+suffix+".au"
            data = (d/file).read_bytes()
            v=vectors[file]
            sha=v["compressed"]
            refs=v["pictures"]
            lengths=v["lengths"]
            if (hashlib.sha256(data).hexdigest()!=sha or len(lengths)!=len(refs) or
                    len(refs)!=(4 if suffix else 1) or sum(lengths)!=len(data) or
                    not all(type(x) is int and 0<x<65536 for x in lengths)):
                raise ValueError("unexpected Iris fixture " + file)
            digest = b"".join(bytes.fromhex(x) for x in refs)
            if len(digest)!=32*len(refs):
                raise ValueError("invalid reference")
            cases.append('    {"/private/var/db/gaokun-video/'+file+'",'+str(len(data))+','+
                         str(len(refs))+',{'+",".join(map(str,lengths))+'},{'+
                         ",".join(map(str,bytes.fromhex(sha)))+'},{'+",".join(map(str,digest))+'}}')
    (out/"IrisVectors.inc").write_text("static const Vector vectors[]={\n"+",\n".join(cases)+"\n};\n")
