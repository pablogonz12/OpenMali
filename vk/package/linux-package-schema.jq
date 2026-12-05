# SPDX-License-Identifier: MIT
# Input is the slurped JSON parser output, so trailing JSON cannot override
# the first object or create inconsistent field values in later checks.
def openmali_linux_package($scope; $machine):
  if length != 1 then empty else .[0] end
  | objects
  | select(.kind == "linux-vulkan-icd" and .libc == "glibc"
           and .libraryName == "libvulkan_panfrost.so" and .arch == $machine)
  | select(
      ($scope == "flat" and $machine == "x86_64"
       and .variant == "native" and .testOnly == true)
      or
      ($machine == "aarch64" and .testOnly == false
       and (.variant == "a64-glibc-wsi"
            or ($scope == "flat" and (.variant == "a64-glibc" or .variant == "a64-glibc-wl"))))
      and ($scope == "flat" or $scope == "pair")
    );
