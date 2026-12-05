#!/bin/bash
# SPDX-License-Identifier: MIT
# Harmless strings and text files only; no ELF, archive, installer, or device.
set -euo pipefail
export LC_ALL=C
P=$(cd "$(dirname "$0")" && pwd)
. "$P/release-provenance.sh"
w=$(mktemp -d)
trap 'rm -rf -- "$w"' EXIT
approved=0123456789abcdef0123456789abcdef01234567
other=fedcba9876543210fedcba9876543210fedcba98
digest=959d28a6d31268bcda118f55cd73a3e1b1b68ba6ece2212395ada1ae05c7a927
rcpt="$w/receipt"
printf '%s\n' 'approved harmless bytes' >"$w/approved"
printf '%s\n' 'different harmless bytes' >"$w/changed"

receipt() { printf 'commit  %s\nsha256  %s\ndirty   %s\n' "$1" "$2" "$3" >"$rcpt"; }
reject_receipt() {
   if openmali_release_receipt_digest "$rcpt" "$approved"; then
      echo "unexpected receipt accepted: $1" >&2; exit 1
   fi
}

receipt "$approved" "$digest" 0
[ "$(openmali_release_receipt_digest "$rcpt" "$approved")" = "$digest" ]
openmali_release_staged_hash "$digest" "$w/approved"
if openmali_release_staged_hash "$digest" "$w/changed"; then exit 1; fi
if openmali_release_staged_hash "$digest" "$w/missing"; then exit 1; fi
receipt "$other" "$digest" 0; reject_receipt wrong-commit
receipt "$approved" "$digest" 1; reject_receipt dirty
receipt "$approved" truncated 0; reject_receipt malformed-digest
receipt "$approved" "$digest" 0; printf 'commit %s\n' "$approved" >>"$rcpt"; reject_receipt duplicate-commit
receipt "$approved" "$digest" 0; printf 'sha256 %s\n' "$digest" >>"$rcpt"; reject_receipt duplicate-digest
printf 'commit %s\nsha256 %s\n' "$approved" "$digest" >"$rcpt"; reject_receipt missing-clean
echo "OK: exact clean source and digest required; staged bytes match only their own approved receipt"
