# DXVK vendor boundary

This directory is the source vendor for the DXVK archives linked into
`libwc3gameactivity.so`.  The product never loads a DXVK DLL: the sources are
compiled into static archives and the three copies are symbol-isolated before
the final link.

| Path | Contents |
|---|---|
| `1.10.3/` | DXVK 1.10.3 source at `e4fd5e9` (tag `v1.10.3`) with the old tree's Android/static patches plus the WC3 optional-feature D3D9 patch, low-memory placed and Android present patches |
| `3.1.1/` | DXVK 3.1.1 source at `23b07e9` with the same Android/static patches, the WC3 D3D9 compatibility patch, the Android debug/pacing/present patches and the low-memory placed patch |
| `low-latency/` | `netborg-afps/dxvk-low-latency` at `33ba69f` (tag `low-latency-framepacing-3.1.1`), DXVK 3.1.1 plus the fork's framepacer; carries the same WC3 3.1.1 patch set and `dxvk-low-latency-android.patch` |
| `3.1.1/build-win64-ucrt/` | `compile_commands.json`, Meson-generated headers and `pnp-id-table.c`; the build recipe, not build output |
| `low-latency/build-win64-ucrt/` | the same recipe for the low-latency fork (201 translation units) |
| `1.10.3/build-win64-ucrt/` | the same recipe for the legacy backend |
| `shim/` | the POSIX Win32 surface (`dxvk_shim/*.h` + `dxvk_win32.cpp`) used by all three trees, the shared low-memory window, and the 1.10.3 Vulkan fallback header |
| `patches/` | provenance snapshots of the upstream diffs, both WC3 D3D9 compatibility patches, Android debug/pacing/present patches, both WC3 low-memory placed mapping patches, the ARM64 bit-utility and FNV-1a hash patches, and the low-latency Android adaptation |
| `VENDOR_COMMIT` | exact upstream and submodule revisions |

The source trees are snapshots of the working trees used by the old build, so
the patch files are **not applied again** at build time.  They exist so the
vendor delta can be reviewed against upstream.  `tools/android/build_dxvk.ps1`
checks the compatibility markers before compiling.

Build:

```powershell
powershell -File tools\android\build_dxvk.ps1 -Variant debug
```

The script compiles all translation units from `compile_commands.json` with the
NDK clang, links the Win32 shim into the 1.10.3 archive, and runs
`tools/lift/csrc_local/dxvk_isolate_archive_elf.c` to produce
`build/android/dxvk/<variant>/libdxvk{1,3,ll}_iso.a`.  Every compiler
invocation goes through ccache.  `build_app.ps1` runs this script before CMake.

### Codegen policy

The replayed Meson recipe is the upstream Windows debug recipe, so the Android
build appends its own codegen policy after it.  The project floor is `-O2`:
every renderer tree (`1.10.3`, `3.1.1`, `low-latency`) is compiled at `-O2` in
all stages and variants, and levels below `-O2` are rejected by
`build_dxvk.sh`/`.ps1` and by `dxvk_android_probe`.  `--opt-stage 0..3` remains
accepted for command-line compatibility and selects the same `-O2` policy for
all three trees:

| Stage | `1.10.3` | `3.1.1` | `low-latency` |
|---|---|---|---|
| `0` (default) | `-O2` | `-O2` | `-O2` |
| `1` | `-O2` | `-O2` | `-O2` |
| `2` | `-O2` | `-O2` | `-O2` |
| `3` | `-O2` | `-O2` | `-O2` |

`-O2` is used for both `release` and `debug`.  It used to be `-O3` for
`release`; every `-O3` DXVK build so far killed the product during startup
(`EXIT_SELF 139` at the first frames), and the PGO profile is trained and
consumed at `-O2`, so the release level was lowered to the profile level rather
than to a level that still has to be bisected.  A `-O3` build now prints a
warning and remains available only for an explicit A/B run.  `--opt-level
O2|O3` forces all three trees; the per-tree spelling `--opt-level
1=O2,3=O2,ll=O3` raises selected renderers without lowering the others.
Both exist for A/B and profiling runs only, never as an implicit product
default.

The pipeline has two orthogonal codegen axes on top of the level: profile-guided
codegen and per-tree LTO.  Profile-guided codegen is a compile-time flag pair:

| `--pgo` | flags appended per tree | used by |
|---|---|---|
| `off` (default) | none | product baseline |
| `generate` | `-fprofile-generate` + `-fprofile-update=atomic` (`-fprofile-instr-generate` for `--pgo-kind instr`) | training build |
| `use` | `-fprofile-use=<hash-named .profdata>` | product with renderer profile |

`--lto off|thin|full` (default `off`, trees `--lto-trees all`) cannot be a plain
`-flto` on the translation units: symbol isolation renames every global through
`llvm-objcopy`, and objcopy only reads native ELF, not LLVM bitcode.  The selected
trees are therefore compiled to bitcode, merged into one native object by
`ld.lld -r --lto-O2` — that merge is where the inlining happens — and only the
merged object is isolated and archived.  LTO stays inside one tree; linking the
two versions together would defeat the version prefix invariant.  The merge
rejects a non-ELF result, so a bitcode object can never reach isolation.  The
merged object then loses its `SHT_LLVM_ADDRSIG` section: `llvm-objcopy` cannot
remap that section's symbol indices when it applies the version prefix, and the
resulting `sh_link=0` is a fatal error for `--icf=safe` at the product link.
Without addrsig the renderer symbols are simply treated as address-significant,
which is the conservative side of safe ICF.

`--pgo-trees 1,3,ll` (default `all`) selects which trees are instrumented, so a
renderer can be trained without moving the others.  The kind must match the
rest of the product, because one process writes one `.profraw` set through the
LLVM profile runtime and `llvm-profdata` does not merge IRPGO with front-end
profiles.

Every stage and both variants use the `-O2` policy floor.  Both orchestrators
forward `--dxvk-opt-stage` /
`-DxvkOptStage` and `--dxvk-opt-level` / `-DxvkOptLevel`, and the environment
variables `WC3_DXVK_OPT_STAGE`/`WC3_DXVK_OPT_LEVEL` set the same values.
`WC3_DXVK_PGO`, `WC3_DXVK_PGO_PROFILE`, `WC3_DXVK_PGO_PROFILE_1/_3/_LL`,
`WC3_DXVK_PGO_KIND` and `WC3_DXVK_PGO_TREES` set the profile axis and
`WC3_DXVK_LTO`/`WC3_DXVK_LTO_TREES` set the LTO axis.  `build_dxvk.sh` itself
defaults to PGO off and LTO off, so a standalone recompute stays the baseline.
The orchestrator makes the choice for the product variant: `build_app.sh`
`release` and `perf` default to PGO `use` with the checked-in split profiles
(`build/pgo/wc3-dxvk1.profdata` for 1.10.3, `build/pgo/wc3-dxvkll.profdata`
for 3.1.1 and low-latency) and ThinLTO on all three trees; `debug` keeps PGO
off and LTO off at `-O2`.  An explicit `WC3_DXVK_PGO=off` or
`WC3_DXVK_LTO=off` overrides the release default for an A/B run.
`--pgo-profile` accepts a per-tree list
(`1=FILE,3=FILE,ll=FILE`); the per-tree environment variables build that list.
Profiles from different DXVK trees must never be merged into one file: 1.10.3
and the 3.x trees have different sources, so their front-end records do not
match and a merged profile carries two `ProfileSummary` blocks that skew
hotness for both.  `build_dxvk.sh` rejects a shared profile across the 1.10.3
and 3.x boundary.  Current profiles: `build/pgo/wc3-dxvk1.profdata` (1.10.3)
and `build/pgo/wc3-dxvkll.profdata` (3.1.1 + low-latency).

The object cache is shared across variants and stages, so the codegen policy is
part of a per-subproject stamp (`build/android/dxvk/obj/<tree>/build-flags.txt`):
a stage change invalidates only the tree it opens, not all three.  The stamp
covers every input that changes the object file — optimization level, PGO mode
and profile hash, TLS model, API level, NDK root, the two WC3 build tools that
assemble the command line (`dxvk_android_probe.c`,
`dxvk_isolate_archive_elf.c`) and the replayed `compile_commands.json` of that
tree — so a toolchain or policy change cannot reuse a stale object.  A source or header newer than the stamp forces a full
rebuild of that tree: the probe's `--stale-only` only compares a translation
unit with its own object and would keep a stale object after a header-only
change.  The Win32 shim has its own stamp (`dxvk_win32.build-flags.txt`) with
the API level, NDK root, TLS model and the shim/`wc3_lowmem.h` hashes.

## WC3 D3D9 compatibility patch

`patches/dxvk-3.1.1-wc3-d3d9.patch` makes `storageBuffer8BitAccess` and
extension-provided required features non-fatal for this D3D9-only archive when
the settings host forces 3.1.1 (`WC3_DXVK_VERSION=3`); the low-latency fork
applies the same relaxation for `WC3_DXVK_VERSION=ll`.  D3D9 never creates
8-bit storage buffers; Turnip on Adreno 7xx reports every other required
feature but reports this one false, so stock DXVK 3.1.1 rejects the adapter
before D3D9 can start.  Android's system Adreno 0.786 driver also reports
Vulkan 1.3 without maintenance6, so the patch falls back from
`vkCmdBindDescriptorSets2KHR` and `vkCmdPushConstants2KHR` to the core Vulkan
entry points.  The core descriptor-set call needs an explicit
graphics/compute bind point; the fallback splits a stage mask that covers both.
The forced mode also falls back from maintenance5 index-buffer binding,
depth-clip state and load-store-op-none attachment operations.  Android's
Adreno 0.786 driver advertises maintenance5, but the observed FF pipeline
failure is consistent with the pNext shader-module path, so the D3D9 archive
creates explicit `VkShaderModule` objects by default.  That is the path DXVK
1.10.3 uses successfully on the same device; the low-memory placed mapping and
descriptor paths are unchanged.  Core Vulkan 1.3 features, a graphics queue, the
push-constant limit and `VK_KHR_swapchain` remain mandatory: without them
there is no working device or presentation surface.
`dxvk.ignoreMissingExtensions` can enable the feature relaxation for a
diagnostic run; the forced choice always wins.  Set
`dxvk.useShaderModules = false` to restore the maintenance5 pNext path.
DXVK 1.10.3 does not require either capability.

`patches/dxvk-3.1.1-android-debug.patch` records the Android runtime fixes:
failed `Singleton` construction stays retryable instead of leaving a live use
count with a null object, the D3D9 interface throws on a null instance instead
of dereferencing it, and the Android build writes DXVK logs to stderr even
though the reused Windows compile flags define `_WIN32`.  The app redirects
stderr to `run.txt`.

Do not weaken the features in a shared D3D11/D3D12 build.  If the archive is
ever reused outside the D3D9 frontend, revisit this patch rather than keeping
the requirements disabled by default.

### DXVK 1.10.3 optional features

`patches/dxvk-1.10.3-wc3-d3d9.patch` is the 1.10.3 counterpart.  DXVK 1.10.3
forces `fillModeNonSolid`, `multiViewport`, `textureCompressionBC`,
`shaderClipDistance`, `shaderCullDistance` and several other flags in
`D3D9DeviceEx::GetDeviceFeatures()`.  Mali-G57 MC2 (driver 32.1.0, Vulkan
1.1.177) reports the first five false, so `vkCreateDevice` returned
`VK_ERROR_FEATURE_NOT_PRESENT` before D3D9 could create a swap chain.  The
patch copies every flag from adapter support and gates the dependent paths;
missing capabilities are reported through `GetDeviceCaps`, and the D3D9 API
returns the failures real hardware without those capabilities would.  1.10.3
is the only usable backend on this device because 3.1.1 requires Vulkan 1.3.
`docs/GRAPHICS_DECISION.md` owns the backend decision.

The 1.10.3 tree also filters vertex-declaration attributes that the vertex
shader does not read when the declaration exceeds the physical device's
`maxVertexInputAttributes` (`patches/dxvk-1.10.3-vertex-input-limit.patch`).
Maleoon 910 reports a limit of 16 and rejected an 18-attribute declaration
with `VK_ERROR_OUT_OF_HOST_MEMORY`; DXVK 3.1.1 already performed this filter.
Bindings, strides, offsets and divisors are unchanged, and a shader that
genuinely reads more attributes than the device supports keeps the original
layout and fails as before.

## Low-latency fork

`low-latency/` is the `netborg-afps/dxvk-low-latency` fork at tag
`low-latency-framepacing-3.1.1` (commit `33ba69f`).  It keeps the 3.1.1 D3D9
frontend and adds the fork's framepacer.  The tree carries the same WC3 patch
set as `3.1.1/`, plus `patches/dxvk-low-latency-android.patch`, which routes
the fork's new `sync_signal.h` and `sync_atomic_signal.h` to the POSIX
futex/std path on Android and makes the forced-compatibility option accept
`"ll"` as well as `"3"`.  It also keeps the frame worker draining its queue
when `VK_KHR_present_wait` is absent; otherwise the 32-entry queue fills and
the CS thread stalls after 32 presents.

The launcher writes `WC3_DXVK_VERSION=ll`.  The isolated archive is
`libdxvkll_iso.a` with the `wc3_dxvkll_` symbol prefix and the
`wc3_dxvkll_Direct3DCreate9` entry point.  The fork's default frame pacing is
`LOW_LATENCY`; `DXVK_FRAME_PACE=low-latency-vrr` is available as an override.
A forced low-latency failure does not fall back to 3.1.1 or 1.10.3: the
selection is an explicit compatibility choice and a silent backend swap would
hide it.

## ARM64 bit utilities

`patches/dxvk-3.1.1-arm64-bit-util.patch` (replayed on low-latency) and
`patches/dxvk-1.10.3-arm64-bit-util.patch` carry upstream commit `3d584633`
("Add ARM64 NEON support for bit utilities in util_bit.h").  The 3.1.1 and
low-latency trees use NEON for `bclear`, `bcmpeq` and `bcndcpy`; 1.10.3 only
has `bcmpeq`, so its snapshot is the same comparison path.  `bcmpeq` compares
the same bytes as the previous `memcmp`/`_mm_cmpeq_epi8` implementation, and
`bclear` still zeroes any trailing bytes with `std::memset` when the size is
not a multiple of 64.  The build scripts pin the `DXVK_ARCH_ARM64_NEON` and
`vmaxvq_u32` markers.

## FNV-1a hash tail

`patches/dxvk-3.1.1-fnv1a-hash.patch` (replayed on low-latency) replaces the
little-endian `fnv1a_hash` block and tail byte assembly in `util_bit.h` with a
`std::memcpy` block load and a bounded `switch` for the 1..7 byte tail.  The
previous `idx % 8` tail loop was auto-vectorized by clang into a 96-byte stack
frame with spilled NEON registers.  The result is bit-identical; big-endian
builds keep the original loop.  The build scripts pin the
`__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__` and `switch (size - idx)` markers.
The microbenchmark and `report-only` caveat are in
`../../docs/research/FNV1A_HASH_OPT_2026-12-17.md`.

## WC3 low-memory placed mapping

`patches/dxvk-3.1.1-lowmem-placed.patch` (used by both 3.1.1 and low-latency)
and `patches/dxvk-1.10.3-lowmem-placed.patch` make all three trees place
host-visible memory below 4 GB when the physical device supports
`VK_KHR_map_memory2` and `VK_EXT_map_memory_placed`.  The thin D3D9 bridge
then hands the native pointer straight to the 32-bit guest, so `Lock`/`Unlock`
no longer copy through a low shadow buffer.  The feature is controlled by
`dxvk.lowMemoryPlaced` (default `true`) and falls back to the ordinary
`vkMapMemory` on any refusal.

The address window and the `MAP_FIXED_NOREPLACE` probe live in project code,
not in the DXVK diff: `shim/wc3_lowmem.h` and
`shim/dxvk_win32.cpp::wc3_lowmem_acquire()`.  The thin D3D9 staging arena
keeps the same window in its `g_keep` table, so it cannot take the low holes
before a placed mapping.  3.1.1 caps mapped chunks at 64 MB to fit the holes
left by ART; 1.10.3 already picks 64 MB for host-visible memory on a 64-bit
host.  The shim object is linked once, unprefixed, into the 1.10.3 archive and
is shared by the 3.1.1 archive at final link.

DXVK 1.10.3 bundles Vulkan 1.3.217 headers, which predate both extensions.
`shim/wc3_vulkan_lowmem.h` defines only the structures and the
`vkMapMemory2KHR` typedef the 1.10.3 path needs; `vulkan_loader.h` includes it
after `<vulkan/vulkan.h>`.  The 3.1.1 tree has current headers and never
includes that file.  1.10.3 remains the fallback for old Turnip drivers, but
the placed path is present and uses the same kill switch.  The WC3-specific
rationale and the measurement plan are in `docs/THIN_D3D9_COPY_PLAN.md`.

## Licence

DXVK is zlib/libpng.  The upstream `LICENSE` is present in all three source
trees; the APK must keep the corresponding third-party notice.  The shim is
project code and has no separate third-party licence.
