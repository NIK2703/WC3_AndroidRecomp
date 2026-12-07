# Direct-call closure test

`tests/a64_guest_call_exec.c` runs a two-function `x86aot` closure on an
AArch64 Linux host. The synthetic PE from `make_pe.py` is:

```
0x401000  push ebp; mov ebp, esp
          call 0x401100          ; direct guest call
          add eax, 7
          call [0x402004]        ; one import, no arguments
          pop ebp; ret
0x401100  mov eax, 0x99; ret
```

The pair is lifted with `--program`, so the text backend resolves the call
as `bl L_00401100`; the helper is not a separate shell target. The harness
maps the ADR-041 slot page and a guest stack in the low 4 GiB, installs a
fake HLE hook, and checks:

* the helper return `0x99` reaches the continuation and becomes `0xA0`
  after `add eax, 7`;
* the helper's `ret` popped the guest return address, so the import sees
  `esp = top - 8`, not `top - 12`;
* the import sees its guest return VA `0x401011`, `CF/PF/AF = 0/1/1`
  and `SF/ZF/OF = 0/0/0`;
* `pop ebp` / `ret` restore `ebp` and advance `esp` past the caller's
  return address.

## Why text, and the one-line workaround

At pin `741bb57` the driver rejects `--machine --program`, and a
single-function machine lift rejects any direct `call`
(`call requires lift_program`). Machine output therefore cannot build
this closure yet. The text program is the only working path, but the text
emitter prints the slot load as `ldr x11, [x27, w12]`; clang/GNU as
require `uxtw`. The workaround below rewrites only that known line. When
the emitter is fixed the `sed` is a no-op; when machine `--program`
lands, emit the same two functions as machine objects and drop the
workaround.

## Prepare the input

```powershell
python tests/fixtures/x86aot_guest_call/make_pe.py `
    --out build/a64_emit/direct_call.exe

& $env:X86AOT_EMIT --image build/a64_emit/direct_call.exe `
  --va 0x401000 --size 0x200 --program `
  --entry 0x401000 --entry 0x401100 `
  --import-mode thunk --import-thunk-base 0x7F000000 `
  --import-thunk-stride 16 --import-cleanup host `
  --import-slot 0x402004:2 `
  --host-entry-mode slot --host-entry-slot 0x7F100000 `
  --out build/a64_emit/direct_call.s
```

Apply the known text-slot workaround (only the `uxtw` spelling):

```powershell
(Get-Content build/a64_emit/direct_call.s) `
  -replace 'ldr x11, \[x27, w12\]', 'ldr x11, [x27, w12, uxtw]' |
  Set-Content build/a64_emit/direct_call_patched.s
```

## Run on the AArch64 host

```sh
clang -std=c11 -O2 -Wall -Wextra -Werror -pthread \
    -Iruntime/cpu -Iruntime/guest \
    runtime/guest/a64_bridge.c runtime/guest/a64_host_entry.c \
    runtime/cpu/guest_host.c tests/a64_guest_call_exec.c \
    build/a64_emit/direct_call_patched.s -o a64_guest_call_exec
./a64_guest_call_exec
```

The test exits `0` with
`a64_guest_call_exec: ok (direct call, import, generated program)`, and
`2` with `unavailable` on a non-AArch64 host or when the fixed mappings
cannot be established. Last verified on MARBLE (Termux, clang 21.1.8).

The generated `.s` and object are test inputs, not product artifacts; do
not commit them.
