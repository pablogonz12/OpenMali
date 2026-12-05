#!/bin/bash
# SPDX-License-Identifier: MIT
# Plain review metadata only: no ELF, driver, archive, or device is used.
set -euo pipefail
export LC_ALL=C
P=$(cd "$(dirname "$0")" && pwd)
. "$P/android-elf.sh"

header='ELF Header:
  Class: ELF64
  Data: 2s complement, little endian
  Type: DYN (Shared object file)
  Machine: AArch64
Dynamic section:'
bionic=' 0x0000000000000001 (NEEDED) Shared library: [libc.so]'
glibc=' 0x0000000000000001 (NEEDED) Shared library: [libc.so.6]'
helper=' 0x0000000000000001 (NEEDED) Shared library: [libdrm_full.so]'
note='Displaying notes found in: .note.android.ident
  Owner                Data size         Description
  Android              0x00000004        NT_VERSION (version)'
no_note_driver="$header"$'\n'"$bionic"
noted_driver="$no_note_driver"$'\n'"$note"

android_aarch64_metadata_ok "$noted_driver" driver
android_aarch64_metadata_ok "$no_note_driver" driver
android_aarch64_metadata_ok "$header" helper
android_ident_note_present "$noted_driver"
android_ident_note_present "${noted_driver/0x00000004/0x00000084}"
if android_ident_note_present "$no_note_driver"; then exit 1; fi
if android_ident_note_present "${noted_driver/.note.android.ident/.note.other}"; then exit 1; fi
if android_ident_note_present "${noted_driver/0x00000004/0x00000003}"; then exit 1; fi
android_elf_needs_helper "$no_note_driver"$'\n'"$helper"
if android_elf_needs_helper "$no_note_driver"; then exit 1; fi

reject() {
   if android_aarch64_metadata_ok "$3" "$2" 2>/dev/null; then
      echo "unexpected metadata admission: $1" >&2
      exit 1
   fi
}
for role in driver helper; do
   reject "32-bit class" "$role" "${noted_driver/ELF64/ELF32}"
   reject "big endian" "$role" "${noted_driver/little endian/big endian}"
   reject "relocatable type" "$role" "${noted_driver/DYN/REL}"
   reject "other architecture" "$role" "${noted_driver/AArch64/X86-64}"
   reject "glibc instead of Bionic" "$role" "$header"$'\n'"$glibc"
   reject "mixed libc dependencies" "$role" "$noted_driver"$'\n'"$glibc"
done
reject "driver without direct libc.so" driver "$header"$'\n'"$note"
echo "OK: AArch64 ELF/dependency checks allow note-less driver and helper metadata; note detection is diagnostic only"
