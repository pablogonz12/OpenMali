#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Regression tests for the Git applicability check, with no network."""
import contextlib
import io
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import verify_patch


class ApplicabilityTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name).resolve()
        self.patch_path = self.root / "fixture.patch"
        chunks = []
        for path in sorted(verify_patch.ALLOWED_FILES):
            chunks.append(
                f"diff --git a/{path} b/{path}\n"
                f"--- a/{path}\n+++ b/{path}\n"
                "@@ -1 +1 @@\n-before\n+after\n"
            )
        self.patch_path.write_text("".join(chunks))

    def make_sources(self, root, text):
        for path in verify_patch.ALLOWED_FILES:
            target = root / path
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(text)

    def check(self, root):
        with patch.object(verify_patch, "PATCH", self.patch_path):
            with contextlib.redirect_stdout(io.StringIO()) as stdout:
                verify_patch.verify_git_apply(root)
            self.assertIn("PINNED_SOURCE_APPLY_OK", stdout.getvalue())

    def test_standalone_snapshot(self):
        source = self.root / "snapshot"
        self.make_sources(source, "before\n")
        self.check(source)
        self.make_sources(source, "incompatible\n")
        with self.assertRaisesRegex(SystemExit, "Patch does not apply"):
            self.check(source)

    def test_standalone_repository(self):
        source = self.root / "checkout"
        source.mkdir()
        subprocess.run(["git", "init", "-q", str(source)], check=True)
        self.make_sources(source, "before\n")
        self.check(source)

    def test_enclosing_repository(self):
        outer = self.root / "outer"
        outer.mkdir()
        subprocess.run(["git", "init", "-q", str(outer)], check=True)
        nested = outer / "snapshot"
        self.make_sources(nested, "incompatible\n")
        with self.assertRaisesRegex(SystemExit, "Refusing enclosing Git repository"):
            self.check(nested)

    def test_inherited_git_overrides(self):
        source = self.root / "snapshot"
        self.make_sources(source, "before\n")
        with patch.dict("os.environ", {"GIT_DIR": "/nonexistent/git-dir",
                                       "GIT_WORK_TREE": "/nonexistent/work-tree"}):
            self.check(source)


if __name__ == "__main__":
    unittest.main()
