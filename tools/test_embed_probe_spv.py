# SPDX-License-Identifier: MIT
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

GEN = Path(__file__).with_name("embed-probe-spv.py")


class EmbeddedProbe(unittest.TestCase):
    def test_single_file(self):
        if not shutil.which("cc"):
            self.skipTest("C compiler unavailable")
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            blob = struct.pack("<5I", 0x07230203, 0x10000, 0, 1, 0)
            (d / "a.spv").write_bytes(blob)
            (d / "b.spv").write_bytes(blob + b"ABCD")
            out = subprocess.check_output([sys.executable, GEN, d/"a.spv", d/"b.spv"])
            (d / "wrap.c").write_bytes(out)
            (d / "probe.c").write_text(r'''
#include <assert.h>
#include <errno.h>
#include <stdio.h>
int main(void) {
    FILE *f = fopen("@embedded/a.spv", "rb");
    assert(f && !fseek(f, 0, SEEK_END) && ftell(f) == 20);
    rewind(f);
    assert(fgetc(f) == 3);
    fclose(f);
    f = fopen("@embedded/b.spv", "rb");
    assert(f && !fseek(f, -4, SEEK_END) && fgetc(f) == 'A');
    fclose(f);
    assert(!fopen("@embedded/missing.spv", "rb") && errno == ENOENT);
    assert(!fopen("@embedded/a.spv", "wb") && errno == EACCES);
    f = fopen("ordinary", "rb");
    assert(f && fgetc(f) == 'X');
    fclose(f);
}
''')
            (d / "ordinary").write_bytes(b"X")
            subprocess.run(["cc", "-Wall", "-Wextra", "-Werror", "probe.c",
                            "wrap.c", "-Wl,--wrap=fopen", "-o", "probe"], cwd=d, check=True)
            (d / "a.spv").unlink()
            (d / "b.spv").unlink()
            subprocess.run([d/"probe"], cwd=d, check=True)

    def test_bad_inputs(self):
        with tempfile.TemporaryDirectory() as tmp:
            shader = Path(tmp)/"a.spv"
            shader.write_bytes(b"not a shader")
            r = subprocess.run([sys.executable, GEN, shader], capture_output=True)
            self.assertNotEqual(r.returncode, 0)
            self.assertFalse(r.stdout)
            shader.write_bytes(struct.pack("<5I", 0x07230203, 0x10000, 0, 1, 0))
            r = subprocess.run([sys.executable, GEN, shader, shader], capture_output=True)
            self.assertNotEqual(r.returncode, 0)
            self.assertFalse(r.stdout)


if __name__ == "__main__":
    unittest.main()
