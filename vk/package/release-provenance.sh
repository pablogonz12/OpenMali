# SPDX-License-Identifier: MIT
# Read exactly one commit, digest and clean indicator from a trusted local receipt.
# Never source the receipt as shell code.
openmali_release_receipt_digest() {
   local receipt=$1 approved=$2
   [[ $approved =~ ^[0-9a-f]{40}$ && -f $receipt ]] || return 1
   awk -v approved="$approved" '
      $1 == "commit" { if (++n_commit != 1 || NF != 2 || $2 != approved) bad = 1 }
      $1 == "sha256" {
         if (++n_sha != 1 || NF != 2 || length($2) != 64 || $2 !~ /^[0-9a-f]+$/) bad = 1
         sha = $2
      }
      $1 == "dirty" { if (++n_dirty != 1 || NF != 2 || $2 !~ /^0$/) bad = 1 }
      END {
         if (bad || n_commit != 1 || n_sha != 1 || n_dirty != 1) exit 1
         print sha
      }
   ' "$receipt"
}

openmali_release_staged_hash() {
   local expected=$1 packed_file=$2 got
   [[ $expected =~ ^[0-9a-f]{64}$ && -f $packed_file ]] || return 1
   got=$(sha256sum <"$packed_file") || return 1
   [ "${got%% *}" = "$expected" ]
}

# Copy only into a new file under the caller's private, disposable release staging directory.
# All archive readers must use this verified copy, never reopen the caller's source path.
openmali_release_stage_android_input() {
   local expected=$1 src=$2 staged=$3
   [[ $expected =~ ^[0-9a-f]{64}$ && -f $src && ! -e $staged && ! -L $staged ]] || return 1
   cp -T -- "$src" "$staged" && openmali_release_staged_hash "$expected" "$staged"
}

# Local guard only: the caller verifies the exact approved SHA against GitHub.
openmali_release_snapshot_ok() {
   local repo=$1 approved=$2 head main
   [[ $approved =~ ^[0-9a-f]{40}$ ]] || return 1
   head=$(git -C "$repo" rev-parse --verify HEAD) || return 1
   main=$(git -C "$repo" rev-parse --verify refs/remotes/origin/main) || return 1
   [[ $head = "$approved" && $main = "$approved" ]] &&
      git -C "$repo" diff --no-ext-diff --quiet HEAD --
}

# Both directories are on the same filesystem; caller creates staged privately
# under the output parent. GNU mv can succeed when a no-clobber move is skipped.
openmali_release_publish_dir() {
   local staged=$1 out=$2
   mv -nT -- "$staged" "$out" && [[ ! -e $staged && ! -L $staged ]]
}
