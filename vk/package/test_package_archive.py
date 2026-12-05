#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Use plain metadata fixtures and a trusted, generated positive ZIP."""
import stat
from pathlib import Path
import tempfile
import unittest
from zipfile import ZipFile, ZipInfo

from package_archive import archive_scope, inventory_scope

# Independent contract: these filenames must match build-zip.sh's public layout.
FLAT = [
    "LICENSE", "NEEDED.txt", "NOTICE-MESA.txt", "README.txt", "VERSION",
    "icd.json", "libvulkan_panfrost.so", "meta.json", "SHA256SUMS",
]
PAIR = [
    "manifest.json", "SHA256SUMS", "android/meta.json",
    "android/libvulkan_panfrost.so", "linux/LICENSE", "linux/NOTICE-MESA.txt",
    "linux/VERSION", "linux/icd.json", "linux/libvulkan_panfrost.so", "linux/meta.json",
]


def entries(names):
    for name in names:
        item = ZipInfo(name)
        item.create_system = 3
        mode = stat.S_IFDIR if item.is_dir() else stat.S_IFREG
        item.external_attr = (mode | 0o644) << 16
        yield item


class ReleaseZIPInventory(unittest.TestCase):
    def test_allowed_layouts(self):
        for names, scope in [
            (FLAT, "flat"),
            (PAIR, "pair"),
            (list(reversed(PAIR)) + ["android/", "linux/"], "pair"),
            (PAIR + ["android/libdrm_full.so"], "pair"),
        ]:
            with self.subTest(scope=scope, names=names):
                self.assertEqual(inventory_scope(entries(names)), scope)

    def test_incomplete_or_ambiguous_lists(self):
        for names in [
            FLAT[:-1],
            FLAT + ["extra-notes.txt"],
            FLAT + [FLAT[0]],
            PAIR[:-1],
            PAIR + ["extra-notes.txt"],
            PAIR + [PAIR[0]],
            PAIR + ["android/", "android/"],
        ]:
            with self.subTest(names=names):
                with self.assertRaises(ValueError):
                    inventory_scope(entries(names))

    def test_reads_a_generated_positive_zip(self):
        with tempfile.TemporaryDirectory() as work:
            target = Path(work) / "fixture.zip"
            with ZipFile(target, "w") as archive:
                for item in entries(FLAT):
                    archive.writestr(item, b"example fixture\n")
            self.assertEqual(archive_scope(target), "flat")


if __name__ == "__main__":
    unittest.main()
