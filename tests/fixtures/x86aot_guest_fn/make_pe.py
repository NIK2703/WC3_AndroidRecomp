"""Generate the synthetic PE32 used by tests/a64_guest_fn_exec.c.

The image contains one integer function that exercises the A64 import
boundary and nothing else:

    push ebp
    mov ebp, esp
    push 0x2A
    call dword ptr [0x402000]   ; import 1, one cdecl argument
    add eax, 7
    call dword ptr [0x402004]   ; import 2, no arguments
    pop ebp
    ret

The two IAT slots live in a separate .idata section so the lifter can map
them with --import-slot. No game code or assets are involved.

Usage:
    python tests/fixtures/x86aot_guest_fn/make_pe.py [--out PATH]

The output is deterministic. The test asserts the import return VAs that
follow from this exact layout (0x40100B and 0x401014); keep CODE in sync
with tests/a64_guest_fn_exec.c if it ever changes.
"""
from __future__ import annotations

import argparse
import struct
from pathlib import Path

IMAGE_BASE = 0x400000
TEXT_VA = 0x1000
TEXT_RAW = 0x200
TEXT_SIZE = 0x200
IDATA_VA = 0x2000
IDATA_RAW = 0x400
IDATA_SIZE = 0x200
ENTRY_VA = IMAGE_BASE + TEXT_VA

# push ebp; mov ebp, esp; push 0x2A; call [0x402000]; add eax, 7;
# call [0x402004]; pop ebp; ret
CODE = bytes.fromhex(
    "55" "8BEC" "6A2A" "FF1500204000" "83C007" "FF1504204000" "5D" "C3"
)
CODE_SIZE = len(CODE)
FIRST_RETURN_VA = ENTRY_VA + 0x0B
SECOND_RETURN_VA = ENTRY_VA + 0x14


def section(name: bytes, virtual_size: int, virtual_address: int,
            raw_size: int, raw_pointer: int, characteristics: int) -> bytes:
    return struct.pack(
        "<8sIIIIIIHHI",
        name,
        virtual_size,
        virtual_address,
        raw_size,
        raw_pointer,
        0,
        0,
        0,
        0,
        characteristics,
    )


def build_image() -> bytes:
    dos = bytearray(0x40)
    dos[0:2] = b"MZ"
    struct.pack_into("<I", dos, 0x3C, 0x40)

    coff = struct.pack(
        "<HHIIIHH",
        0x014C,      # i386
        2,           # sections
        0,
        0,
        0,
        0x00E0,      # optional header size
        0x0102,      # executable, 32-bit
    )

    opt = bytearray(0xE0)
    struct.pack_into("<H", opt, 0x00, 0x10B)          # PE32
    struct.pack_into("<I", opt, 0x04, TEXT_SIZE)      # SizeOfCode
    struct.pack_into("<I", opt, 0x08, IDATA_SIZE)     # SizeOfInitializedData
    struct.pack_into("<I", opt, 0x0C, 0)              # SizeOfUninitializedData
    struct.pack_into("<I", opt, 0x10, TEXT_VA)        # AddressOfEntryPoint
    struct.pack_into("<I", opt, 0x14, TEXT_VA)        # BaseOfCode
    struct.pack_into("<I", opt, 0x18, IDATA_VA)       # BaseOfData
    struct.pack_into("<I", opt, 0x1C, IMAGE_BASE)
    struct.pack_into("<I", opt, 0x20, 0x1000)         # SectionAlignment
    struct.pack_into("<I", opt, 0x24, 0x200)          # FileAlignment
    struct.pack_into("<H", opt, 0x28, 4)              # OS version
    struct.pack_into("<H", opt, 0x30, 4)              # subsystem version
    struct.pack_into("<I", opt, 0x38, 0x3000)         # ImageSize
    struct.pack_into("<I", opt, 0x3C, 0x200)          # SizeOfHeaders
    struct.pack_into("<H", opt, 0x44, 3)              # console
    struct.pack_into("<I", opt, 0x48, 0x100000)       # stack reserve
    struct.pack_into("<I", opt, 0x4C, 0x1000)         # stack commit
    struct.pack_into("<I", opt, 0x50, 0x100000)       # heap reserve
    struct.pack_into("<I", opt, 0x54, 0x1000)         # heap commit
    struct.pack_into("<I", opt, 0x5C, 16)             # NumberOfRvaAndSizes
    # Data directories stay zero: --import-slot supplies the IAT VAs.

    text = section(b".text", TEXT_SIZE, TEXT_VA, TEXT_SIZE, TEXT_RAW,
                   0x60000020)  # code, execute, read
    idata = section(b".idata", IDATA_SIZE, IDATA_VA, IDATA_SIZE, IDATA_RAW,
                    0xC0000040)  # initialized data, read/write

    headers = bytes(dos) + b"PE\0\0" + coff + bytes(opt) + text + idata
    assert len(headers) <= 0x200, len(headers)

    image = bytearray(0x600)
    image[0:len(headers)] = headers
    image[TEXT_RAW:TEXT_RAW + len(CODE)] = CODE
    return bytes(image)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--out",
        type=Path,
        default=Path(__file__).resolve().parent / "import_call.exe",
    )
    args = parser.parse_args()
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(build_image())
    print(
        f"wrote {args.out} entry=0x{ENTRY_VA:08X} size=0x{CODE_SIZE:X} "
        f"returns=0x{FIRST_RETURN_VA:08X},0x{SECOND_RETURN_VA:08X}"
    )


if __name__ == "__main__":
    main()
