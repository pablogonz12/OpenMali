#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Validate the central-directory inventory of a locally supplied release ZIP."""
from collections import Counter
import stat
import sys
import zipfile

FLAT = frozenset({
    "LICENSE", "NEEDED.txt", "NOTICE-MESA.txt", "README.txt", "VERSION",
    "icd.json", "libvulkan_panfrost.so", "meta.json", "SHA256SUMS",
})
PAIR = frozenset({
    "manifest.json", "SHA256SUMS", "android/meta.json", "android/libvulkan_panfrost.so",
    "linux/LICENSE", "linux/NOTICE-MESA.txt", "linux/VERSION", "linux/icd.json",
    "linux/libvulkan_panfrost.so", "linux/meta.json",
})
PAIR_DIRS = frozenset({"android/", "linux/"})
PAIR_OPTIONAL = PAIR_DIRS | {"android/libdrm_full.so"}


def inventory_scope(members):
    """Match fixed package layouts without opening or extracting any member."""
    counts = Counter()
    for member in members:
        name = member.filename
        if name != member.orig_filename:
            raise ValueError("non-canonical ZIP member name")
        kind = stat.S_IFMT(member.external_attr >> 16)
        allowed_kind = stat.S_IFDIR if member.is_dir() else stat.S_IFREG
        if kind not in (0, allowed_kind):
            raise ValueError("unexpected ZIP member type")
        counts[name] += 1
        if counts[name] != 1:
            raise ValueError("duplicate ZIP member")
    names = set(counts)
    if names == FLAT:
        return "flat"
    if PAIR <= names <= PAIR | PAIR_OPTIONAL:
        return "pair"
    raise ValueError("missing or unexpected ZIP members")


def archive_scope(path):
    with zipfile.ZipFile(path) as archive:
        return inventory_scope(archive.infolist())


if __name__ == "__main__":
    try:
        if len(sys.argv) != 2:
            raise ValueError("expected one ZIP path")
        print(archive_scope(sys.argv[1]))
    except (OSError, ValueError, zipfile.BadZipFile) as exc:
        print(f"ZIP inventory: {exc}", file=sys.stderr)
        sys.exit(1)
