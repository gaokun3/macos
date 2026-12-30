# SPDX-License-Identifier: GPL-2.0-only
"""Stage the pinned QcomIris VT host, session layout and board-independent helpers."""
from pathlib import Path
import subprocess as sp
from iris import section, source
from paths import ROOT
from iris_decode import kit, function, edit

def base():
    session = kit("src/IrisSession.c")
    core = kit("src/IrisCore.c")
    s = session[:session.index('#include')]
    s += '#include "QcomIrisCore.h"\n'
    s += '#include "GaokunIrisLive.h"\n#define EBUSY 16\n'
    s += section(session, '#define EINVAL_', '#define UNSPECIFIED_COLOR_FORMAT')
    s += section(session, 'void qcom_iris_session_init(', '    const struct cap_def *defs = encoder ?')
    s += """    s->caps[QcomIrisCapBitDepth].value=BIT_DEPTH_8;
    s->caps[QcomIrisCapStage].value=1;
    s->caps[QcomIrisCapPipe].value=num_vpp_pipe;
"""
    s += section(session, '    /* iris_vdec_inst_init /', '/* ---- internal buffers')
    for name in ["cap_value", "codec_align"]:
        s+=next(x for x in session.splitlines() if x.startswith("static uint32_t "+name+"("))+"\n"
    s += function(session,'query').replace("static struct qcom_iris_buffer_query query(", "struct qcom_iris_buffer_query gk_iris_query(")
    s += function(session,'create_internal').replace("static int create_internal(", "int gk_iris_allocate(").replace(" = query(s);"," = gk_iris_query(s);")
    s += function(session,'destroy_internal').replace("static void destroy_internal(", "void gk_iris_free(")
    s += edit(function(session,"qcom_iris_decoder_set_format"), "!w || !h", "!gk_iris_dimensions(w,h)")
    s += function(session,'fail') + function(session,'qcom_iris_session_fail')
    for name in ("qcom_iris_core_session_id","qcom_iris_core_add_session","qcom_iris_core_remove_session"):
        s += function(core,name)
    return s


def stage(out: Path, *, avc=False) -> Path:
    root=out/"vt"
    root.mkdir(parents=True,exist_ok=True)
    for name in ("QcomIrisSession.h","QcomIrisDevice.h","QcomIrisCore.h"):
        s=kit("include/"+name)
        if name=="QcomIrisSession.h":
            s=edit(s,'#include "QcomIrisHfi.h"', '#include "GaokunIrisState.h"')
            s=edit(s,'struct qcom_iris_session {','struct qcom_iris_session {\n    struct gk_gen1_state g1;')
        elif name=="QcomIrisCore.h":
            s=edit(s,'#include "QcomIrisHfi.h"', '#include "IrisQueues.h"')
        (root/name).write_text(s)
    (root/"IrisSessionBase.c").write_text(base())
    for name in ("VtWire.h","VtHost.cpp","VtParavirt.cpp","IrisMedia.h","IrisMedia.cpp"):
        (root/name).write_text(kit("kernel/"+name))
    sp.run(["git","apply","--no-index","--whitespace=error",str(ROOT/"board/gaokun3/patches/iris/vt-host.patch")],cwd=root,check=True)
    if avc:
        for change in ("vt-avc.patch","vt-rt.patch"):
            sp.run(["git","apply","--no-index","--whitespace=error",
                    str(ROOT/"board/gaokun3/patches/iris"/change)],cwd=root,check=True)
    # The board selects the offered formats after firmware bring-up or
    # explicit frame tests. No Gen2 or encoder fallback.
    host=(root/"VtHost.cpp").read_text()
    for required in ("gaokun_iris_hevc_enabled()", "vp9Offered() {return gaokun_iris_vp9_enabled();}",
                     "av1Offered() { return false; }", "if (!vtVerbose()) return;"):
        if required not in host:
            raise ValueError("missing VT gate " + required)
    transport=(root/"VtParavirt.cpp").read_text()
    if "captureMessage(" in transport or "vt_paravirt_capture_pa" in transport:
        raise ValueError("unexpected VT content capture")

    # The original device plumbing operates under the media lock.
    board=source("UniXNU/UniXNU-sheng", "package/VideoProbe.cpp").decode()
    block=section(board,"bool QcomIrisDeviceWait(","void QcomIrisDeviceReleaseInternal(")
    block+=function(board,"QcomIrisDeviceReleaseInternal")
    block=block.replace("v.lock","owner.lock")
    block=edit(block,"IOMallocType(QcomIrisBuffer);","IOMallocType(QcomIrisBuffer);\n    if (!b) return -ENOMEM;")
    (root/"IrisDeviceInternals.inc").write_text(board.splitlines()[0]+"\n"+block)
    return root
