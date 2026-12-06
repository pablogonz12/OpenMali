#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Hosted Ubuntu amd64 software reference; no OpenMali ICD or devices.
set -euo pipefail
export LC_ALL=C
repo=$(git rev-parse --show-toplevel)
test "$(dpkg --print-architecture)" = amd64

lvp=/usr/lib/x86_64-linux-gnu/libvulkan_lvp.so
test -s "$lvp"
mapfile -t manifests < <(dpkg-query -L mesa-vulkan-drivers | grep -Ex '/usr/share/vulkan/icd\.d/lvp_icd(\.x86_64)?\.json')
test "${#manifests[@]}" = 1
dpkg-query -L mesa-vulkan-drivers | grep -Fx "$lvp"
dpkg-query -W -f='${Package} ${Version}\n' mesa-vulkan-drivers libvulkan-dev

work=$(mktemp -d "${RUNNER_TEMP:-${TMPDIR:-/tmp}}/openmali-rgba8-lvp.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
# Normalize only the library locator from the package's manifest. An absolute
# package library in this one-ICD manifest precludes a default hardware ICD.
python3 -I -B - "${manifests[0]}" "$lvp" "$work/lvp-only.json" <<'PY'
import json
from pathlib import Path
import sys
package, library, output = (Path(s) for s in sys.argv[1:])
manifest = json.loads(package.read_text())
locator = Path(manifest["ICD"]["library_path"])
resolved = library if locator == Path(library.name) else package.parent / locator
if resolved.resolve(strict=True) != library.resolve(strict=True):
    raise SystemExit("unexpected lavapipe ICD library")
manifest["ICD"]["library_path"] = str(library)
output.write_text(json.dumps(manifest) + "\n")
PY

cc -std=gnu11 -O2 -Wall -Wextra -Werror "$repo/vk/tests/t_color_partial_pixels.c" -lvulkan -o "$work/t_color_partial_pixels"
sha256sum "$lvp" "${manifests[0]}" "$work/lvp-only.json" "$work/t_color_partial_pixels" \
   "$repo/vk/shader/quad.vert.spv" "$repo/vk/shader/solid.frag.spv"
timeout --kill-after=5s 10s "$work/t_color_partial_pixels" --oracle-selftest

clean=(env -i PATH=/usr/bin:/bin LC_ALL=C "HOME=$work" "XDG_RUNTIME_DIR=$work"
       "VK_DRIVER_FILES=$work/lvp-only.json" "VK_ICD_FILENAMES=$work/lvp-only.json"
       'VK_LOADER_LAYERS_DISABLE=~all~')
"${clean[@]}" timeout --kill-after=5s 15s vulkaninfo --summary > "$work/driver.txt"
grep -E 'deviceName|deviceType|driverName|driverInfo' "$work/driver.txt"
# Refuse missing evidence, ambiguity, or a non-CPU renderer before drawing.
awk '
   /deviceName[ \t]*=/ { names++; if ($0 ~ /= *llvmpipe([ (]|$)/) software++ }
   /deviceType[ \t]*=/ { types++; if ($0 ~ /PHYSICAL_DEVICE_TYPE_CPU/) cpu++ }
   END { exit !(names == 1 && software == 1 && types == 1 && cpu == 1) }
' "$work/driver.txt"
"${clean[@]}" timeout --kill-after=5s 45s "$work/t_color_partial_pixels" \
   --expect-device llvmpipe --spv-dir "$repo/vk/shader"
