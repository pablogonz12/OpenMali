# SPDX-License-Identifier: MIT
# Keep the builder and verifier on the same static GNU readelf metadata contract.
android_elf_needs_bionic_libc() {
   grep -Eq '\(NEEDED\)[[:space:]]+Shared library: \[libc\.so\][[:space:]]*$' <<<"$1"
}

android_elf_bad() {
   printf 'Android ELF metadata: %s\n' "$1" >&2
   return 1
}

android_aarch64_metadata_ok() {
   local info=$1 role=$2
   grep -Eq '^ *Class:[[:space:]]+ELF64$' <<<"$info" ||
      { android_elf_bad "expected ELF64"; return 1; }
   grep -Eq '^ *Data:.*little endian$' <<<"$info" ||
      { android_elf_bad "expected little-endian data"; return 1; }
   grep -Eq '^ *Type:[[:space:]]+DYN([[:space:]]|$)' <<<"$info" ||
      { android_elf_bad "expected ET_DYN"; return 1; }
   grep -Eq '^ *Machine:[[:space:]]+AArch64$' <<<"$info" ||
      { android_elf_bad "expected AArch64 machine"; return 1; }
   if grep -Eq '\(NEEDED\)[[:space:]]+Shared library: \[libc\.so\.6\][[:space:]]*$' <<<"$info"; then
      android_elf_bad "direct glibc libc.so.6 dependency"
      return 1
   fi
   case $role in
      driver) android_elf_needs_bionic_libc "$info" || android_elf_bad "driver lacks direct libc.so dependency" ;;
      helper) return 0 ;;
      *) android_elf_bad "unknown component role" ;;
   esac
}

# The Android/1 (NT_VERSION) description contains at least a 4-byte API level.
# Standard NDK CRT builds carry this note; it is not required by the loader.
android_ident_note_present() {
   awk '
      /^[[:space:]]*Displaying notes found/ {
         in_android = ($0 ~ /Displaying notes found in:/ && $NF == ".note.android.ident")
         next
      }
      in_android && $1 == "Android" && $2 ~ /^0x[[:xdigit:]]+$/ && $3 == "NT_VERSION" {
         size = tolower($2)
         sub(/^0x0*/, "", size)
         if (length(size) > 1 || size ~ /^[4-9a-f]$/) ok = 1
      }
      END { exit !ok }
   ' <<<"$1"
}

# Print metadata only after static header/dependency checks. Never load the file.
read_android_aarch64_elf() {
   local file=$1 role=$2 info notes
   [ -f "$file" ] || { android_elf_bad "missing $file"; return 1; }
   info=$(LC_ALL=C readelf -W -h -d -- "$file" 2>/dev/null) ||
      { android_elf_bad "could not read headers and dependencies of $file"; return 1; }
   android_aarch64_metadata_ok "$info" "$role" || return 1
   if ! notes=$(LC_ALL=C readelf -W -n -- "$file" 2>/dev/null) || ! android_ident_note_present "$notes"; then
      printf 'NOTE: %s has no recognized Android identification note (not required)\n' "$file" >&2
   fi
   if [ "$role" = helper ] && ! android_elf_needs_bionic_libc "$info"; then
      printf 'NOTE: %s has no direct libc.so dependency; helper Bionic ABI not established\n' "$file" >&2
   fi
   printf '%s\n' "$info"
}

android_elf_needs_helper() {
   grep -Eq '\(NEEDED\)[[:space:]]+Shared library: \[libdrm_full\.so\][[:space:]]*$' <<<"$1"
}
