# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Replay IPCR reset and dispatcher IRQ transitions against host fixtures."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


class RadioStandby(unittest.TestCase):
    def replay(self, start, end, name, marker):
        source = Path(__file__).resolve().parents[1] / "board/gaokun3/native/GaokunAthState.c"
        code = source.read_text()
        helper = code[code.index(start):code.index(end, code.index(start))]
        fixture = Path(__file__).with_name(name).read_text()
        self.assertEqual(fixture.count(marker), 1)
        with tempfile.TemporaryDirectory() as td:
            app = Path(td) / "test"
            subprocess.run([os.getenv("CC", "cc"), "-std=c11", "-Wall", "-Werror",
                            "-x", "c", "-", "-o", app], input=fixture.replace(
                                marker, helper), text=True, check=True)
            subprocess.run([app], check=True)

    def test_transaction(self):
        self.replay("static noinline int gaokun_reset_channel",
                    "static const struct mhi_driver *gaokun_client",
                    "gaokun_ipcr_host.c", "/* RESET_HELPER */")

    def test_wlfw(self):
        test = Path(__file__).with_name("gaokun_wlfw_host.c")
        native = test.resolve().parents[1] / "board/gaokun3/native"
        with tempfile.TemporaryDirectory() as td:
            app = Path(td) / "test"
            subprocess.run([os.getenv("CC", "cc"), "-std=c11", "-Wall", "-Werror",
                            "-I", native, test, "-o", app], check=True)
            subprocess.run([app], check=True)

    def test_mhi_reload(self):
        self.replay("extern unsigned char nw_wifi_gaokun_preloaded;",
                    "#endif", "gaokun_reload_host.c", "/* RELOAD_HELPER */")

    def test_radio_irq(self):
        self.replay("#ifndef GAOKUN_WLFW_RELOAD",
                    "// The pinned QMI dispatcher",
                    "gaokun_radio_irq_host.c", "/* IRQ_HELPER */")


if __name__ == "__main__":
    unittest.main()
