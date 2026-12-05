# SPDX-License-Identifier: MIT
# Shared identity contract for the builder and the verifier; root is an extracted pair.
openmali_pair_id() (
   set -o pipefail
   export LC_ALL=C
   cd -- "$1" || return 1
   [ -f android/libvulkan_panfrost.so ] || return 1
   local sum
   sum=$(sha256sum android/meta.json android/*.so linux/meta.json linux/libvulkan_panfrost.so | sha256sum) || return 1
   printf '%s\n' "${sum:0:32}"
)

openmali_pair_tag_matches() {
   local id
   id=$(openmali_pair_id "$1") || return 1
   [ "$2" = "PanVK-MaliOpen-$id" ]
}
