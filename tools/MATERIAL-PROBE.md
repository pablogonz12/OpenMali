# Standalone material pixel probe (issue #454)

This host-side packaging recipe pins the diagnostic source and shaders to
draft #463 (including #462), and the embedded shader generator to draft
#460. It does not merge those PRs, change driver capabilities, or contact a
device. Fetch their branches first if the pinned objects are absent. They
must remain available in the local Git object database.

Use glibc GCC or a glibc cross compiler, Python 3, SPIRV-Tools, and Vulkan
headers. The output directory must exist and the output file must not.

```sh
mkdir -p probe-out
tools/build-material-probe.sh third_party/mesa/include probe-out/material-native
CC=/path/to/aarch64-glibc-cc tools/build-material-probe.sh \
  third_party/mesa/include probe-out/material-aarch64
readelf -h probe-out/material-aarch64
sha256sum probe-out/material-aarch64
```

Run the two independent cases against the intended native ICD:

```sh
probe-out/material-native --direct /path/to/icd.so --only material_ubo --spv-dir @embedded
probe-out/material-native --direct /path/to/icd.so --only material_ubo_template --spv-dir @embedded
```

Each must report the expected device, four iterations, ok:true and pass:true.
A fake backend submission is not a pixel pass. For a phone, use the owner
worker and its approved guarded single-file diagnostic path only. Verify the
AArch64 ELF and both artifact hashes before any session, record each result
and verify restoration; stop on refusal. Never contact an owner-held phone.
The two cases test shader consumption, not the original material writer,
Megabonk correctness or presentation rate.
