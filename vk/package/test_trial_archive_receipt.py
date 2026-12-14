#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Inert ZIP/header fixtures; no driver execution, app, or device."""
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile

CLI = Path(__file__).with_name("trial-archive-receipt.py")
COMMIT = "1234567890abcdef1234567890abcdef12345678"
LIB = "libvulkan_panfrost.so"


def sha(data):
    return hashlib.sha256(data).hexdigest()


class TrialArchive(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.archive = Path(tmp.name) / "trial.zip"
        self.driver = bytearray(64)
        self.driver[:7] = b"\x7fELF\x02\x01\x01"
        struct.pack_into("<HH", self.driver, 16, 3, 183)
        # No program headers or code: only the receipt's format and build markers.
        self.driver = bytes(self.driver) + COMMIT[:10].encode() + b"\x00"
        self.meta = {
            "schemaVersion": 1,
            "kind": "linux-vulkan-icd",
            "libc": "glibc",
            "minGlibc": "2.38",
            "libraryName": LIB,
            "arch": "aarch64",
            "variant": "a64-glibc-wsi",
            "testOnly": False,
            "hwGenerations": ["v11 (G615/G715)", "v13 (G925)"],
        }

    def build(self, extras=None, bad_manifest=False):
        files = {name: b"inert fixture\n" for name in
                 ("LICENSE", "NOTICE-MESA.txt", "README.txt", "NEEDED.txt")}
        files.update({
            "meta.json": json.dumps(self.meta).encode(),
            "icd.json": json.dumps({"ICD": {"library_path": "./" + LIB}}).encode(),
            "VERSION": f"0.1.0 20260101 a64-glibc-wsi mesa-26.3 {COMMIT[:7]}\n".encode(),
            LIB: self.driver,
        })
        files.update(extras or {})
        files["SHA256SUMS"] = "".join(
            f"{sha(data)}  {name}\n" for name, data in files.items()
        ).encode()
        if bad_manifest:
            files["LICENSE"] = b"changed after checksums\n"
        with zipfile.ZipFile(self.archive, "w", zipfile.ZIP_DEFLATED) as z:
            for name, data in files.items():
                z.writestr(name, data)
        return sha(self.archive.read_bytes())

    def receipt(self, target="cmf", *, archive_sha=None, driver_sha=None, source=COMMIT):
        return subprocess.run(
            [sys.executable, "-B", str(CLI), str(self.archive),
             "--expected-archive-sha256", archive_sha or sha(self.archive.read_bytes()),
             "--expected-driver-sha256", driver_sha or sha(self.driver),
             "--expected-source", source, "--target", target],
            capture_output=True, text=True, timeout=5, check=False)

    def test_linux_metadata_and_receipt(self):
        archive_sha = self.build()
        for target, gpu in (("cmf", "G615"), ("x8", "G925")):
            with self.subTest(target=target):
                result = self.receipt(target)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(json.loads(result.stdout), {
                    "schema": "openmali.host_trial_archive.v1",
                    "target": target, "gpu": gpu, "commit": COMMIT,
                    "archive_sha256": archive_sha, "driver_sha256": sha(self.driver),
                    "min_glibc_declared": "2.38", "declared_target": True,
                    "evidence": "archive-only", "runtime_loaded": "not_measured",
                })

    def test_x4_omission_is_not_a_pass(self):
        self.build()
        result = self.receipt("x4")
        self.assertEqual(result.returncode, 3, result.stderr)
        self.assertIs(json.loads(result.stdout)["declared_target"], False)

    def test_incompatible_or_ambiguous_metadata(self):
        for key, value in (("kind", "adrenotools-driver"), ("arch", "x86_64"),
                           ("variant", "a64-glibc-wl"), ("testOnly", True),
                           ("hwGenerations", ["not v10 (G610)"])):
            with self.subTest(key=key):
                original = self.meta[key]
                try:
                    self.meta[key] = value
                    self.build()
                    result = self.receipt("x4")
                    self.assertEqual(result.returncode, 2, result.stderr)
                    self.assertEqual(result.stdout, "")
                finally:
                    self.meta[key] = original

    def test_mutation_and_wrong_driver_pin(self):
        archive_sha = self.build()
        result = self.receipt(driver_sha="a" * 64)
        self.assertEqual(result.returncode, 2)
        self.assertIn("driver hash mismatch", result.stderr)
        with self.archive.open("ab") as f:
            f.write(b"x")
        result = self.receipt(archive_sha=archive_sha)
        self.assertEqual(result.returncode, 2)
        self.assertIn("archive size or hash mismatch", result.stderr)

    def test_wrong_source_pin(self):
        self.build()
        result = self.receipt(source="a" * 40)
        self.assertEqual(result.returncode, 2)
        self.assertIn("missing build revision marker", result.stderr)

    def test_invalid_internal_checksum(self):
        self.build(bad_manifest=True)
        result = self.receipt()
        self.assertEqual(result.returncode, 2)
        self.assertIn("checksum set mismatch", result.stderr)

    def test_android_member_rejected_even_when_hash_pinned(self):
        self.build(extras={"android/meta.json": b"{}"})
        result = self.receipt()
        self.assertEqual(result.returncode, 2)
        self.assertIn("flat Linux-only members", result.stderr)


if __name__ == "__main__":
    unittest.main()
