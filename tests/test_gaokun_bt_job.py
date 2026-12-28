# SPDX-License-Identifier: BSD-2-Clause-Patent
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from check_gaokun_bt_job import check_job


class BluetoothJob(unittest.TestCase):
    path = "/usr/sbin/bluetoothd"
    backing = "/private/var/ngpu/sbin/bluetoothd"

    def test_system_path(self):
        check_job({"Program": self.path})
        check_job({"ProgramArguments": [self.path]})
        check_job({"Program": self.path, "ProgramArguments": [self.path, "-v"]})

    def test_backing_path(self):
        for job in ({"ProgramArguments": [self.backing]},
                    {"Program": self.backing, "ProgramArguments": [self.path]},
                    {"Program": self.path, "ProgramArguments": [self.backing]}):
            with self.subTest(job=job), self.assertRaises(ValueError):
                check_job(job)

    def test_invalid_job(self):
        for job in ([], {}, {"ProgramArguments": []}, {"ProgramArguments": self.path},
                    {"ProgramArguments": [self.path, False]}, {"Program": "bluetoothd"}):
            with self.subTest(job=job), self.assertRaises(ValueError):
                check_job(job)


if __name__ == "__main__":
    unittest.main()
