#!/bin/bash
# SPDX-License-Identifier: MIT
# Exercise poly.sh's archive decisions without a Mesa build or compiler.
set -euo pipefail
V=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d)
trap 'rm -rf -- "$T"' EXIT
mkdir -p "$T/vk" "$T/bin" "$T/mesa/src/poly/nir" "$T/host/src/poly/cl" "$T/build-a" "$T/build-b"
cp "$V/poly.sh" "$T/vk/poly.sh"
for s in gs sysvals tess vs; do touch "$T/mesa/src/poly/nir/poly_nir_lower_$s.c"; done
touch "$T/mesa/src/poly/nir/poly_nir_passthrough_gs.c" "$T/mesa/src/poly/nir/poly_nir.h"
touch "$T/mesa/src/poly/geometry.h" "$T/host/src/poly/cl/libpoly.cpp" "$T/host/src/poly/cl/libpoly.h"
touch "$T/host/build.ninja" "$T/build-a/build.ninja" "$T/build-b/build.ninja"
mkdir -p "$T/mesa/src/poly/cl" "$T/host/src/poly/nir"
printf 'initial-cl
' > "$T/mesa/src/poly/cl/geometry.cl"
printf 'initial-cl
' > "$T/host/src/poly/cl/libpoly.cpp"
printf 'initial-cl
' > "$T/host/src/poly/cl/libpoly.h"
cat > "$T/bin/ninja" <<'EOF'
#!/bin/bash
case "$*" in
   '-t commands '*)
      printf '%s\n' "mockcc -I. -DABI_TAG=$(basename "$PWD") -o example.o -c panvk_instance.c" 'mockcc -o target example.o';;
   '-C '*)
      printf 'generate %s
' "$*" >> "$MOCK_LOG"
      [ "${MOCK_GENERATOR_FAIL:-0}" = 0 ] || exit 7
      cp "$MESA_SRC/src/poly/cl/geometry.cl" "$POLY_BUILD/src/poly/cl/libpoly.cpp"
      cp "$MESA_SRC/src/poly/cl/geometry.cl" "$POLY_BUILD/src/poly/cl/libpoly.h"
      touch "$POLY_BUILD/src/poly/nir/liblibpoly_nir.a"
      if [[ -n "${MOCK_JOB:-}" ]]; then
         printf '%s\n' "$MOCK_JOB" > "$POLY_BUILD/src/poly/cl/libpoly.cpp"
         printf '%s\n' "$MOCK_JOB" > "$POLY_BUILD/src/poly/cl/libpoly.h"
         [[ $MOCK_JOB != b ]] || touch "$MOCK_SYNC/b-generated"
      fi;;
   *) exit 2;;
esac
EOF
cat > "$T/bin/mockcc" <<'EOF'
#!/bin/bash
printf 'compile %s\n' "$*" >> "$MOCK_LOG"
# Job A waits at its first compiler invocation until B has either been
# observed waiting for the same lock or actually regenerated the inputs.
if [[ "${MOCK_JOB:-}" == a && ! -e "$MOCK_SYNC/a-ready" ]]; then
   touch "$MOCK_SYNC/a-ready"
   for ((n=0;n<500;n++)); do
      [[ ! -e "$MOCK_SYNC/b-blocked" && ! -e "$MOCK_SYNC/b-generated" ]] || break
      sleep .02
   done
   [[ -e "$MOCK_SYNC/b-blocked" || -e "$MOCK_SYNC/b-generated" ]] || exit 3
fi
args=("$@")
for ((i=0;i<$#;i++)); do
   if [[ ${args[i]} == -o ]]; then
      # Include the transitive header's content in this stand-in object.
      { printf '%s\n' "$*"; cat "$MESA_SRC/src/poly/geometry.h"; cat "$POLY_BUILD/src/poly/cl/libpoly.cpp"; } > "${args[i+1]}"
      exit
   fi
done
exit 2
EOF
cat > "$T/bin/llvm-ar" <<'EOF'
#!/bin/bash
shift
dest="$1"; shift
cat "$@" > "$dest"
EOF
# Observe the real contention without relying on fixed sleeps to order jobs.
cat > "$T/bin/flock" <<'EOF'
#!/bin/bash
if [[ "${MOCK_JOB:-}" == b ]]; then
   "$REAL_FLOCK" -n "$@"
   rc=$?
   [ "$rc" != 0 ] || exit 0
   [ "$rc" = 1 ] || exit "$rc"
   touch "$MOCK_SYNC/b-blocked"
fi
exec "$REAL_FLOCK" "$@"
EOF
chmod +x "$T/bin/"*
export REAL_FLOCK="$(command -v flock)"
export PATH="$T/bin:$PATH" MESA_SRC="$T/mesa" POLY_BUILD="$T/host"
export MOCK_LOG="$T/compiler.log" MESA_BUILD="$T/build-a"
unset MALI_POLY_FORCE POLY_EXTRA_CFLAGS
archive="$T/vk/out/native/poly/libpoly_nir.a"
fail=0
run() {
   local name="$1" expected="$2" before after actual digest
   before=$(grep -c '^compile ' "$MOCK_LOG" 2>/dev/null || true)
   bash "$T/vk/poly.sh" native >/dev/null
   after=$(grep -c '^compile ' "$MOCK_LOG")
   actual=$((after-${before:-0}))
   digest=$(sha256sum "$archive" | cut -d' ' -f1)
   if [ "$expected" != any ] && [ "$actual" != "$expected" ]; then
      echo "FAIL $name: $actual compiles, expected $expected"
      fail=1
   else
      echo "ok $name: $actual compiles"
   fi
   if [[ $name == flags ]] && ! grep -q -- '-DNEW_ABI=1' "$archive"; then echo 'FAIL stale flags'; fail=1; fi
   if [[ $name == build-tree ]] && ! grep -q -- '-DABI_TAG=build-b' "$archive"; then echo 'FAIL stale build tree'; fail=1; fi
   if [[ $name == transitive-header ]] && ! grep -q 'new-header-content' "$archive"; then echo 'FAIL stale header'; fail=1; fi
   if [[ $name == changed-cl ]] && ! grep -q 'new-cl-content' "$archive"; then echo 'FAIL stale generated CL'; fail=1; fi
   if [[ $name == unchanged && $digest != "$initial_digest" ]]; then echo 'FAIL unchanged archive bytes'; fail=1; fi
   if [[ $name == initial ]]; then initial_digest=$digest; fi
}
run initial 6
run unchanged any
export POLY_EXTRA_CFLAGS=-DNEW_ABI=1
run flags 6
export MESA_BUILD="$T/build-b"
run build-tree 6
# Keep these changes within the freshness window of the old archive so the
# old timestamp heuristic must not mistake an older, changed header for a hit.
printf 'new-header-content\n' > "$MESA_SRC/src/poly/geometry.h"
touch -t 200001010000 "$MESA_SRC/src/poly/geometry.h"
run transitive-header 6
# The direct-source case controls for the old timestamp-based positive path.
sleep 1
touch "$MESA_SRC/src/poly/nir/poly_nir_lower_gs.c"
run direct-source 6
# A generated header may exist even when the OpenCL source has changed.
printf 'new-cl-content
' > "$MESA_SRC/src/poly/cl/geometry.cl"
run changed-cl 6
# Missing generated C++ must be recovered even if its header survives.
rm "$POLY_BUILD/src/poly/cl/libpoly.cpp"
if bash "$T/vk/poly.sh" native >/dev/null 2>&1 &&
   grep -q 'new-cl-content' "$POLY_BUILD/src/poly/cl/libpoly.cpp" &&
   grep -q 'new-cl-content' "$archive"; then
   echo 'ok missing generated C++ recovered'
else
   echo 'FAIL missing generated C++ not recovered'; fail=1
fi
# A stale header must not turn a generator failure into a successful build.
# Restore the stand-in for the old-script negative control if it was missing.
cp "$MESA_SRC/src/poly/cl/geometry.cl" "$POLY_BUILD/src/poly/cl/libpoly.cpp"
before=$(grep -c '^compile ' "$MOCK_LOG")
if MOCK_GENERATOR_FAIL=1 bash "$T/vk/poly.sh" native >/dev/null 2>&1; then
   echo 'FAIL generation failure accepted'; fail=1
elif [ "$(grep -c '^compile ' "$MOCK_LOG")" != "$before" ]; then
   echo 'FAIL target compilation after generation failure'; fail=1
else
   echo 'ok generator failure propagated without target compilation'
fi
# Two isolated target worktrees share one host-generation tree. Use
# job-specific generated bytes to detect cross-job input contamination.
lock_case() {
   local name=$1 alternate=$2 sync="$T/sync-$1" pa pb ra=0 rb=0
   local a="$T/lock-$name-a/vk" b="$T/lock-$name-b/vk"
   mkdir -p "$a" "$b" "$sync"
   cp "$V/poly.sh" "$a/poly.sh"
   cp "$V/poly.sh" "$b/poly.sh"
   MOCK_JOB=a MOCK_SYNC="$sync" timeout 15 bash "$a/poly.sh" native >"$sync/a.log" 2>&1 &
   pa=$!
   for ((n=0;n<500;n++)); do
      [[ ! -e "$sync/a-ready" ]] || break
      sleep .02
   done
   if [[ ! -e "$sync/a-ready" ]]; then
      wait "$pa" || true
      echo "FAIL $name: A never reached compilation"; cat "$sync/a.log"; fail=1; return
   fi
   MOCK_JOB=b MOCK_SYNC="$sync" POLY_BUILD="$alternate" timeout 15 bash "$b/poly.sh" native >"$sync/b.log" 2>&1 &
   pb=$!
   wait "$pa" || ra=$?
   wait "$pb" || rb=$?
   if [[ $ra == 0 && $rb == 0 && -e "$sync/b-blocked" ]] &&
      [[ $(grep -xc a "$a/out/native/poly/libpoly_nir.a") == 6 ]] &&
      [[ $(grep -xc b "$b/out/native/poly/libpoly_nir.a") == 6 ]] &&
      ! grep -qx b "$a/out/native/poly/libpoly_nir.a" &&
      ! grep -qx a "$b/out/native/poly/libpoly_nir.a"; then
      echo "ok shared host lock: $name"
   else
      echo "FAIL shared host lock: $name (A=$ra B=$rb)"
      cat "$sync/a.log" "$sync/b.log"; fail=1
   fi
}
ln -s "$POLY_BUILD" "$T/host-alias"
ln -s "$T" "$T/parent-alias"
lock_case same "$POLY_BUILD"
lock_case parent-alias "$T/parent-alias/host"
lock_case direct-alias "$T/host-alias"
lock_case trailing-slash "$POLY_BUILD/"
exit "$fail"
