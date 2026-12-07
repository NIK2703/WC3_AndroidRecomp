# Emitted-A64 import-boundary test

`tests/a64_guest_fn_exec.c` runs a real `x86aot` machine object on an
AArch64 Linux host. The x86 input is the synthetic PE from `make_pe.py`:

```
push ebp; mov ebp, esp; push 0x2A
call [0x402000]      ; import 1, one cdecl argument
add eax, 7
call [0x402004]      ; import 2, no arguments
pop ebp; ret
```

The harness maps the ADR-041 slot page (`0x7F100000`) and a guest stack in
the low 4 GiB, publishes the slot with `wc3_a64_bridge_publish_entry()`,
checks that it contains `&wc3_a64_host_entry`, installs a fake HLE hook, and
enters the generated function with the documented A64 working copy
(`x0` = `Wc3A64Context*`, `w19..w26`,
`w14`, NZCV, `x27` = guest base). It checks that:

* import 1 sees the pushed argument and its guest return VA `0x40100B`;
* the continuation sees the first return value and computes `0x99 + 7`;
* import 2 sees `eax = 0xA0`, its guest return VA `0x401014`, the expected
  `CF/PF/AF = 0/1/1` and `SF/ZF/OF = 0/0/0`;
* `pop ebp` / `ret` restore `ebp` and advance `esp` past the guest return
  address.

The object is the recompiler's **machine** backend, not the text backend.
At pin `741bb57` the text emitter writes `ldr x11, [x27, w12]` without the
required `uxtw`, while the machine encoding is correct:
`f86c4b6b  ldr x11, [x27, w12, uxtw]`. Use `--machine` until the text
emitter is fixed.

## Prepare the input

Set `X86AOT_EMIT` to the canonical `x86aot_s1emit` binary from the
recompiler tree, and `LLVM_OBJCOPY` to a cross `llvm-objcopy`.

```powershell
python tests/fixtures/x86aot_guest_fn/make_pe.py --out build/a64_emit/import_call.exe

& $env:X86AOT_EMIT `
  --image build/a64_emit/import_call.exe --va 0x401000 --size 0x16 `
  --symbol wc3_a64_guest_fn `
  --import-mode thunk --import-thunk-base 0x7F000000 --import-thunk-stride 16 `
  --import-cleanup host `
  --import-slot 0x402000:1 --import-slot 0x402004:2 `
  --host-entry-mode slot --host-entry-slot 0x7F100000 `
  --machine --obj-out build/a64_emit/fn.o --manifest-out build/a64_emit/fn.json

& $env:LLVM_OBJCOPY --add-symbol wc3_a64_guest_fn=.text:0,function,global `
  build/a64_emit/fn.o build/a64_emit/fn_sym.o
```

`--machine` objects carry no symbol table, so the `--add-symbol` step is
required. The object has no relocations and is linked as-is.

## Run on the AArch64 host

Copy the tree subset (`runtime/cpu`, the three `runtime/guest` files,
`tests/a64_guest_fn_exec.c`, `build/a64_emit/fn_sym.o`) and run:

```sh
clang -std=c11 -O2 -Wall -Wextra -Werror -pthread \
    -Iruntime/cpu -Iruntime/guest \
    runtime/guest/a64_bridge.c runtime/guest/a64_host_entry.c \
    runtime/cpu/guest_host.c tests/a64_guest_fn_exec.c \
    build/a64_emit/fn_sym.o -o a64_guest_fn_exec
./a64_guest_fn_exec
```

The test exits `0` with
`a64_guest_fn_exec: ok (imports, continuation, generated object)`.
It exits `2` and reports `unavailable` on a non-AArch64 host or when the
fixed mappings cannot be established; it never turns a missing host into a
pass. Last verified on MARBLE (Termux, clang 21.1.8).

The generated object is a test input, not a product artifact; do not
commit it.
