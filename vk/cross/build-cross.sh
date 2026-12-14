#!/bin/bash
# SPDX-License-Identifier: MIT
# Cross builds of Mesa's static libs + our ICD: ./cross/build-cross.sh [glibc|bionic|glibc-wl|glibc-wsi|all]
# all = glibc + bionic + glibc-wsi (the packaging default); glibc-wl is separate.
#   out/a64-glibc/  (guest, Ubuntu arm64 sysroot of droidtest/tools)   out/a64-bionic/ (adb shell, NDK r27d, API 29)
# Prereq: native build-vk exists (README.md); its host tools mesa_clc, vtn_bindgen2, panfrost_compile are built here.
set -euo pipefail
what=${1:-all}
if [ "$#" -gt 1 ]; then
  echo "usage: build-cross.sh [glibc|bionic|glibc-wl|glibc-wsi|all]" >&2
  exit 2
fi
case "$what" in
  glibc|bionic|glibc-wl|glibc-wsi|all) ;;
  *) echo "unknown cross target: $what" >&2; exit 2 ;;
esac
V=$(cd "$(dirname "$0")/.." && pwd); TP=$V/../third_party; X=$V/cross
# third_party is untracked and lives in the main checkout: link it into a fresh worktree (no absolute path in the repo)
if [ ! -e "$TP" ]; then
  MAIN=$(dirname "$(git -C "$V" rev-parse --path-format=absolute --git-common-dir)")
  [ -d "$MAIN/third_party" ] || { echo "no third_party in $V/.. or main checkout $MAIN"; exit 1; }
  ln -s "$MAIN/third_party" "$TP"
fi
DT=${MALI_DROIDTEST:-$HOME/Projects/mali-gaming/droidtest}
# Both repo-owned wrappers and droidtest's C compiler receive the same sysroot.
export BRIDGE_SYSROOT=${BRIDGE_SYSROOT:-$DT/tools/sysroot}
# meson machine files are generated from the .ini.in templates so no absolute path is committed. They live at a path that never
# moves (shared third_party/cross-ini, remembered by the Mesa build dirs) and point at the MAIN checkout's wrappers (cross/), so
# removing a worktree cannot make them stale. A build dir that remembers a missing cross file is re-pointed once (--reconfigure).
MAIN=$(dirname "$(git -C "$V" rev-parse --path-format=absolute --git-common-dir)")
[ -x "$MAIN/vk/cross/ndk-c" ] && XM=$MAIN/vk/cross || XM=$X
INI=$TP/cross-ini
mkdir -p "$INI"
for t in a64-glibc a64-bionic; do  # rewritten only on change: a newer mtime would make meson regenerate (and re-warn) every run
  sed "s#@CROSS@#$XM#g; s#@DROIDTEST@#$DT#g" "$X/$t.ini.in" >"$INI/$t.ini.new"
  cmp -s "$INI/$t.ini.new" "$INI/$t.ini" && rm "$INI/$t.ini.new" || mv "$INI/$t.ini.new" "$INI/$t.ini"
done
fixdir() { # <builddir> <ini>: a build dir remembers its machine file by path; re-point it when that file is gone (repo moved)
  [ -f "$1/build.ninja" ] || return 0
  "$TP/venv/bin/python" - "$1" "$2" <<'PY'
import sys, re, os
from mesonbuild import coredata
b, ini = sys.argv[1:3]
cd = coredata.load(b)
if all(os.path.exists(f) for f in cd.cross_files):
    sys.exit(0)
cd.cross_files = [ini]
coredata.save(cd, b)
p = b + "/meson-private/cmd_line.txt"
t = open(p).read()
open(p, "w").write(re.sub(r"cross_file = \[.*\]", "cross_file = ['%s']" % ini, t))
print("note: re-pointed %s to %s" % (b, ini))
PY
}
export PATH=$TP/venv/bin:$TP/build-vk/src/compiler/clc:$TP/build-vk/src/compiler/spirv:$TP/build-vk/src/panfrost/clc:$PATH
ninja -C "$TP/build-vk" src/compiler/clc/mesa_clc src/compiler/spirv/vtn_bindgen2 src/panfrost/clc/panfrost_compile
COMMON="-Dbuildtype=release -Dgallium-drivers= -Dvulkan-drivers=panfrost -Dtools= -Dglx=disabled -Dplatforms= -Degl=disabled
  -Dgbm=disabled -Dgles1=disabled -Dgles2=disabled -Dopengl=false -Dllvm=disabled -Dvalgrind=disabled -Dlibunwind=disabled
  -Dpanfrost-rust=false -Dmesa-clc=system -Dprecomp-compiler=system -Db_ndebug=false"
if [ "$what" = glibc ] || [ "$what" = all ]; then
  B=$TP/build-vk-a64-glibc; fixdir $B $INI/a64-glibc.ini
  [ -f $B/build.ninja ] || meson setup $B $TP/mesa --cross-file $INI/a64-glibc.ini $COMMON -Dxmlconfig=enabled
  # the PanVK .so is only the convenient target that pulls in every static library (it is not shipped)
  ninja -C $B src/panfrost/vulkan/libvulkan_panfrost.so
  MESA_BUILD=$B MALI_TARGET=a64-glibc "$V/build.sh"
fi
if [ "$what" = glibc-wl ]; then   # (not in "all") the WSI variant (Wayland platform): what the guest benchmarks and games load
  B=$TP/build-vk-a64-glibc-wl; fixdir $B $INI/a64-glibc.ini
  [ -f $B/build.ninja ] || meson setup $B $TP/mesa --cross-file $INI/a64-glibc.ini ${COMMON/-Dplatforms=/-Dplatforms=wayland} -Dxmlconfig=enabled
  ninja -C $B src/panfrost/vulkan/libvulkan_panfrost.so
  MESA_BUILD=$B MALI_TARGET=a64-glibc-wl "$V/build.sh"
fi
if [ "$what" = glibc-wsi ] || [ "$what" = all ]; then   # Wayland + X11 platforms: the guest's Steam clients are X11 clients of
  # gamescope's Xwayland, so this is what package/build-zip.sh ships by default - `all` has to build it, or the documented
  # workflow cannot produce the default input (CR thread, vk/package/build-zip.sh:27).
  PATH_saved=$PATH
  export PATH=$X/hostbin:$PATH   # host wayland-scanner reporting the sysroot libwayland version
  B=$TP/build-vk-a64-glibc-wsi; fixdir $B $INI/a64-glibc.ini
  [ -f $B/build.ninja ] || meson setup $B $TP/mesa --cross-file $INI/a64-glibc.ini ${COMMON/-Dplatforms=/-Dplatforms=wayland,x11} -Dxmlconfig=enabled
  ninja -C $B src/panfrost/vulkan/libvulkan_panfrost.so
  MESA_BUILD=$B MALI_TARGET=a64-glibc-wsi "$V/build.sh"
  export PATH=$PATH_saved   # $X/hostbin must not follow us into the bionic build when $what = all
fi
if [ "$what" = bionic ] || [ "$what" = all ]; then
  B=$TP/build-vk-a64-bionic; fixdir $B $INI/a64-bionic.ini
  # libdrm comes from Mesa's own wrap (needs network once); the NDK lacks cutils/native_handle.h, pthread_cancel
  # and sync_wait: cross/shim + cross/ndk-c force-include them, Mesa itself stays unmodified (0 patches).
  [ -f $B/build.ninja ] || meson setup $B $TP/mesa --cross-file $INI/a64-bionic.ini --wrap-mode=default \
     -Dallow-fallback-for=libdrm $COMMON -Dxmlconfig=disabled -Dzstd=disabled -Dandroid-libbacktrace=disabled \
     -Dandroid-libperfetto=disabled -Dandroid-strict=false
  # PanVK's shared-library link is not needed by our ICD and lacks Android link
  # dependencies here. Build our required archives and libdrm objects directly.
  # Never reinterpret a failed compile as an expected oracle-link failure: old
  # archives may still exist after Ninja fails.
  . "$V/mesa-libs.sh"
  ninja -C "$B" build.ninja   # finish any Meson regeneration before listing targets
  targets=$(ninja -C "$B" -t targets all)
  drm_objects=()
  while IFS= read -r entry; do
    target=${entry%%: *}
    case "$target" in subprojects/libdrm-*/libdrm.so.p/*.o) drm_objects+=("$target") ;; esac
  done <<< "$targets"
  [ "${#drm_objects[@]}" -gt 0 ] || { echo "no libdrm object targets in $B" >&2; exit 1; }
  sorted_drm=$(printf '%s\n' "${drm_objects[@]}" | LC_ALL=C sort -u)
  mapfile -t drm_objects <<< "$sorted_drm"
  # WHOLE/LIBS contain only the fixed relative paths from mesa-libs.sh.
  # shellcheck disable=SC2086
  ninja -C "$B" $WHOLE $LIBS "${drm_objects[@]}"
  for l in $WHOLE $LIBS "${drm_objects[@]}"; do
    [ -f "$B/$l" ] || { echo "missing $B/$l" >&2; exit 1; }
  done
  # build.sh links from the Mesa build directory. Use only current graph objects,
  # rather than a glob that can include stale objects from an older configuration.
  MALI_EXTRA_LD="-static-libstdc++ -llog -lsync ${drm_objects[*]}" \
     MESA_BUILD=$B MALI_TARGET=a64-bionic "$V/build.sh"
fi
