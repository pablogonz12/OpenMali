#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Public, invented byte fixtures. Nothing is loaded as an ELF or sent to a device."""
from pathlib import Path
import subprocess
import tempfile
import unittest

HELPER = Path(__file__).with_name("pair-id.sh").resolve()
GOLDEN = "60ac53f14e2d5670137e9ee82c77643b"
FILES = {
    "android/meta.json": b"{}\n", "android/libvulkan_panfrost.so": b"android\n",
    "android/libdrm_full.so": b"helper\n", "linux/meta.json": b"{}\n",
    "linux/libvulkan_panfrost.so": b"linux\n",
}


def run(name, root, *args):
    return subprocess.run(
        ["bash", "-c", '. "$1"; shift; "$@"', "test", str(HELPER), name, str(root), *args],
        capture_output=True, text=True, check=False,
    )


class PairIdentity(unittest.TestCase):
    def test_contract(self):
        with tempfile.TemporaryDirectory() as work:
            for n, items in enumerate((list(FILES.items()), list(reversed(FILES.items())))):
                root = Path(work) / str(n)
                for path, data in items:
                    p = root / path
                    p.parent.mkdir(parents=True, exist_ok=True)
                    p.write_bytes(data)
                result = run("openmali_pair_id", root)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout.strip(), GOLDEN)
                tag = "PanVK-MaliOpen-" + GOLDEN
                self.assertEqual(run("openmali_pair_tag_matches", root, tag).returncode, 0)
                for path, data in items:
                    with self.subTest(path=path, order=n):
                        p = root / path
                        p.write_bytes(data + b"revision 2\n")
                        new = run("openmali_pair_id", root)
                        self.assertEqual(new.returncode, 0, new.stderr)
                        self.assertNotEqual(new.stdout.strip(), GOLDEN)
                        self.assertNotEqual(run("openmali_pair_tag_matches", root, tag).returncode, 0)
                        p.write_bytes(data)
                (root / "linux/meta.json").unlink()
                self.assertNotEqual(run("openmali_pair_id", root).returncode, 0)


if __name__ == "__main__":
    unittest.main()
