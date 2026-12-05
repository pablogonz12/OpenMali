# SPDX-License-Identifier: MIT
# Given a supported Linux variant, say whether it also outputs a pair.
openmali_variant_mode() {
   case $1 in
      a64-glibc-wsi)
         if [ -n "$2" ]; then printf '%s\n' pair; else printf '%s\n' flat; fi
         ;;
      a64-glibc|a64-glibc-wl|native) printf '%s\n' flat ;;
      *) return 2 ;;
   esac
}
