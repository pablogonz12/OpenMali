#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Read-only, offline receipt for a known Linux-only trial artifact, never install or run it.

The expected ZIP/ELF digests and Git revision must come from the trusted build receipt,
NOT from the archive itself. Also use the project's verify-zip.sh on the pinned artifact.
Exit 0: valid archive and target declared; 2: rejected archive; 3: target not declared.
A receipt only identifies archive bytes and declarations. It cannot admit or attest a
loaded driver, guest dependencies, an app version, graphics, or FPS.
"""
import argparse
import hashlib
import io
import json
import re
import struct
import sys
import zipfile
import zlib

LIB = "libvulkan_panfrost.so"
MEMBERS = {"LICENSE", "NOTICE-MESA.txt", "README.txt", "NEEDED.txt", "VERSION",
           "SHA256SUMS", "icd.json", "meta.json", LIB}
TARGETS = {"x4": ("v10", "G610"), "cmf": ("v11", "G615"), "x8": ("v13", "G925")}
CAP = 64 * 1024 * 1024
HW_GENERATION = re.compile(r"(v[0-9]+) \((G[0-9]+(?:/G[0-9]+)*)\)")


def check(ok, why):
    if not ok:
        raise ValueError(why)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def strict_keys(pairs):
    out = {}
    for key, value in pairs:
        check(key not in out, "duplicate JSON key")
        out[key] = value
    return out


def receipt(path, archive_sha, driver_sha, commit, target):
    check(re.fullmatch(r"[a-f0-9]{64}", archive_sha) and
          re.fullmatch(r"[a-f0-9]{64}", driver_sha) and
          re.fullmatch(r"[a-f0-9]{40}", commit), "expected independent full lowercase pins")
    with open(path, "rb") as f:
        # Single bounded snapshot: no race between archive hash and inspection.
        blob = f.read(CAP + 1)
    check(len(blob) <= CAP and sha(blob) == archive_sha, "archive size or hash mismatch")
    with zipfile.ZipFile(io.BytesIO(blob)) as z:
        infos = z.infolist()
        check(len(infos) == len(MEMBERS) and {i.filename for i in infos} == MEMBERS,
              "expected exactly nine flat Linux-only members (no pairs, paths or duplicates)")
        check(all(i.orig_filename == i.filename and (i.external_attr >> 28) in (0, 8)
                  and not (i.flag_bits & 1)
                  and i.compress_type in (zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED)
                  for i in infos), "only ordinary unencrypted files accepted")
        check(sum(i.file_size for i in infos) <= CAP and
              all(i.filename == LIB or i.file_size <= 1024 * 1024 for i in infos),
              "unexpected member sizes")
        files = {i.filename: z.read(i) for i in infos}
    lines = files["SHA256SUMS"].decode("ascii").splitlines()
    want = {f"{sha(files[name])}  {name}" for name in MEMBERS - {"SHA256SUMS"}}
    check(len(lines) == len(want) and set(lines) == want, "checksum set mismatch")
    lib = files[LIB]
    check(sha(lib) == driver_sha, "driver hash mismatch")
    check(len(lib) >= 64 and lib[:7] == b"\x7fELF\x02\x01\x01" and
          struct.unpack_from("<HH", lib, 16) == (3, 183), "not ARM64 little-endian ELF64 DYN")
    # Cross-check source identity against both the library's marker and packager VERSION.
    check(b"\x00" + commit[:10].encode() + b"\x00" in lib, "missing build revision marker")
    version = files["VERSION"].decode().split()
    check(len(version) == 5 and version[2] == "a64-glibc-wsi" and
          re.fullmatch(r"[0-9a-f]{7,40}", version[4]) and
          commit.startswith(version[4]), "package revision or variant mismatch")
    meta = json.loads(files["meta.json"], object_pairs_hook=strict_keys)
    icd = json.loads(files["icd.json"], object_pairs_hook=strict_keys)
    check(isinstance(meta, dict) and isinstance(icd, dict) and isinstance(icd.get("ICD"), dict),
          "invalid metadata")
    check(type(meta.get("schemaVersion")) is int and meta["schemaVersion"] == 1 and
          meta.get("testOnly") is False and meta.get("arch") == "aarch64" and
          meta.get("variant") == "a64-glibc-wsi" and meta.get("kind") == "linux-vulkan-icd"
          and meta.get("libc") == "glibc" and meta.get("libraryName") == LIB and
          icd["ICD"].get("library_path") == "./" + LIB, "unexpected manifest")
    check(isinstance(meta.get("minGlibc"), str) and
          re.fullmatch(r"[0-9]+\.[0-9]+", meta["minGlibc"]), "missing GLIBC floor")
    hardware = meta.get("hwGenerations")
    check(isinstance(hardware, list) and all(isinstance(s, str) for s in hardware),
          "missing hardware declarations")
    declarations = [HW_GENERATION.fullmatch(s) for s in hardware]
    check(all(declarations), "invalid hardware declarations")
    gen, gpu = TARGETS[target]
    declared = any(gen == match[1] and gpu in match[2].split("/") for match in declarations)
    return dict(schema="openmali.host_trial_archive.v1", target=target, gpu=gpu,
                commit=commit, archive_sha256=archive_sha, driver_sha256=driver_sha,
                min_glibc_declared=meta["minGlibc"], declared_target=declared,
                evidence="archive-only", runtime_loaded="not_measured")


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("archive")
    ap.add_argument("--expected-archive-sha256", required=True)
    ap.add_argument("--expected-driver-sha256", required=True)
    ap.add_argument("--expected-source", required=True)
    ap.add_argument("--target", choices=TARGETS, required=True)
    args = ap.parse_args()
    try:
        row = receipt(args.archive, args.expected_archive_sha256, args.expected_driver_sha256,
                      args.expected_source, args.target)
    except (ValueError, KeyError, TypeError, OSError, zipfile.BadZipFile, RuntimeError,
            EOFError, zlib.error) as e:
        print(f"trial archive rejected: {e}", file=sys.stderr)
        return 2
    print(json.dumps(row, sort_keys=True))
    return 0 if row["declared_target"] else 3


if __name__ == "__main__":
    sys.exit(main())
