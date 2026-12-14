#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host fixtures for cross-build control flow and sysroot selection, no toolchain.

CROSS_SOURCE_REF optionally reads the production scripts from a git revision for
before/after checks. The current archive helper supplies the fixture's stale
files even when the revision predates that helper. No Mesa code is compiled.
"""

import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import textwrap
import unittest


ROOT = Path(__file__).resolve().parents[2]
SOURCE_REF = os.environ.get("CROSS_SOURCE_REF")
ORACLE = "src/panfrost/vulkan/libvulkan_panfrost.so"
DRM_OBJECTS = [
    "subprojects/libdrm-2.4.133/libdrm.so.p/xf86drm.c.o",
    "subprojects/libdrm-2.4.133/libdrm.so.p/xf86drmHash.c.o",
]


def source(relative):
    if SOURCE_REF:
        return subprocess.check_output(
            ["git", "-C", str(ROOT), "show", f"{SOURCE_REF}:{relative}"],
            text=True, timeout=10,
        )
    return (ROOT / relative).read_text()


def write(path, content, executable=False):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content)
    if executable:
        path.chmod(0o755)


def fixture_env():
    env = os.environ.copy()
    for key in list(env):
        if key.startswith(("PKG_CONFIG_", "GIT_")) or key in (
            "BRIDGE_SYSROOT", "MALI_DROIDTEST", "MALI_EXTRA_LD", "MESA_BUILD",
            "MALI_TARGET",
        ):
            env.pop(key)
    return env


STUB_TOOL = r'''
import json
import os
from pathlib import Path
import sys

config = json.loads(Path(os.environ["CROSS_TEST_CONFIG"]).read_text())
tool = Path(sys.argv[0]).name
args = sys.argv[1:]
if tool == "build.sh":
    stage = "icd"
elif tool == "meson":
    stage = "setup"
else:
    index = args.index("-C")
    build = Path(args[index + 1])
    targets = args[:index] + args[index + 2:]
    if build.name == "build-vk":
        stage = "host"
    elif "-t" in targets:
        stage = "query"
    elif targets == ["build.ninja"]:
        stage = "regenerate"
    else:
        stage = "prerequisites"
event = {"tool": tool, "stage": stage, "args": args}
for key in ("BRIDGE_SYSROOT", "MALI_TARGET", "MALI_EXTRA_LD", "MESA_BUILD"):
    event[key] = os.environ.get(key)
with open(os.environ["CROSS_TEST_LOG"], "a") as log:
    log.write(json.dumps(event) + "\n")
if stage == "query":
    # Include unrelated outputs and duplicate entries to exercise graph filtering.
    for target in config["drm_objects"] + config["drm_objects"][:1]:
        print(target + ": c_COMPILER")
    print("src/panfrost/vulkan/panvk_instance.c.o: c_COMPILER")
    print("subprojects/libdrm-2.4.133/tests/not_a_library.c.o: c_COMPILER")
if config.get("fail") == stage:
    print("injected " + stage + " failure", file=sys.stderr)
    sys.exit(23)
if stage == "setup":
    build = Path(args[1])
    build.mkdir(parents=True, exist_ok=True)
    (build / "build.ninja").write_text("# configured fixture\n")
elif stage == "prerequisites":
    if build.name == "build-vk-a64-bionic" and any(t.endswith("libvulkan_panfrost.so") for t in targets):
        # A failed oracle link is precisely the old blanket exception. The files
        # already on disk cannot prove that the current prerequisite build worked.
        print("injected PanVK oracle link failure", file=sys.stderr)
        sys.exit(23)
    for target in targets:
        if target.endswith((".a", ".o")) and target not in config.get("omit", []):
            output = build / target
            output.parent.mkdir(parents=True, exist_ok=True)
            output.write_text("fresh fixture output\n")
'''


class BuildCross(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="openmali-cross-")
        self.addCleanup(self.temp.cleanup)
        self.repo = Path(self.temp.name) / "repo"
        self.cross = self.repo / "vk/cross"
        self.tp = self.repo / "third_party"
        for name in ("build-cross.sh", "a64-glibc.ini.in", "a64-bionic.ini.in", "ndk-c"):
            write(self.cross / name, source("vk/cross/" + name), executable=True)
        # Keep the fixture's full archive set independent of an older script's
        # incomplete existence check when CROSS_SOURCE_REF is set.
        write(self.repo / "vk/mesa-libs.sh", (ROOT / "vk/mesa-libs.sh").read_text())
        result = subprocess.run(
            ["bash", "-c", '. "$1"; printf "%s\\n" $WHOLE $LIBS',
             "cross-fixture", str(self.repo / "vk/mesa-libs.sh")],
            text=True, capture_output=True, timeout=10, check=True,
        )
        self.archives = result.stdout.splitlines()
        for target in ("native", "glibc", "glibc-wl", "glibc-wsi", "bionic"):
            build = self.tp / ("build-vk" if target == "native" else "build-vk-a64-" + target)
            write(build / "build.ninja", "# existing configured fixture\n")
        self.bionic = self.tp / "build-vk-a64-bionic"
        for archive in self.archives:
            write(self.bionic / archive, "stale fixture output\n")
        self.stale_objects = [
            "subprojects/libdrm-2.4.133/libdrm.so.p/removed_from_graph.c.o",
            "subprojects/libdrm-2.4.132/libdrm.so.p/obsolete_version.c.o",
        ]
        for obj in self.stale_objects:
            write(self.bionic / obj, "stale fixture output\n")
        stub = f"#!{sys.executable}\n" + textwrap.dedent(STUB_TOOL)
        for path in (self.repo / "vk/build.sh", self.tp / "venv/bin/ninja", self.tp / "venv/bin/meson"):
            write(path, stub, executable=True)
        # Only the existing-build relocation hook is stubbed here, not a Meson
        # configuration or compiler. It must not import a real local Mesa venv.
        write(self.tp / "venv/bin/python", "#!/bin/sh\nexit 0\n", executable=True)
        self.log = self.repo / "calls.jsonl"
        self.config_path = self.repo / "scenario.json"
        self.config = {"drm_objects": DRM_OBJECTS}
        self.env = fixture_env()
        self.env.update({
            "MALI_DROIDTEST": str(self.repo / "configured-droidtest"),
            "CROSS_TEST_CONFIG": str(self.config_path),
            "CROSS_TEST_LOG": str(self.log),
        })
        subprocess.run(["git", "init", "-q", str(self.repo)], env=self.env,
                       capture_output=True, timeout=10, check=True)

    def run_cross(self, *args):
        write(self.log, "")
        write(self.config_path, json.dumps(self.config))
        return subprocess.run(
            ["bash", str(self.cross / "build-cross.sh"), *(args or ("bionic",))],
            env=self.env, cwd=self.repo, text=True, capture_output=True, timeout=15,
        )

    def events(self):
        return [json.loads(line) for line in self.log.read_text().splitlines()]

    def assert_stopped(self, result, code=23):
        self.assertEqual(result.returncode, code, result.stdout + result.stderr)
        self.assertNotIn("icd", [event["stage"] for event in self.events()])

    def test_failed_steps_reject_stale_archives(self):
        for stage in ("host", "regenerate", "query", "prerequisites"):
            with self.subTest(stage=stage):
                self.config["fail"] = stage
                self.assert_stopped(self.run_cross())
                self.assertTrue(all((self.bionic / a).is_file() for a in self.archives))

    def test_setup_failure_stops(self):
        (self.bionic / "build.ninja").unlink()
        self.config["fail"] = "setup"
        self.assert_stopped(self.run_cross())

    def test_no_libdrm_targets_stops(self):
        self.config["drm_objects"] = []
        result = self.run_cross()
        self.assert_stopped(result, code=1)
        self.assertIn("no libdrm object targets", result.stderr)

    def test_missing_output_stops_even_after_ninja_success(self):
        for missing in ("src/compiler/nir/libnir.a", DRM_OBJECTS[0]):
            with self.subTest(missing=missing):
                (self.bionic / missing).unlink(missing_ok=True)
                self.config["omit"] = [missing]
                result = self.run_cross()
                self.assert_stopped(result, code=1)
                self.assertIn("missing", result.stderr)

    def test_success_builds_complete_archive_set_and_current_libdrm_objects(self):
        result = self.run_cross()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        events = self.events()
        self.assertEqual([e["stage"] for e in events],
                         ["host", "regenerate", "query", "prerequisites", "icd"])
        targets = events[-2]["args"][2:]
        self.assertEqual(targets, self.archives + sorted(DRM_OBJECTS))
        self.assertNotIn(ORACLE, targets)
        for archive in self.archives:
            self.assertEqual((self.bionic / archive).read_text(), "fresh fixture output\n")
        extra = shlex.split(events[-1]["MALI_EXTRA_LD"])
        self.assertEqual(extra, ["-static-libstdc++", "-llog", "-lsync"] + sorted(DRM_OBJECTS))
        for stale in self.stale_objects:
            self.assertNotIn(stale, extra)
        self.assertEqual(events[-1]["MALI_TARGET"], "a64-bionic")

    def test_fresh_setup_preserves_bionic_recipe(self):
        (self.bionic / "build.ninja").unlink()
        result = self.run_cross()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        setup = next(e for e in self.events() if e["stage"] == "setup")
        for option in ("--wrap-mode=default", "-Dallow-fallback-for=libdrm",
                       "-Dllvm=disabled", "-Dxmlconfig=disabled", "-Dandroid-strict=false"):
            self.assertIn(option, setup["args"])

    def test_glibc_variants_and_all_preserve_output_selection(self):
        for target in ("glibc", "glibc-wl", "glibc-wsi", "all"):
            with self.subTest(target=target):
                result = self.run_cross(target)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                actual = [e["MALI_TARGET"] for e in self.events() if e["stage"] == "icd"]
                expected = (["a64-glibc", "a64-glibc-wsi", "a64-bionic"]
                            if target == "all" else ["a64-" + target])
                self.assertEqual(actual, expected)

    def test_selected_sysroot_reaches_all_build_steps(self):
        default = str(Path(self.env["MALI_DROIDTEST"]) / "tools/sysroot")
        for override in (None, str(self.repo / "override-sysroot")):
            with self.subTest(override=override):
                if override is not None:
                    self.env["BRIDGE_SYSROOT"] = override
                result = self.run_cross("all")
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertTrue(all(e["BRIDGE_SYSROOT"] == (override or default) for e in self.events()))
                machine = (self.tp / "cross-ini/a64-glibc.ini").read_text()
                self.assertIn(self.env["MALI_DROIDTEST"] + "/tools/cc-aarch64-glibc", machine)

    def test_invalid_arguments_stop_before_tools(self):
        for args in (("typo",), ("bionic", "ignored")):
            with self.subTest(args=args):
                result = self.run_cross(*args)
                self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
                self.assertEqual(self.events(), [])


class GlibcWrappers(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="openmali-sysroot-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.cross = self.root / "repo/vk/cross"
        for name in ("cxx-aarch64-glibc", "pkgconf-a64"):
            write(self.cross / name, source("vk/cross/" + name), executable=True)
        self.droidtest = self.root / "configured-droidtest"
        self.default_root = self.droidtest / "tools/sysroot"
        self.override_root = self.root / "override-sysroot"
        for root, version in ((self.default_root, "1.1"), (self.override_root, "2.2")):
            for gcc_version in ("9", "12"):
                (root / "usr/lib/gcc/aarch64-linux-gnu" / gcc_version).mkdir(parents=True)
            self.write_pc(root / "usr/lib/aarch64-linux-gnu/pkgconfig", version)
        self.host_pc = self.root / "host-pkgconfig"
        self.write_pc(self.host_pc, "99.0")
        self.bin = self.root / "bin"
        write(self.bin / "clang++", f"#!{sys.executable}\nimport json, sys\nprint(json.dumps(sys.argv[1:]))\n",
              executable=True)
        self.env = fixture_env()
        self.env.update({"MALI_DROIDTEST": str(self.droidtest),
                         "PATH": str(self.bin) + os.pathsep + os.defpath,
                         "PKG_CONFIG_PATH": str(self.host_pc)})

    @staticmethod
    def write_pc(directory, version):
        write(directory / "cross-fixture.pc", "\n".join([
            "prefix=/usr", "libdir=${prefix}/lib/aarch64-linux-gnu", "includedir=${prefix}/include",
            "Name: Cross fixture", "Description: Synthetic sysroot-selection fixture",
            "Version: " + version, "Libs: -L${libdir} -lcross-fixture",
            "Cflags: -I${includedir}/cross-fixture", "",
        ]))

    def run_wrapper(self, wrapper, *args):
        return subprocess.run([str(self.cross / wrapper), *args], env=self.env,
                              text=True, capture_output=True, timeout=10)

    def test_cxx_honors_droidtest_and_explicit_sysroot(self):
        for root in (self.default_root, self.override_root):
            with self.subTest(root=root):
                if root == self.override_root:
                    self.env["BRIDGE_SYSROOT"] = str(root)
                result = self.run_wrapper("cxx-aarch64-glibc", "-c", "file with spaces.cc")
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                args = json.loads(result.stdout)
                self.assertIn("--target=aarch64-linux-gnu", args)
                self.assertIn("--sysroot=" + str(root), args)
                self.assertIn("--gcc-install-dir=" + str(root / "usr/lib/gcc/aarch64-linux-gnu/12"), args)
                self.assertEqual(args[-2:], ["-c", "file with spaces.cc"])

    def test_cxx_missing_gcc_directory_stops_before_compiler(self):
        self.env["BRIDGE_SYSROOT"] = str(self.root / "missing-sysroot")
        result = self.run_wrapper("cxx-aarch64-glibc", "-c", "fixture.cc")
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "")

    def test_real_pkg_config_uses_selected_target_despite_host_path(self):
        self.assertIsNotNone(shutil.which("pkg-config", path=os.defpath), "pkg-config is required for this fixture")
        for root, expected_version in ((self.default_root, "1.1"), (self.override_root, "2.2")):
            if root == self.override_root:
                self.env["BRIDGE_SYSROOT"] = str(root)
            for host_path in (None, str(self.host_pc)):
                with self.subTest(root=root, host_path=host_path):
                    self.env.pop("PKG_CONFIG_PATH", None)
                    if host_path is not None:
                        self.env["PKG_CONFIG_PATH"] = host_path
                    result = self.run_wrapper("pkgconf-a64", "--modversion", "cross-fixture")
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertEqual(result.stdout.strip(), expected_version)
                    result = self.run_wrapper("pkgconf-a64", "--cflags", "--libs", "cross-fixture")
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    flags = shlex.split(result.stdout)
                    self.assertIn("-I" + str(root / "usr/include/cross-fixture"), flags)
                    self.assertIn("-L" + str(root / "usr/lib/aarch64-linux-gnu"), flags)
                    missing = self.run_wrapper("pkgconf-a64", "--exists", "absent-cross-fixture")
                    self.assertNotEqual(missing.returncode, 0)


if __name__ == "__main__":
    unittest.main()
