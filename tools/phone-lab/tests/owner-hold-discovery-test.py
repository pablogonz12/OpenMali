#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Test a candidate phone-lab lib.sh using synthetic ADB only."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

lib = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    hold = root / "phones" / "reserved" / "OWNER_HOLD"
    hold.parent.mkdir(parents=True)
    hold.touch()
    (root / "phones.conf").write_text("reserved|RESERVED|pkg|120\nallowed|ALLOWED|pkg|120\n")
    adb = root / "adb"
    adb.write_text("""#!/bin/sh
echo "$*" >> "$ADB_LOG"
case "$*" in
  '-s ALLOWED get-state') exit 1;;
  'mdns services') echo 'adb-ALLOWED-foo _adb-tls-connect._tcp 192.0.2.1:1234';;
  'connect 192.0.2.1:1234') exit 0;;
  '-s 192.0.2.1:1234 get-state') echo device;;
  devices) printf 'List of devices attached\n192.0.2.2:4321 device\n';;
  '-s 192.0.2.2:4321 shell getprop ro.serialno') echo RESERVED;;
  *) exit 1;;
esac
""")
    adb.chmod(0o700)
    log = root / "adb.log"
    env = dict(os.environ, M=tmp, ADB=str(adb), ADB_LOG=str(log))
    def call(code):
        log.write_text("")
        result = subprocess.run(["bash", "-c", '. "$1"; '+code,
                                 "test", str(lib)], env=env, capture_output=True,
                                text=True, timeout=10)
        return result, log.read_text().splitlines()

    for code in ("phone reserved", "phone_lock reserved"):
        r, commands = call(code)
        assert r.returncode == 4 and "OWNER_HOLD" in r.stderr, (r, commands)
        assert not commands, commands
    r, commands = call('phone allowed && test "$P_SERIAL" = 192.0.2.1:1234')
    assert r.returncode == 0, (r, commands)
    assert commands == ["-s ALLOWED get-state", "mdns services",
                        "connect 192.0.2.1:1234", "-s 192.0.2.1:1234 get-state"], commands
    hold.unlink()
    r, commands = call('phone allowed && test "$P_SERIAL" = 192.0.2.1:1234')
    assert r.returncode == 0, (r, commands)
    assert "devices" in commands and "-s 192.0.2.2:4321 shell getprop ro.serialno" in commands, commands
print("PASS: held phone resolution and lock cause zero ADB calls; allowed discovery avoids unknown endpoints during hold; ordinary fallback retained")
