# SPDX-License-Identifier: BSD-2-Clause-Patent
import struct
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from gaokun_bt_adt import firmware, insert


def prop(key, value, flag=0):
    return struct.pack("<32sI", key, flag | len(value)) + value + bytes(-len(value) % 4)


def header(name, children):
    return struct.pack("<II", 1, children) + prop(b"name", name + b"\0")


class BluetoothTree(unittest.TestCase):
    values = {"gk-bt-patch": b"abc", "gk-bt-config": b"12345"}

    def test_only_chosen_changes(self):
        root = header(b"device-tree", 2)
        attrs = prop(b"name", b"chosen\0") + prop(b"seed", b"abc", 1 << 31)
        tail = header(b"memory-map", 0) + header(b"cpu", 0)
        tree = root + struct.pack("<II", 2, 1) + attrs + tail
        result = insert(tree, self.values)
        extra = prop(b"gk-bt-patch", b"abc") + prop(b"gk-bt-config", b"12345")
        self.assertEqual(result, root + struct.pack("<II", 4, 1) + attrs + extra + tail)
        with self.assertRaises(ValueError):
            insert(result, self.values)

    def test_missing_duplicate_and_truncated_nodes(self):
        chosen = header(b"chosen", 0)
        for tree in (b"", header(b"device-tree", 0), header(b"device-tree", 2) + chosen * 2,
                     header(b"device-tree", 1) + chosen[:-1]):
            with self.assertRaises(ValueError):
                insert(tree, self.values)

    def test_reject_wrong_patch(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "wcnhpbtfw21.tlv").write_bytes(bytes(152784))
            with self.assertRaisesRegex(ValueError, "wcnhpbtfw21"):
                firmware(root)


if __name__ == "__main__":
    unittest.main()
