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

# Harmless fixture stands in for input ZIP bytes; no archive tool or ELF is involved.
candidate="$w/candidate input.txt"
staged="$w/pinned input.txt"
cp -- "$w/approved" "$candidate"
openmali_release_stage_android_input "$digest" "$candidate" "$staged"
cmp -- "$w/approved" "$staged"
cp -- "$w/changed" "$candidate"
openmali_release_staged_hash "$digest" "$staged"
reject_android_input() {
   if openmali_release_stage_android_input "$1" "$2" "$3"; then
      echo "unexpected Android input accepted: $4" >&2; exit 1
   fi
}
reject_android_input "$digest" "$candidate" "$w/wrong bytes" mismatched-input
reject_android_input "$digest" "$w/missing" "$w/missing bytes" missing-input
reject_android_input "$digest" "$w" "$w/directory bytes" non-file-input
reject_android_input truncated "$w/approved" "$w/invalid digest" invalid-digest
reject_android_input "$digest" "$candidate" "$staged" existing-snapshot
openmali_release_staged_hash "$digest" "$staged"
echo "OK: only approved Android input bytes qualify and the staged snapshot does not follow source edits"

# CLI negative cases all stop before the Git, build, and packaging checks.
reject_release_cli() {
   local expected=$1 message status=0; shift
   message=$(bash "$P/build-zip.sh" "$@" 2>&1) || status=$?
   if [[ $status != 2 || $message != *"$expected"* ]]; then
      printf 'unexpected release flag result (%s): %s\n' "$status" "$message" >&2; exit 1
   fi
}
reject_release_cli 'requires --release-main' --android-sha256 "$digest"
reject_release_cli 'requires one full lowercase SHA-256' --android-sha256 truncated
reject_release_cli 'requires one full lowercase SHA-256' --android-sha256 "$digest" --android-sha256 "$digest"
reject_release_cli 'requires --bundle, --android-sha256' --release-main "$approved" --bundle "$w/approved"

# Test the independent ref/worktree gate using only a disposable local repository.
(
   unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE GIT_COMMON_DIR GIT_OBJECT_DIRECTORY
   export GIT_CONFIG_NOSYSTEM=1 GIT_CONFIG_GLOBAL=/dev/null
   fixture="$w/git-fixture"
   git init --quiet --template="" --object-format=sha1 --initial-branch=fixture "$fixture"
   git -C "$fixture" config user.name "OpenMali release fixture"
   git -C "$fixture" config user.email "fixture.invalid"
   mkdir "$fixture/vk"
   printf '%s\n' 'first fixture revision' >"$fixture/README.md"
   git -C "$fixture" add README.md
   git -C "$fixture" commit --quiet --no-gpg-sign -m "first fixture revision"
   prior=$(git -C "$fixture" rev-parse HEAD)
   printf '%s\n' 'second fixture revision' >"$fixture/README.md"
   git -C "$fixture" add README.md
   git -C "$fixture" commit --quiet --no-gpg-sign -m "second fixture revision"
   pinned=$(git -C "$fixture" rev-parse HEAD)

   reject_snapshot() {
      if openmali_release_snapshot_ok "$fixture/vk/.." "$2" 2>/dev/null; then
         echo "unexpected Git snapshot accepted: $1" >&2
         exit 1
      fi
   }

   # This ref is just a fixture; there is no remote or network request.
   reject_snapshot missing-origin-main "$pinned"
   git -C "$fixture" update-ref refs/remotes/origin/main "$prior"
   reject_snapshot stale-origin-main "$pinned"
   git -C "$fixture" update-ref refs/remotes/origin/main "$pinned"
   openmali_release_snapshot_ok "$fixture/vk/.." "$pinned"
   reject_snapshot wrong-approved-head "$prior"

   # README is deliberately outside vk/: release mode requires the whole tracked tree.
   printf '%s\n' 'tracked edit outside vk' >"$fixture/README.md"
   reject_snapshot unstaged-tracked-edit "$pinned"
   git -C "$fixture" add README.md
   git -C "$fixture" diff --quiet -- README.md # Confirm the next case is staged-only.
   reject_snapshot staged-only-tracked-edit "$pinned"
)
echo "OK: release Git snapshot requires matched full refs and a clean tracked tree"

# Exercise the release publishing boundary with text files, not a real package.
stage="$w/staged output"
out="$w/completed output"
create_output_fixture() {
   mkdir -- "$stage"
   printf '%s\n' 'harmless flat data' >"$stage/flat.txt"
   printf '%s\n' 'harmless pair data' >"$stage/pair.txt"
   printf '%s\n' 'harmless receipt' >"$stage/receipt.txt"
}
check_output_fixture() {
   grep -qxF 'harmless flat data' "$1/flat.txt"
   grep -qxF 'harmless pair data' "$1/pair.txt"
   grep -qxF 'harmless receipt' "$1/receipt.txt"
}
reject_existing_output() {
   if openmali_release_publish_dir "$stage" "$out" 2>/dev/null; then
      echo "unexpected release publication over $1" >&2; exit 1
   fi
   check_output_fixture "$stage"
}
create_output_fixture
openmali_release_publish_dir "$stage" "$out"
[[ ! -e $stage && ! -L $stage ]]
check_output_fixture "$out"

# A destination may appear after preflight. Never replace even an empty directory.
create_output_fixture
out="$w/existing output"
mkdir -- "$out"
reject_existing_output 'an empty directory'
[[ -d $out && -z $(find "$out" -mindepth 1 -print -quit) ]]
rmdir -- "$out"
printf '%s\n' 'already published' >"$out"
reject_existing_output 'a regular file'
grep -qxF 'already published' "$out"
rm -- "$out"
ln -s -- "$w/absent output" "$out"
reject_existing_output 'a dangling symlink'
[[ -L $out && $(readlink -- "$out") = "$w/absent output" && ! -e "$w/absent output" ]]
echo "OK: release output publishes the complete directory and cannot replace an existing destination"
