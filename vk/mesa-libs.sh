# SPDX-License-Identifier: MIT
# Required Mesa archives shared by the ICD link and the Bionic prerequisite build.
# Paths are relative to the configured Mesa build directory. Optional WSI/x86
# archives are added by build.sh after sourcing this list.
WHOLE="src/vulkan/runtime/libvulkan_lite_runtime.a src/vulkan/runtime/libvulkan_runtime.a
       src/vulkan/runtime/libvulkan_instance.a src/vulkan/wsi/libvulkan_wsi.a"
# M5/M6: pan_format tables, panfrost compiler (Valhall) and what they pull in (no PanVK object).
PANLIBS="src/panfrost/compiler/libpanfrost_compiler.a src/panfrost/compiler/midgard/libpanfrost_midgard.a
      src/panfrost/compiler/midgard/libpanfrost_midgard_disasm.a src/panfrost/compiler/bifrost/libpanfrost_bifrost.a
      src/panfrost/compiler/bifrost/libpanfrost_bifrost_disasm.a src/panfrost/compiler/bifrost/valhall/libpanfrost_valhall_disasm.a
      src/panfrost/model/libpanfrost_model_lib.a src/panfrost/lib/libpanfrost_lib.a
      src/panfrost/lib/libpan-format-v10.a src/panfrost/lib/libpan-format-v11.a src/panfrost/lib/libpan-format-v13.a
      src/panfrost/lib/libpan-arch-v10.a src/panfrost/lib/libpan-arch-v11.a src/panfrost/lib/libpan-arch-v13.a src/panfrost/lib/kmod/libpankmod_lib.a src/panfrost/genxml/libpanfrost_decode.a
      src/panfrost/genxml/libpandecode-arch-v10.a src/panfrost/genxml/libpandecode-arch-v11.a src/panfrost/genxml/libpandecode-arch-v13.a"
LIBS="$PANLIBS src/vulkan/util/libvulkan_util.a src/compiler/nir/libnir.a src/compiler/libcompiler.a
      src/compiler/spirv/libvtn.a src/util/libmesa_util.a src/util/libmesa_util_simd.a
      src/util/blake3/libblake3.a src/c11/impl/libmesa_util_c11.a src/util/libxmlconfig.a"
