# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the SC8280XP Iris tests using the pinned sources from make fetch."""
from pathlib import Path
import subprocess as sp
import sys
import tempfile
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/"tools/_lib"))
from platform_a690 import MMU, QCOM
from paths import firmware_file
import iris
import iris_decode
import iris_vt_suite
import iris_encode
import iris_arp


def hosts(work):
    iris_host(work)
    def build_c(path, *opts):
        obj = work / (path.stem + ".o")
        sp.run(["xcrun", "clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-c",
                *opts, path, "-o", obj], check=True)
        return obj

    transport_objects=[build_c(work/"IrisQueues.c"), build_c(work/"IrisVpu.c")]
    import iris_decode
    video_c = iris_decode.stage(work) + [ROOT/"board/gaokun3/native/GaokunVideoPackets.c"]
    iris_decode.probes(work)
    packet_objects = [build_c(path, "-I", work, "-Wno-unused-parameter", "-Wno-unused-function")
                      for path in video_c]
    bank_kit = [build_c(MMU / f"ArmSmmu4K{n}.c") for n in ("", "Context", "Program")]
    deps = {
            "video_v1_host": ["-I", QCOM, build_c(QCOM / "QcomMdt.c")],
            "video_packets_host": ["-I", work, *packet_objects],
            "video_survey_host": ["-I", work],
            "video_domain_host": ["-I", work, "-I", MMU, *bank_kit],
            "video_power_host": ["-I", work, build_c(iris.clocks(work))],
            "video_hfi_host": ["-I", work, *transport_objects],
            "video_decode_host": ["-I", work, *packet_objects, *transport_objects],
    }
    deps["video_hfi_encoder"] = ["-DGK3_IRIS_ARP_TRIAL=1", "-DGK3_IRIS_VT=1", *deps["video_hfi_host"]]
    native = ROOT/"board/gaokun3/native"
    avc = [build_c(unit, "-I", native, "-I", native/"iris", "-I", work/"iris-avc",
                   "-Wno-unused-function", "-Wno-unused-parameter")
           for unit in iris_encode.picture(work/"iris-avc")]
    deps["iris_avc_frame_host"] = [*deps["video_hfi_encoder"], "-I", native/"iris", *avc, *packet_objects]
    for name in deps:
        source = "video_hfi_host" if name=="video_hfi_encoder" else name
        sp.run(["xcrun", "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-I", ROOT/"board/gaokun3/native",
                ROOT/"tests"/(source+".cpp"), *deps.get(name, []),
                "-o", work/name], check=True)
        args = [firmware_file("qcvss8280.mbn")] if name == "video_v1_host" else []
        sp.run([work/name, *args], check=True)

def iris_host(work):
    objects = iris.common(work)
    iris.sheng_memory(work)
    fixture = work / "mmu_host.c"
    fixture.write_bytes(iris.source("UniXNU/QcomIris", "tests/mmu_host.c"))
    mmu = [*objects[:2], *(MMU / f"ArmSmmu4K{s}.c" for s in ("", "Context", "Program", "Live"))]
    native = ROOT/"board/gaokun3/native"
    for name, inputs in (("mmu", [*mmu, fixture]),
                         ("video_streams", [*mmu, native/"IrisStreams.c", ROOT/"tests/video_streams_host.c"]),
                         ("queues", [objects[2], ROOT/"tests/video_queues_host.c"]),
                         ("vpu", [iris.gen1(work, test=True), work/"vpu_host.c"])):
        sp.run(["xcrun", "clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-I", MMU, "-I", work, "-I", native, *inputs, "-o", work/name], check=True)
        sp.run([work/name], check=True)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        hosts(Path(tmp))
        iris_encode.check(Path(tmp)/"encoder")
        iris_arp.check(Path(tmp)/"ownership")
        iris_vt_suite.run(Path(tmp)/"video-host")
        iris_vt_suite.run(Path(tmp)/"video-host-avc",avc=True)
