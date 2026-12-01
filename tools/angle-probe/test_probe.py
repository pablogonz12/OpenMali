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
            ("gles", ["-DFAKE_GLES"]),
            ("gles-missing", ["-DFAKE_GLES", "-DOMIT_READ_PIXELS"]),
            ("egl", []),
            ("egl-missing", ["-DOMIT_INITIALIZE"]),
        ):
            dependencies = (["-Lout", "-l:gles.so", "-Wl,-rpath,$ORIGIN"]
                            if name.startswith("egl") else [])
            subprocess.run(
                compiler + ["-std=c11", "-Wall", "-Wextra", "-Werror", "-fPIC",
                            "-shared", *defines, "fake.c", "-o", cls.out / f"{name}.so",
                            *dependencies],
                check=True,
            )

    def probe(self, *args, scenario="", egl="egl", gles="gles", es="2", status=0):
        proc = subprocess.run(
            [self.out / "angle-probe", "--egl", self.out / f"{egl}.so",
             "--gles", self.out / f"{gles}.so", *args],
            env={**os.environ, "PROBE_TEST": scenario, "PROBE_ES": es}, capture_output=True,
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

    def test_dual_render_and_restore(self):
        output = self.probe("--dual-backend", scenario="dual")
        renders = [line for line in output if line.startswith(
            ("fake_bind=", "fake_readback=", "renderer_reported_backend=", "pixel_rgba="))]
        expected = []
        for i, rgba in enumerate(("255,0,255,255", "0,255,255,255", "255,0,0,255",
                                  "0,255,0,255", "0,0,255,255", "255,255,0,255")):
            slot = i % 2
            backend = ("opengl", "vulkan")[slot]
            expected.extend((f"fake_bind={slot}", f"fake_readback={slot}",
                             f"pixel_rgba={rgba}", f"renderer_reported_backend={backend}"))
        self.assertEqual(renders, expected)
        self.assertEqual(self.cleanup(output), self.dual_cleanup(1))
        self.assertIn("result=dual_backend_ok", output)

    def dual_cleanup(self, current):
        return [
            f"fake_cleanup=unbind:{current}",
            "fake_cleanup=context:1", "fake_cleanup=surface:1", "fake_cleanup=terminate:1",
            "fake_cleanup=context:0", "fake_cleanup=surface:0", "fake_cleanup=terminate:0",
        ]

    def test_dual_setup_failure_cleanup(self):
        a_cleanup = [
            "fake_cleanup=context:0", "fake_cleanup=surface:0", "fake_cleanup=terminate:0",
        ]
        for scenario, backend, index, stage, error, cleanup in (
            ("dual_opengl_unsupported", "opengl", 0, "eglInitialize", "0x3009", []),
            ("dual_init_fail", "vulkan", 1, "eglInitialize", "0x3001",
             ["fake_cleanup=unbind:0", *a_cleanup]),
            ("dual_context_fail", "vulkan", 1, "eglCreateContext", "0x3004",
             ["fake_cleanup=unbind:0", "fake_cleanup=surface:1", "fake_cleanup=terminate:1",
              *a_cleanup]),
            ("dual_alias", "vulkan", 1, "display_alias", None,
             ["fake_cleanup=unbind:0", *a_cleanup]),
        ):
            with self.subTest(scenario=scenario):
                output = self.probe("--dual-backend", scenario=scenario, status=1)
                self.assertIn(f"failed={stage}", output)
                self.assertIn(f"failed_backend={backend}", output)
                self.assertIn(f"failed_iteration={index}", output)
                if error:
                    self.assertIn(f"egl_error.{stage}={error}", output)
                self.assertEqual(self.cleanup(output), cleanup)
                self.assertNotIn("fake_bind=1", output)

    def test_dual_render_failure_cleanup(self):
        for scenario, stage, backend, index in (
            ("dual_restore_fail", "eglMakeCurrent", "opengl", 2),
            ("dual_bad_pixel", "clear_readback", "vulkan", 3),
            ("dual_software", "software_renderer", "vulkan", 1),
            ("dual_mismatch", "backend_mismatch", "vulkan", 1),
            ("dual_unknown", "backend_unverified", "opengl", 2),
        ):
            with self.subTest(scenario=scenario):
                output = self.probe("--dual-backend", scenario=scenario, status=1)
                self.assertIn(f"failed={stage}", output)
                self.assertIn(f"failed_backend={backend}", output)
                self.assertIn(f"failed_iteration={index}", output)
                self.assertEqual(self.cleanup(output),
                                 self.dual_cleanup(0 if scenario == "dual_unknown" else 1))
                self.assertEqual(output.count(f"iteration={index}"), 1)
                self.assertNotIn(f"iteration={index + 1}", output)
                if scenario == "dual_restore_fail":
                    self.assertIn("egl_error.eglMakeCurrent=0x3009", output)

    def test_dual_cleanup_failure_preserves_first_failure(self):
        for scenario, stage, index in (
            ("dual_cleanup_fail", "eglTerminate", 5),
            ("dual_bad_pixel_and_cleanup", "clear_readback", 3),
        ):
            with self.subTest(scenario=scenario):
                output = self.probe("--dual-backend", scenario=scenario, status=1)
                self.assertEqual(self.cleanup(output), self.dual_cleanup(1))
                self.assertEqual([line for line in output if line.startswith("failed=")],
                                 [f"failed={stage}"])
                self.assertIn("failed_backend=vulkan", output)
                self.assertIn(f"failed_iteration={index}", output)
                self.assertIn("cleanup_failed=eglTerminate", output)
                self.assertIn("egl_error.eglTerminate=0x3008", output)

    def test_es_config_and_context_attributes(self):
        for mode, scenario, result in (
            ("--context", "vulkan", "context_ok"),
            ("--dual-backend", "dual", "dual_backend_ok"),
        ):
            for es in ("2", "3", "3.1"):
                with self.subTest(mode=mode, es=es):
                    output = self.probe(mode, "--es", es, es=es, scenario=scenario)
                    self.assertIn(f"requested_es={es}", output)
                    self.assertIn(f"result={result}", output)

    def test_invalid_mode_and_es_combinations(self):
        for args in (
            ("--init-only", "--dual-backend"),
            ("--dual-backend", "--context"),
            ("--dual-backend", "--backend", "vulkan"),
            ("--init-only", "--es", "2"),
            ("--context", "--es", "3.2"),
        ):
            with self.subTest(args=args):
                self.assertEqual(self.probe(*args, status=64), [])


if __name__ == "__main__":
    unittest.main(verbosity=2)
