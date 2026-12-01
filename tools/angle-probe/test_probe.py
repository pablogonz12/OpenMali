# SPDX-License-Identifier: MIT
import os
from pathlib import Path
import shlex
import subprocess
import unittest


class ProbeTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.out = Path("out").resolve()
        compiler = shlex.split(os.environ.get("CC", "cc"))
        for name, defines in (
            ("egl", []),
            ("egl-missing", ["-DOMIT_INITIALIZE"]),
            ("gles", ["-DFAKE_GLES"]),
            ("gles-missing", ["-DFAKE_GLES", "-DOMIT_READ_PIXELS"]),
        ):
            subprocess.run(
                compiler + ["-std=c11", "-Wall", "-Wextra", "-Werror", "-fPIC",
                            "-shared", *defines, "fake.c", "-o", cls.out / f"{name}.so"],
                check=True,
            )

    def probe(self, *args, scenario="", egl="egl", gles="gles", status=0):
        proc = subprocess.run(
            [self.out / "angle-probe", "--egl", self.out / f"{egl}.so",
             "--gles", self.out / f"{gles}.so", *args],
            env={**os.environ, "PROBE_TEST": scenario}, capture_output=True,
            text=True, timeout=5,
        )
        self.assertEqual(proc.returncode, status, proc.stdout + proc.stderr)
        return proc.stdout.splitlines()

    def cleanup(self, output):
        return [line for line in output if line.startswith("fake_cleanup=")]

    def test_missing_export(self):
        output = self.probe(egl="egl-missing", status=1)
        self.assertIn("missing_export=eglInitialize", output)
        self.assertEqual(self.cleanup(output), [])

    def test_missing_platform_entrypoint(self):
        output = self.probe(scenario="missing_platform", status=1)
        self.assertIn("missing_entrypoint=eglGetPlatformDisplayEXT", output)
        self.assertEqual(self.cleanup(output), [])

    def test_initialize_failure_and_bounded_debug(self):
        output = self.probe(scenario="init_fail", status=1)
        self.assertIn("egl_error.eglInitialize=0x3001", output)
        self.assertIn("failed=eglInitialize", output)
        self.assertEqual(output.count("debug_command=eglInitialize"), 32)
        self.assertIn("debug_message=fake failure%0Asecond%3Dline%25", output)
        self.assertEqual(self.cleanup(output), [])

    def test_cleanup_on_make_current_failure(self):
        output = self.probe("--context", scenario="make_current_fail", status=1)
        self.assertIn("egl_error.eglMakeCurrent=0x3009", output)
        self.assertEqual(self.cleanup(output), [
            "fake_cleanup=context", "fake_cleanup=surface", "fake_cleanup=terminate",
        ])

    def test_cleanup_on_missing_gl_export(self):
        output = self.probe("--context", gles="gles-missing", status=1)
        self.assertIn("missing_export=glReadPixels", output)
        self.assertEqual(self.cleanup(output), [
            "fake_cleanup=unbind", "fake_cleanup=context", "fake_cleanup=surface",
            "fake_cleanup=terminate",
        ])

    def test_platform_attributes(self):
        # Independent wire values from /usr/include/EGL/eglext_angle.h.
        for args, backend in (([], "0x3450"), (["--backend", "opengl"], "0x320D")):
            with self.subTest(backend=backend):
                output = self.probe(*args)
                for line in (
                    "fake_platform=0x3202", "fake_type_key=0x3203",
                    f"fake_type={backend}", "fake_device_key=0x3209",
                    "fake_device=0x320A", "fake_terminator=0x3038",
                    "renderer_reported_backend=unverified", "result=initialized",
                ):
                    self.assertIn(line, output)
                self.assertEqual(self.cleanup(output), ["fake_cleanup=terminate"])

    def test_rendered_pixel_and_backend(self):
        for backend in ("vulkan", "opengl"):
            with self.subTest(backend=backend):
                output = self.probe("--context", "--backend", backend, scenario=backend)
                self.assertIn("pixel_rgba=255,0,255,255", output)
                self.assertIn(f"renderer_reported_backend={backend}", output)
                self.assertIn("result=context_ok", output)

    def test_reject_software_and_backend_mismatch(self):
        output = self.probe("--context", scenario="software", status=1)
        self.assertIn("failed=software_renderer", output)
        output = self.probe("--context", scenario="opengl", status=1)
        self.assertIn("renderer_reported_backend=opengl", output)
        self.assertIn("failed=backend_mismatch", output)

    def test_unknown_renderer_backend(self):
        output = self.probe("--context", scenario="unknown", status=2)
        self.assertIn("renderer_reported_backend=unverified", output)
        self.assertIn("result=backend_unverified", output)


if __name__ == "__main__":
    unittest.main(verbosity=2)
