# Standalone material pixel probe (issue #454)

This host-side packaging recipe pins the diagnostic source and shaders to
draft #463 (including #462), and the embedded shader generator to draft
#460. The original mode remains pinned to commit 300ee383. Optional
`--sparse` mode pins commit 3a02f78a, with the sparse-binding fragment oracle. Neither mode merges those PRs,
changes driver capabilities, or contacts a device. Fetch their branches first if the pinned objects are absent. They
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

For the sparse-binding regression (#457), build a separate executable:

```sh
tools/build-material-probe.sh --sparse third_party/mesa/include probe-out/sparse-native
CC=/path/to/aarch64-glibc-cc tools/build-material-probe.sh --sparse \
  third_party/mesa/include probe-out/sparse-aarch64
probe-out/sparse-native --direct /path/to/icd.so --only material_sparse --spv-dir @embedded
probe-out/sparse-native --direct /path/to/icd.so --only material_sparse_template --spv-dir @embedded
```

The sparse cases first verify a defined blue control, then verify both
halves of four frames. In a controlled baseline/candidate comparison, a
baseline failure is evidence of the specific bug only if the spill
assertion reports blue after the first binding and initial control pass.
Other failures are not accepted as reproduction. The candidate must
pass both selectors. Each probe embeds only the shaders for its mode;
the two modes are not interchangeable.

Each must report the expected device, four iterations, ok:true and pass:true.
A fake backend submission is not a pixel pass. For a phone, use the owner
worker and its approved guarded single-file diagnostic path only. Verify the
AArch64 ELF and both artifact hashes before any session, record each result
and verify restoration; stop on refusal. Never contact an owner-held phone.
These cases test shader consumption, not the original material writer,
Megabonk correctness or presentation rate.
