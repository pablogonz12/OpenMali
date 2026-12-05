#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Metadata-only validation. No ZIP, ELF, loader, or device is used."""
import json
from pathlib import Path
import subprocess
import unittest

PACKAGE = Path(__file__).resolve().parent
FILTER = 'include "linux-package-schema"; openmali_linux_package($scope; $machine)'


def accepts(text, scope, machine):
    result = subprocess.run(
        ["jq", "-es", "-L", str(PACKAGE), "--arg", "scope", scope,
         "--arg", "machine", machine, FILTER],
        input=text, text=True, capture_output=True, check=False,
    )
    if result.returncode not in (0, 4):
        raise AssertionError(f"jq invocation failed: {result.stderr}")
    return result.returncode == 0


class LinuxPackageSchema(unittest.TestCase):
    def test_allowed_tuples(self):
        for variant in ["native", "a64-glibc", "a64-glibc-wl", "a64-glibc-wsi"]:
            arch = "x86_64" if variant == "native" else "aarch64"
            obj = dict(kind="linux-vulkan-icd", libc="glibc",
                       libraryName="libvulkan_panfrost.so", variant=variant,
                       arch=arch, testOnly=(variant == "native"))
            with self.subTest(variant=variant):
                self.assertTrue(accepts(json.dumps(obj), "flat", arch))
                self.assertEqual(accepts(json.dumps(obj), "pair", arch), variant == "a64-glibc-wsi")

    def test_invalid_metadata(self):
        base = dict(kind="linux-vulkan-icd", libc="glibc", libraryName="libvulkan_panfrost.so",
                    variant="a64-glibc-wsi", arch="aarch64", testOnly=False)
        cases = [
            {"testOnly": "false"}, {"testOnly": True}, {"testOnly": None},
            {"arch": "x86_64"}, {"variant": "unknown"}, {"variant": "native"},
            {"libc": "bionic"}, {"kind": "android"}, {"libraryName": "unknown.so"},
        ]
        for change in cases:
            with self.subTest(change=change):
                text = json.dumps(base | change)
                for scope in ("flat", "pair"):
                    self.assertFalse(accepts(text, scope, "aarch64"))
        text = json.dumps(base)
        self.assertFalse(accepts(text, "pair", "x86_64"))
        self.assertFalse(accepts(text, "unspecified", "aarch64"))
        self.assertFalse(accepts(text + "\n" + text, "pair", "aarch64"))
        del base["testOnly"]
        self.assertFalse(accepts(json.dumps(base), "pair", "aarch64"))


if __name__ == "__main__":
    unittest.main()
