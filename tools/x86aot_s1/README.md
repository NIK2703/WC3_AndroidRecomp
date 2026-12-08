# x86aot_s1 artifact/link slice

Development-side artifact and link tooling moved from the separate
`x86toARM64_static recompiler` tree into the main WC3 tree on 2026-12-06.

This directory is self-contained Python tooling. It is not part of the Android
product build and is not wired into CMake, Gradle, or the canonical C++ test
suite.

## Files

| File | Purpose |
|---|---|
| `unit_object.py` | schema-1 Unit-object codec/validator, AArch64 ET_REL `.text` parser, pc-map fragment checks |
| `link_manifest.py` | schema-1 unit link manifest validation and lld link driver; single- and multi-unit modes |
| `module_manifest.py` | schema-1 CBOR module-manifest codec/validator and artifact hash checks |
| `module_link.py` | development module assembler: module-relative pc-map, `PC_NONE` gaps, unit slices, canonical `manifest.cbor` |
| `module_cache.py` | development cache publisher/validator: atomic directory, `units.idx`, `COMPLETE`, hash and pc-map checks, module text slices |
| `slice_table.py` | import-free integer slice: text `--program`, direct-closure guards, `<name>.s`, `<name>_table.c` (`wc3_a64_slice_install`), hashed manifest |
| `object_link_smoke.py` | eight-fixture object/link smoke; requires the x86 emitter binary and NDK, and accepts a prebuilt helper object |
| `bin_out_resolve_diff.py` | raw `--bin-out` helper used by `object_link_smoke.py` |
| `a64_module_table.c` | C tool: closed-corpus entry generation, `stubs` extraction, code-span detection, coverage gate and `a64_modules.c`/JSON table |
| `module_table.py` | Python replacement for the corpus path: same coverage gate, records the emitter flag profile, and an emitter cache hit is impossible when the profile changes |
| `emit_corpus.ps1` | driver for one full corpus emission: profile, closure union with a reference corpus, module table and the verified split |
| `a64_emit_cache.c` | C tool: content-addressed cache for one emitter invocation (miss emits and stores, hit restores outputs without running the emitter) |
| `a64_split_asm.c` | C tool: byte-preserving split of one emitted `.s` at whole-function boundaries, plus `verify` of the reconstruction |

## Run

The module assembler and manifest/Unit codecs are standalone:

```powershell
python tools/x86aot_s1/module_link.py --self-test
python tools/x86aot_s1/module_manifest.py --self-test
python tools/x86aot_s1/unit_object.py --self-test
python tools/x86aot_s1/module_cache.py self-test
```

The cache tool also has explicit publish/check commands:

```powershell
python tools/x86aot_s1/module_cache.py publish `
  --config path/to/module_config.json --cache path/to/cache
python tools/x86aot_s1/module_cache.py check `
  --cache path/to/cache/<module-key>
python tools/x86aot_s1/module_cache.py list `
  --cache-root path/to/cache [--strict]
python tools/x86aot_s1/module_cache.py units `
  --cache path/to/cache/<module-key> [--guest-offset 0x1000]
python tools/x86aot_s1/module_cache.py pc `
  --cache path/to/cache/<module-key> --host-offset 0x0
python tools/x86aot_s1/module_cache.py guest `
  --cache path/to/cache/<module-key> --guest-offset 0x1000
python tools/x86aot_s1/module_cache.py entry `
  --cache path/to/cache/<module-key> [--unit-key <hex>] [--require-single]
```

`object_link_smoke.py` needs the x86 recompiler emitter and a real
`segment_adjust` helper. In the main tree both can come from an existing x86
build without rebuilding anything:

```powershell
python tools/x86aot_s1/object_link_smoke.py `
  --emitter <x86-tree>/build/ci_local/src/x86aot_s1emit.exe `
  --helper-object <x86-tree>/build/object_link_smoke_module_2026-12-06_132352/segment_adjust.o `
  --emitter-manifest `
  --work-dir build/x86aot_s1_object_link_smoke_e2e_2026-12-06
```

`--helper-object` validates the helper as an AArch64 ET_REL with a single
executable `.text` before linking. `--emitter-manifest` requires an emitter
built with `--manifest-out`; the rebuilt emitter from the x86 tree supports it,
and the eight-fixture run passed with the emitter sidecar matching the
object-derived manifest byte for byte. The same run publishes the generated
`module_config.json` into a temporary cache root and validates the cache scan,
entry candidate and host/guest lookups. Evidence:
`build/x86aot_s1_object_link_smoke_e2e_2026-12-06.log`. The Python self-tests
above do not use Unicorn or execute guest code.

## Emission profile

`module_table.py` picks the emitter flag set from `--emit-profile` and records
both the name and the exact flags in the manifest (`emit_profile`,
`emit_args`). Two tables with the same schema are not interchangeable when the
flags differ, so a consumer can tell from the manifest which one it has.

| Profile | Flags | What changes |
|---|---|---|
| `stack` (default) | `--elide-unused-frame` | every SSA value owns a host frame slot and is reloaded at each use; this is the profile the shipped corpus was emitted with |
| `peephole` | `+ --dce --coalesce --fold-immediates --fold-addresses --layout-blocks` | local rewrites only; a value still lives in a slot |
| `optimized` | `+ --regalloc-linear --elide-flags --fuse-logic-flags` | block-local linear register allocation replaces most slot traffic, and provably dead flags are not materialised |

`--emit-arg` still appends one-off flags on top of the profile. The default is
`stack` so an existing command line keeps producing the same bytes.

The `optimized` set is the canonical profile measured in the x86 tree
(`docs/IMPLEMENTATION_STATUS.md`, S1.41 and the density slices): the four
frozen roots shrink from 816/1488/768/576 bytes to 448/816/448/416 with the
same 16 binary and assembly hashes accepted, the full `xra_tests` suite passes,
and the per-instruction differentials run every profile. Because the cache key
includes the command line after `--`, switching profile is a full re-emit, not
a cache hit.

Measure on the corpus before trusting a number: emit one hot module both ways
and compare `wc3_a64` symbol sizes, since the share of slot traffic, not the
flag list, decides the gain for a given function.

The gap is structural, not a flag that was left out. `regalloc_supports_op`
does not accept a call and `emit_function_text` disables the profile for a
whole function that contains one (`!has_call_transfer`) or touches XMM
(`function_uses_xmm`), so only leaf blocks without FP or wide multiply/divide
are allocated. On `Mssfast_a35` that is 16.9% of the functions and 3.6% of the
instructions; the measured corpus gain is 2.5–3.3% of the instructions on
`war3`, `Storm_a35` and `Mss32_a35` and 5.8% on `ijl15`. The rest of the 45%
seen on the frozen roots needs a call-aware allocator in the x86 tree.

## Closure union

`--union-with NAME=PATH` adds every function symbol of a reference emission
that the current seed set does not declare as an extra entry. The closure
follows call sites and relocation-like references; a VA the guest reaches only
through a data table is invisible to that scan, and dropping it turns a working
indirect transfer into an unknown dispatch target. The emitter at HEAD drops 48
such entries that the shipped corpus carried (`war3` 5 import trampolines with
absolute pointers into the image, plus spurious mid-instruction starts in
`game`, `Storm_a35` and `ijl15`), so the product emission passes the shipped
corpus as the reference.

The union changes only the seed set: the extra VAs are lifted by the same
emitter with the same flags, so the corpus stays one emission.

## Corpus emission driver

`tools/x86aot_s1/emit_corpus.ps1` runs the step end to end: it emits all eight
guest images with the requested profile, applies the closure union, writes the
module table and its manifest, splits the 1 GiB game module at whole-function
boundaries, verifies the reconstruction, and writes `build-args.txt` with the
`-DWC3_A64_MODULE_TABLE`/`-DWC3_A64_MODULE_ASM` values the product configure
takes.

```powershell
.\tools\x86aot_s1\emit_corpus.ps1                      # optimized profile
.\tools\x86aot_s1\emit_corpus.ps1 -Profile stack       # the shipped flag set
.\tools\x86aot_s1\emit_corpus.ps1 -UnionWith ''        # bare closure, no union
```

With `-Profile stack` the output is byte-identical to the shipped corpus on a
module whose closure did not change (`Mssfast_a35`, SHA-256 `8930AE62…`, the
value `reemit.log` recorded); the modules listed above differ only by the
union entries.

## Emission cache


`a64_emit_cache.c` wraps one `x86aot_s1emit` call. The key is SHA-256 over a
schema tag, the emitter binary hash, the full command line after `--`, and the
hash plus size of every `--input` file. A hit copies the stored outputs to
`--out`/`--extra` without starting the emitter; a miss runs the command and
publishes `<cache>/<key>/` with `COMPLETE` only after exit 0 and all declared
outputs exist. Because the emitter binary is part of the key, any code
generator change invalidates every module, while runtime, app, docs and test
changes still hit.

```powershell
cc -c -O2 -I tools/lift/csrc_local -o build/tmp/a64_emit_cache.o tools/x86aot_s1/a64_emit_cache.c
cc -c -O2 -o build/tmp/sha256.o tools/lift/csrc_local/sha256.c
cc -o build/tmp/a64_emit_cache.exe build/tmp/a64_emit_cache.o build/tmp/sha256.o

build/tmp/a64_emit_cache.exe emit --cache-dir build/a64-cache `
  --out build/a64-full/asm/<module>.s `
  --extra build/a64-full/asm/<module>.entry.txt `
  --input <image> --input <seeds> --input <ref> ... -- `
  x86aot_s1emit --image <image> --va <base> --size <n> --program `
  --runtime-dispatch --elide-unused-frame --entry-file <seeds> `
  --refs-image <ref> ... --threads 0 --entries-out <entry> --out <module>.s
```

Outputs are copied, never hard-linked: a later direct emitter run on the same
path truncates the inode and would corrupt the store.

## Assembly split

`a64_split_asm.c` cuts one emitted module into several translation units
without touching the code. It only breaks in front of a
`    .global L_<VA>` line, repeats the file header (comments, `.text`,
`.p2align 2`) in every part, and never splits a function, so a part can exceed
`--max-bytes` by the size of its last function. `verify` re-reads the parts in
list order and proves that they are byte identical to the input and cover it
completely.

```powershell
cc -c -O2 -I tools/lift/csrc_local -o build/tmp/a64_split_asm.o tools/x86aot_s1/a64_split_asm.c
cc -o build/tmp/a64_split_asm.exe build/tmp/a64_split_asm.o build/tmp/sha256.o

build/tmp/a64_split_asm.exe split --in build/a64-full/asm/game.s `
  --out-dir build/a64-full/asm/split --base game --max-bytes 125829120 `
  --manifest build/a64-full/asm/split/game.json `
  --list build/a64-full/asm/split/game.parts.txt
build/tmp/a64_split_asm.exe verify --in build/a64-full/asm/game.s `
  --list build/a64-full/asm/split/game.parts.txt
```

Why it exists: `game.s` is 1 053 894 757 bytes with 253 052 functions, and the
NDK clang integrated assembler runs out of memory on it (about 9 GiB of private
set before the failure). Nine parts of 126 MB each assemble in 44.9 s with a
0.47 GiB peak and a 25.1 MB object, and ninja assembles them in parallel.
`build_app.ps1` picks the part list up automatically when it exists and falls
back to the single `game.s` otherwise.

The invariant is checked on objects, not only on text: for `ver` the `.text` of
the objects built from the parts, concatenated, equals the `.text` of the object
built from the whole file (`sha256 E5F4AD25…`, 270 764 bytes, 332 symbols).

## Integer slice table

`slice_table.py` is the small product-facing path for one import-free integer
closure. It runs the text `--program` backend on the licensed `war3.exe`,
rejects imports, the unfixed `uxtw` slot load, x87/SSE, indirect `br`/`blr`
and direct calls outside the emitted set, then writes:

* `<name>.s` - the closed A64 closure;
* `<name>_table.c` - a strong `wc3_a64_slice_install()` table consumed by
  `runtime/guest/a64_bridge.c` and the product dispatcher;
* `<name>_manifest.json` - region, symbols, `emit_args` and SHA-256 of the
  image, emitter, closure and table.

```powershell
python tools/x86aot_s1/slice_table.py `
  --image "<licensed>/war3.exe" --emit <x86-tree>/build/ci_local/src/x86aot_s1emit.exe `
  --entry 0x4146B0:3 --entry 0x4146D0:0x11 `
  --out-dir build/a64_emit/generated --name war3_pair
```

A wider real closure, with a stack frame, `[ebp+8]`, `ret 4` and two
direct calls:

```powershell
python tools/x86aot_s1/slice_table.py `
  --image "<licensed>/war3.exe" --emit <x86-tree>/build/ci_local/src/x86aot_s1emit.exe `
  --entry 0x40C050:0xE --entry 0x40C240:0x3E `
  --out-dir build/a64_emit/getbyte --name war3_getbyte
```

`--emit-arg` forwards one extra emitter flag (repeatable) and records it in
the manifest; the generator keeps ownership of `--image`, `--va`, `--size`,
`--program`, `--entry`, `--out` and `--machine`. For example,
`--emit-arg=--elide-unused-frame` runs the opt-in frame pass. On the getbyte
slice it is neutral (193 instructions, zero changed lines); on the
`0x4146D0 -> 0x4146B0` pair it removes the unused 48-byte host frame
(55 -> 53 instructions), and both T1 entry paths stay green on MARBLE.

T1 on MARBLE: `tests/a64_guest_war3_pair.c` and
`tests/a64_guest_war3_getbyte.c` enter through `wc3_a64_call_guest`;
`tests/a64_guest_war3_generated.c` and
`tests/a64_guest_war3_getbyte_generated.c` install the strong table and
run through `wc3_a64_dispatch_step`.

The wider nine-function integer closure adds three getbyte bodies, the
`0x40C070` frame leaf, one dword and two word loads, and the
`0x40C240 -> 0x40C050` caller. Generate it with the nine `--entry`
arguments shown in `tests/a64_guest_war3_wide.c`; that test installs the
strong table, checks all nine VAs through `wc3_a64_dispatch_step`, and
covers the high-byte-preserving getbyte return, `ret`, `ret 4`, the frame
argument, and zero-extending loads. T1 on MARBLE: ok.

Differential evidence: `tests/a64_guest_war3_wide_diff.c` uses the reference
lifter (`tools/lift/lift_one.py`) with `tests/a64_guest_war3_wide.catalog` to
generate C bodies for all nine VAs. It
runs each C body and the product-prefixed A64 table on an identical guest
image and compares all GPRs, the six modelled flags, and the object, stack and
out bytes. The older corpus `seed.c` has only three of these VAs and lifts them
with flagless `inc32()`/`add32()`, which is why this test uses the reference
lifter output. T1 on MARBLE: ok.

The generated table is not a module loader and does not replace the
Unit/ModuleDesc/cache ABI above. `runtime/boot/dispatch_boot.c` installs it
through the weak `wc3_a64_slice_install()` and runs a registered VA before
`find_lifted()`. The `.s` and `_table.c` are build outputs of the user's
licensed image and are not committed.

`tools/android/gen_a64_slice.py` runs the generator, assembles the `.s`,
compiles the table with the product compiler and writes a CMake fragment.
`tools/android/build_app_a64_slice.ps1` is the opt-in product wrapper: it
runs the helper, copies the host emitter to a space-free path (because
`build_app.ps1` splits `-CMakeArgs` on whitespace), and forwards the three
definitions through the existing `-CMakeArgs`. It does not modify
`build_app.ps1`; `-GenerateOnly` stops after the objects and `-DryRun` prints
the commands. `-EmitArg` forwards one emitter flag, for example
`--elide-unused-frame`, through the helper and into the manifest.
The product corpus already defines every guest VA as a strong C function, so
the wrapper passes `--symbol-prefix wc3_a64_` by default: the helper renames
every `L_XXXXXXXX` in both generated objects, and the table dispatches those
bodies while the C corpus keeps its canonical names for direct calls. Pass
`-SymbolPrefix ''` only for a standalone slice test that links without the
corpus.
`cmake/Wc3X86Aot.cmake` consumes
`-DWC3_A64_SLICE_OBJECTS=<obj1>;<obj2>` and links the two objects directly
into `wc3gameactivity` (or `wc3_headless` when that target exists); without
the variable the product link graph is unchanged. `-Clang` can be the NDK
`clang.exe`: the wrapper appends its directory to `PATH` and passes the leaf
name to ccache, because the MSYS2 ccache rejects an absolute Windows compiler
path. The T1 path assembles the same files manually.

The hook and the wrapper were checked with the real NDK 29.0.14206865
(minSdk 26): the helper produced two `elf64-littleaarch64` objects. The
standalone T1 link keeps `L_0040C050`, `L_0040C240` and
`wc3_a64_slice_install`, and the NDK-built objects ran the generated table on
MARBLE. The product path prefixes the two guest bodies as
`wc3_a64_L_0040C050` / `wc3_a64_L_0040C240`: the relifted corpus already
defines the canonical names, so an unprefixed product link fails with
`duplicate symbol: L_0040C050`. A configure with `WC3_WITH_X86AOT=OFF` or a
missing object fails closed.

Two integration rules follow from the weak/strong pair. Link the generated
table object directly into the product target: a lazy static-library member
would be skipped because the weak default already satisfies the reference.
And keep one strong table per build: pass every entry to one generator call
instead of linking two `wc3_a64_slice_install()` definitions.

## Module ELF verification

`link_manifest.py` writes `linked_text_sha256` into both link-report modes.
`module_link.py` consumes it and verifies the module file:

- real ELF: ELF64 little-endian AArch64, ET_EXEC/ET_DYN, exactly one executable
  `.text`, a 4-byte-aligned `.text` address with no u64 range overflow, `.text`
  address equal to `report.text_base`, `.text` size equal to
  `report.linked_text_size`, `.text` SHA-256 equal to
  `report.linked_text_sha256`, and `e_entry` equal to `report.entry` and inside
  `.text`;
- synthetic non-ELF development input: the file must be exactly the linked
  `.text` bytes, so size and SHA-256 still agree with the report.

The self-test also assembles a module with a nonzero `.text` base (0x2000) and
a matching nonzero entry, and rejects an unaligned `.text` address. That
verifies the parser/verifier path, not the product code-range mapping.

`module_manifest.py` rejects a nonempty unit list when `guest.entry_off` is
outside every unit guest range. An empty unit list is accepted as a link
template; the assembler fills it and validates the result.

After the module identity check, `module_link.py` re-verifies every unit slice
against its Unit object: non-relocation words must be byte-identical, and each
`R_AARCH64_CALL26` site must contain a linked `bl`. This catches a report and
module pair that agree with each other but no longer match the Unit objects.
`unit_object.py` parses the object's `.rela.text` and rejects unsupported
relocation types, duplicate offsets, unaligned offsets and out-of-range
offsets. Its `.text` parser also requires SHF_EXECINSTR and a power-of-two
section alignment of at least 4.

This is a development entry/text identity contract. It does not define the
product Unit-object entry symbol or a nonzero module `.text` base contract.

Evidence (all local, under `build/`):

- `x86aot_s1_module_link_selftest_2026-12-06.log` - 778 bytes, 2026-12-06
  16:27:47: two-unit assembler, gap layout, guest build-id, module ELF
  `.text`/address/entry, nonzero `.text` base, unaligned `.text` rejection,
  linked-unit re-verification, and fail-closed mismatches.
- `x86aot_s1_module_manifest_selftest_2026-12-06.log` - 272 bytes, 2026-12-06
  14:18:24: CBOR/JSON schema, artifact-hash, and entry-range validation.
- `x86aot_s1_unit_object_selftest_2026-12-06.log` - 286 bytes, 2026-12-06
  16:27:36: Unit-object round-trip, CALL26 relocation parsing, non-executable
  and unaligned `.text` rejection, and negative cases.
- `x86aot_s1_object_link_smoke_prebuilt_2026-12-06.log` - 4970 bytes,
  2026-12-06 16:37:06: the eight-fixture object/link smoke and multi-unit link
  ran in the main tree with the prebuilt x86 emitter and a prebuilt
  `segment_adjust.o`. All eight Unit objects round-trip (13744 bytes total),
  the two-unit link produces 2144 program bytes and 2664 linked `.text` bytes,
  and the module manifest is 88 pc-map / 925 manifest bytes. Negative cases
  fail closed. No emitter or C++ rebuild was performed.
- `x86aot_s1_cache_smoke_publish_2026-12-06.log` - 338 bytes, 2026-12-06
  16:39:05: published a second cache from the smoke-generated
  `module_config.json`; 2 units, 69936 module bytes, 88 pc-map bytes.
- `x86aot_s1_cache_smoke_readers_2026-12-06.log` - 2534 bytes, 2026-12-06
  16:42:16: `check`, `list --strict`, `units`, `entry --require-single`, `pc`
  and `guest` all pass against that cache. Both units cover guest
  `0x1000..0x1100`; the entry key selects host `0x0`, and `guest 0x1000`
  returns both host blocks.
- `x86aot_s1_real_module_recheck_2026-12-06.log` — 700 bytes, 2026-12-06
  13:46:52: 2144 program bytes, 2664 linked `.text` bytes, 2 units, 88 pc-map
  bytes, 925 manifest bytes; 3 + 3 CALL26 relocations parsed; a mutated module
  `.text` byte is rejected, and a mutated unit word with a matching report hash
  is rejected by the linked-unit re-check.
- `x86aot_s1_module_cache_selftest_2026-12-06.log` - 312 bytes, 2026-12-06
  16:41:53: cache publish/load round-trip, entry-unit resolution, unit
  selection, unit text and pc-map slicing, host-pc lookup with unit identity,
  guest-pc reverse lookup, overlapping unit guest-range and entry-unit
  disambiguation, a nonzero module `.text` base, overlapping, unaligned and
  out-of-text code range rejection, a pc-map block outside every unit, a
  pc-map guest PC outside its unit, an entry with no host mapping, cache root
  listing, duplicate cache key rejection, non-hex and mismatched cache
  directory names, and fail-closed cases.
- `x86aot_s1_real_cache_recheck_2026-12-06.log` - 752 bytes, 2026-12-06
  14:37:03: published and re-loaded the real two-unit module cache entry
  (69936 module bytes, 88 pc-map bytes, 925 manifest bytes, 160 index bytes,
  text `0x0..0xa68`, `entry=0x0`).
- `x86aot_s1_real_cache_list_2026-12-06.log` - 274 bytes, 2026-12-06
  16:32:35: `list --strict` validates the real cache root: one entry, 2 units,
  text `0x0..0xa68`, `entry=0x0`.
- `x86aot_s1_real_cache_entry_2026-12-06.log` - 394 bytes, 2026-12-06
  14:37:35: `guest.entry_off=0x1000` has two pc-map candidates, `0x0` and
  `0x420`; `entry_unit_key` selects the first link unit and resolves to `0x0`.
- `x86aot_s1_real_cache_entry_unit_2026-12-06.log` - 790 bytes, 2026-12-06
  14:46:22: the entry unit key resolves to `0x0`; the non-entry unit key
  resolves to `0x420`. Both keys are valid, so the key selects the intended
  unit rather than merely finding a mapping.
- `x86aot_s1_real_cache_units_2026-12-06.log` - 610 bytes, 2026-12-06
  14:37:35: both real units cover guest `0x1000..0x1100`; the entry unit
  `be45f84f...` is marked.
- `x86aot_s1_real_cache_pc_2026-12-06.log` - 1226 bytes, 2026-12-06
  14:37:04: host `0x0` and `0x420` map to guest `0x1000` in units
  `be45f84f...` and `91a35d4f...`; host `0x860` has no mapping; `--host-va`
  returns the same result because the real module text base is zero.
- `x86aot_s1_real_cache_guest_2026-12-06.log` - 1074 bytes, 2026-12-06
  14:49:32: guest `0x1000` returns both host blocks (`0x0` in `be45f84f...`,
  `0x420` in `91a35d4f...`); `--unit-key` filters to one; guest `0x1100` has
  no block.

## Module cache publication

`module_cache.py` assembles a module through `module_link.py` and writes the
layout from `docs/08-module-link-cache.md` section 6.2. It writes a complete
temporary directory, fsyncs each file and the temporary directory, validates
the temporary entry, and only then renames it to `<cache>/<module-key>`.
`COMPLETE` is written last in the temporary directory, so a reader never sees a
partial entry. On POSIX it also fsyncs the cache root directory after the
rename.

`check` validates the `COMPLETE` hashes, the CBOR manifest, the module and
pc-map artifact hashes, the sorted `units.idx`, the module ELF `.text` (when the
module is ELF), the module pc-map ranges, each unit's contiguous pc-map slice,
each non-sentinel pc-map guest PC inside that unit's guest range, 4-byte-aligned
unit code ranges inside module text, non-overlapping unit code ranges, and that
`entry_unit_key` resolves `guest.entry_off` to exactly one host offset. It also
rejects a 64-character cache directory name that is not the manifest's hex
module key. It reports the module text range.

`list` validates every direct child of a cache root that has `COMPLETE` and
prints its module key, unit count, text range and resolved entry. A child
without `COMPLETE` is reported as skipped; `--strict` turns any skipped child
into a failure. A nested cache root is therefore reported as skipped, not
silently loaded. Two entries with the same module key are rejected.

`units` lists the units that cover a guest offset. Guest ranges are
end-exclusive and may overlap; the entry unit is marked. The real two-unit
cache reports both units for `0x1000` and marks
`be45f84f...` as the entry unit.

`load_cache` returns the module-relative `.text` bytes separately from the
whole `module.so`; `unit_by_key` performs a fail-closed manifest lookup,
`unit_text` slices one unit's linked code, and `unit_pc_entries` returns that
unit's validated pc-map slice. It also requires
`COMPLETE.entry_unit_key` to resolve `guest.entry_off` to exactly one host
offset, so `scan_cache_root` and `list` inherit that check for every entry.
These are development-side reader helpers for a future loader, not a product
cache ABI.

`pc` maps a module `.text`-relative host offset, or a `--host-va`, to the
guest PC of its pc-map block. The cache reader takes `text_base` from a real
module ELF and uses zero for the synthetic module; `lookup_host_va` subtracts
that base. The result is the block start, not an offset inside a translated
block, and it names the unit whose linked code range contains the block. A gap
or a `PC_NONE` entry has no guest mapping; `--require-hit` turns that into a
failure. On the real cache, host `0x0` and `0x420` both map to guest `0x1000`
in different units, and host `0x860` is outside the linked text.

`guest` reverses that lookup for a guest block start. It returns every host
block whose pc-map guest PC equals the requested value, with the containing
unit key. Overlapping guest ranges therefore return several blocks;
`--unit-key` filters to one unit and `--require-single` fails unless exactly
one block remains. On the real cache, guest `0x1000` returns host `0x0` in
`be45f84f...` and host `0x420` in `91a35d4f...`.

`entry` reports the host `.text` offsets whose pc-map entry names
`guest.entry_off`. It is a diagnostic, not a product entry contract. In the
real two-unit fixture `guest.entry_off` is `0x1000` and the pc-map has two
matching host offsets, `0x0` and `0x420`, because two units share the guest
range. The development `COMPLETE` marker carries `entry_unit_key`; selecting
the first link unit resolves the real fixture to `0x0`. `--unit-key` overrides
the marker: the non-entry unit key resolves to `0x420`, so both keys are valid
and the key selects intent, not existence. The product manifest still has no
entry-unit key, so the product entry contract remains open.
`--require-single` turns an unresolved entry into a failure.

The development `units.idx` format is:

```text
magic "X86AOTI1", schema u32=1, count u32
count entries sorted by unit_key:
  unit_key bytes[32], guest_off u64, guest_size u32,
  code_off u64, code_len u32, pcmap_off u64, pcmap_len u32, flags u32
```

`COMPLETE` is deterministic JSON, schema 2, with `kind`, `module_key`,
`entry_unit_key`, `manifest_sha256`, `module_sha256`, `pcmap_sha256`,
`units_idx_sha256`, and `unit_count`. `entry_unit_key` is a development-side
entry disambiguator; it is not part of the product module manifest. Both cache
formats are development-side; the product cache ABI and the product
`module_key` derivation remain open.

The original x86 tree was not deleted: it still contains the rest of the
recompiler and uncommitted parallel work.

## Open product gaps

- `module_key` is config-supplied; the §3.3 `field()` encoding for lists is not
  implemented.
- `guest` provides a diagnostic reverse lookup of block starts; the product
  dispatcher selection for overlapping guest ranges remains open. `pc` returns
  the guest block start, not an intra-block offset.
- The product Unit-object entry/offset contract is not defined: the real
  two-unit fixture has two host candidates for the same `guest.entry_off`.
  The development `COMPLETE.entry_unit_key` selects one, but the product
  manifest has no such field. The development cache reader extracts a nonzero
  module `.text` base and maps host VAs; the product cache/manifest mapping
  for that base is still undefined.
  `docs/x86aot_s1/09-entry-contract.md` records the entry evidence and a
  proposal; it is not normative.
- The product module emitter, linker, runtime loader and product cache ABI are
  absent. The `units.idx` and `COMPLETE` formats above are development-side
  contracts, not the final product formats.
