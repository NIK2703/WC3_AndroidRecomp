/*
 * T0: strict dynamic PE mapping and import binding.
 *
 * The fixture is a synthetic PE32 image with one relocatable dword and one
 * named import.  It is deliberately small; the point is to exercise the
 * bounds checks, relocation arithmetic and fail-closed import path without a
 * licensed plug-in.
 */
#include "../runtime/hle/android/pe32.c"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define FIXTURE_SIZE 0xA00u
#define GUEST_BASE 0x34800000u
#define GUEST_SPAN 0x10000u

static uint8_t g_guest[GUEST_SPAN];
static int failures;
uintptr_t g_guest_host_base = (uintptr_t)g_guest - GUEST_BASE;

static void check_int(const char *what, int want, int got)
{
    if (want != got) {
        fprintf(stderr, "FAIL %s: want %d, got %d\n", what, want, got);
        failures++;
    }
}

static void check_u32(const char *what, uint32_t want, uint32_t got)
{
    if (want != got) {
        fprintf(stderr, "FAIL %s: want 0x%08X, got 0x%08X\n", what, want, got);
        failures++;
    }
}

static void check_str(const char *what, const char *want, const char *got)
{
    if (strcmp(want, got) != 0) {
        fprintf(stderr, "FAIL %s: want \"%s\", got \"%s\"\n", what, want, got);
        failures++;
    }
}

void *guest_map(uint32_t base, uint32_t size)
{
    (void)size;
    g_guest_host_base = (uintptr_t)g_guest - base;
    return g_guest;
}

void guest_unmap(uint32_t base, uint32_t size)
{
    (void)base;
    (void)size;
}

static void put16(uint8_t *p, size_t off, uint16_t v)
{
    memcpy(p + off, &v, sizeof v);
}

static void put32(uint8_t *p, size_t off, uint32_t v)
{
    memcpy(p + off, &v, sizeof v);
}

static void make_fixture(uint8_t *file, int variant)
{
    memset(file, 0, FIXTURE_SIZE);
    pe_dos_header *dos = (pe_dos_header *)file;
    dos->e_magic = 0x5A4D;
    dos->e_lfanew = 0x40;
    pe_nt_headers32 *nt = (pe_nt_headers32 *)(file + 0x40);
    nt->Signature = 0x00004550;
    nt->FileHeader.Machine = PE32_MACHINE_I386;
    nt->FileHeader.NumberOfSections = 2;
    nt->FileHeader.SizeOfOptionalHeader = sizeof(pe_opt_header32);
    nt->FileHeader.Characteristics = 0x2102;
    pe_opt_header32 *opt = &nt->OptionalHeader;
    opt->Magic = PE32_MAGIC;
    opt->AddressOfEntryPoint = 0x1000;
    opt->ImageBase = 0x10000000;
    opt->SectionAlignment = 0x1000;
    opt->FileAlignment = 0x200;
    opt->SizeOfImage = 0x3000;
    opt->SizeOfHeaders = 0x400;
    opt->Subsystem = 2;
    opt->NumberOfRvaAndSizes = 16;
    opt->DataDirectory[PE_DIR_IMPORT].VirtualAddress = 0x2100;
    opt->DataDirectory[PE_DIR_IMPORT].Size = 0x28;
    opt->DataDirectory[PE_DIR_BASERELOC].VirtualAddress = 0x2000;
    opt->DataDirectory[PE_DIR_BASERELOC].Size = 12;
    if (variant == 1) { /* TLS directory is unsupported on the dynamic path. */
        opt->DataDirectory[PE_DIR_TLS].VirtualAddress = 0x2000;
        opt->DataDirectory[PE_DIR_TLS].Size = 4;
    }
    if (variant == 2) { /* no relocations: a different base must fail. */
        opt->DataDirectory[PE_DIR_BASERELOC].VirtualAddress = 0;
        opt->DataDirectory[PE_DIR_BASERELOC].Size = 0;
    }
    if (variant == 3) { /* raw section data outside the file. */
        opt->DataDirectory[PE_DIR_IMPORT].VirtualAddress = 0;
        opt->DataDirectory[PE_DIR_IMPORT].Size = 0;
    }
    if (variant == 5) { /* malformed resource directory. */
        opt->DataDirectory[PE_DIR_RESOURCE].VirtualAddress = 0x2300;
        opt->DataDirectory[PE_DIR_RESOURCE].Size = 0x20;
        res_dir *rd = (res_dir *)(file + 0x900);
        rd->NumberOfIdEntries = 1;
        res_dir_entry *re = (res_dir_entry *)(file + 0x910);
        re->Name = 1;
        re->OffsetToData = 0x80000000u | 0xFFFFFFF0u;
    }

    pe_section_header *sec = (pe_section_header *)(file + 0x40 + 4 +
                                                   sizeof(pe_file_header) +
                                                   sizeof(pe_opt_header32));
    memcpy(sec[0].Name, ".text", 5);
    sec[0].VirtualSize = 0x1000;
    sec[0].VirtualAddress = 0x1000;
    sec[0].SizeOfRawData = 0x200;
    sec[0].PointerToRawData = 0x400;
    sec[0].Characteristics = 0x60000020;
    memcpy(sec[1].Name, ".rdata", 6);
    sec[1].VirtualSize = 0x1000;
    sec[1].VirtualAddress = 0x2000;
    sec[1].SizeOfRawData = variant == 3 ? 0x1000 : 0x400;
    sec[1].PointerToRawData = 0x600;
    sec[1].Characteristics = 0x40000040;

    put32(file, 0x400, 0x10001000); /* relocated dword at image RVA 0x1000 */
    pe_base_reloc *rel = (pe_base_reloc *)(file + 0x600);
    rel->VirtualAddress = 0x1000;
    rel->SizeOfBlock = 12;
    put16(file, 0x608, variant == 4 ? 0x4000 :
                       variant == 6 ? 0x8000 :
                       variant == 7 ? 0x3002 : 0x3000);
    put16(file, 0x60A, 0);

    pe_import_descriptor *imp = (pe_import_descriptor *)(file + 0x700);
    imp->Name = 0x2180;
    imp->FirstThunk = 0x2200;
    imp->OriginalFirstThunk = 0x2240;
    memset(file + 0x714, 0, sizeof(pe_import_descriptor));
    memcpy(file + 0x780, "KERNEL32.dll", sizeof "KERNEL32.dll");
    put16(file, 0x790, 0);
    memcpy(file + 0x792, "TestFunc", sizeof "TestFunc");
    put32(file, 0x840, 0x2190);
    put32(file, 0x844, 0);
}

static int write_fixture(const char *path, int variant)
{
    uint8_t file[FIXTURE_SIZE];
    make_fixture(file, variant);
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    int ok = fwrite(file, 1, sizeof file, f) == sizeof file;
    fclose(f);
    return ok ? 0 : -1;
}

static uint32_t resolve_ok(const char *dll, const char *name, uint16_t ordinal,
                           void *user)
{
    (void)ordinal;
    (void)user;
    if (dll && name && !strcmp(dll, "KERNEL32.dll") &&
        !strcmp(name, "TestFunc"))
        return 0x7F000000u;
    return 0;
}

static uint32_t resolve_missing(const char *dll, const char *name,
                                uint16_t ordinal, void *user)
{
    (void)dll;
    (void)name;
    (void)ordinal;
    (void)user;
    return 0;
}

static int load_at(const char *path, uint32_t base, uint32_t span,
                   pe_image *img)
{
    memset(g_guest, 0, sizeof g_guest);
    return pe_load_dynamic_at(path, base, span, img);
}

int main(void)
{
    char path[] = "pe_dynamic_XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) {
        fprintf(stderr, "FAIL cannot create fixture\n");
        return 1;
    }
    close(fd);

    if (write_fixture(path, 0) != 0) {
        fprintf(stderr, "FAIL cannot write fixture\n");
        unlink(path);
        return 1;
    }

    pe_info info;
    check_int("inspect", 0, pe_inspect(path, &info));
    check_u32("inspect span", 0x3000, info.span);
    check_u32("inspect image base", 0x10000000, info.image_base);
    check_int("inspect relocs", 1, info.has_relocations);
    check_u32("inspect import", 0x2100, info.import_rva);
    check_u32("inspect import size", 0x28, info.import_size);

    pe_image img;
    check_int("load dynamic", 0, load_at(path, GUEST_BASE, GUEST_SPAN, &img));
    check_u32("dynamic base", GUEST_BASE, img.base);
    check_u32("dynamic span", 0x3000, img.span);
    check_u32("dynamic entry", GUEST_BASE + 0x1000, img.entry);
    uint32_t relocated;
    memcpy(&relocated, g_guest + 0x1000, sizeof relocated);
    check_u32("relocated dword", GUEST_BASE + 0x1000, relocated);
    check_int("exports absent", 1, pe_validate_exports(&img));
    check_int("resources absent", 1, pe_validate_resources(&img));
    check_int("strict bind", 0, pe_bind_imports_strict(&img, resolve_ok, NULL));
    uint32_t iat;
    memcpy(&iat, g_guest + 0x2200, sizeof iat);
    check_u32("bound IAT", 0x7F000000, iat);
    check_int("missing import",
              1, pe_bind_imports_strict(&img, resolve_missing, NULL));

    /* A malformed thunk RVA must be rejected before the resolver runs. */
    put32(g_guest, 0x2240, 0xFFFFu);
    check_int("malformed thunk",
              -1, pe_bind_imports_strict(&img, resolve_ok, NULL));

    /* Export validation: a function table RVA is required when the count is
     * nonzero, and a forwarder string is not accepted by this loader. */
    put32(g_guest, 0x2114, 1);       /* NumberOfFunctions */
    put32(g_guest, 0x211C, 0);       /* AddressOfFunctions */
    put32(g_guest, 0x2300, 0x1000);
    img.export_rva = 0x2100;
    img.export_size = 0x28;
    check_int("export null table", 0, pe_validate_exports(&img));
    put32(g_guest, 0x211C, 0x2300);
    check_int("export function", 1, pe_validate_exports(&img));
    put32(g_guest, 0x2300, 0x2100);  /* inside export directory */
    check_int("export forwarder", 0, pe_validate_exports(&img));

    /* A complete STRINGTABLE tree validates, and pe_string_resource() reads
     * only a data entry whose payload is inside SizeOfImage. */
    memset(g_guest + 0x2300, 0, 0x100);
    res_dir *root = (res_dir *)(g_guest + 0x2300);
    root->NumberOfIdEntries = 1;
    res_dir *type_dir = (res_dir *)(g_guest + 0x2320);
    type_dir->NumberOfIdEntries = 1;
    res_dir *name_dir = (res_dir *)(g_guest + 0x2340);
    name_dir->NumberOfIdEntries = 1;
    res_dir_entry *re = (res_dir_entry *)(g_guest + 0x2310);
    re->Name = RT_STRING;
    re->OffsetToData = 0x80000000u | 0x20u;  /* type dir at RVA 2320 */
    re = (res_dir_entry *)(g_guest + 0x2330);
    re->Name = 1;
    re->OffsetToData = 0x80000000u | 0x40u;  /* name dir at RVA 2340 */
    re = (res_dir_entry *)(g_guest + 0x2350);
    re->Name = 0x0409;
    re->OffsetToData = 0x60u;                /* data entry at RVA 2360 */
    res_data_entry *de = (res_data_entry *)(g_guest + 0x2360);
    de->OffsetToData = 0x2380;
    de->Size = 6;
    put16(g_guest, 0x2380, 2);
    put16(g_guest, 0x2382, 'H');
    put16(g_guest, 0x2384, 'i');
    img.resource_rva = 0x2300;
    img.resource_size = 0x200;
    check_int("resource tree", 1, pe_validate_resources(&img));
    char text[16];
    check_int("string resource", 2,
              pe_string_resource(&img, 0, text, sizeof text));
    check_str("string text", "Hi", text);

    /* A subdirectory at the language leaf is not a data entry and must not be
     * interpreted as one. */
    re->OffsetToData = 0x80000000u | 0x80u;
    check_int("resource leaf subdir", 0,
              pe_string_resource(&img, 0, text, sizeof text));
    re->OffsetToData = 0x60u;
    de->OffsetToData = 0x2FF0;               /* payload crosses SizeOfImage */
    de->Size = 0x100;
    check_int("resource payload oob", 0,
              pe_string_resource(&img, 0, text, sizeof text));

    /* Rebase without relocations is rejected. */
    if (write_fixture(path, 2) == 0) {
        pe_image no_rel;
        check_int("no relocs", 1, load_at(path, GUEST_BASE, GUEST_SPAN,
                                          &no_rel));
    }

    /* Unsupported TLS directory is rejected after header inspection. */
    if (write_fixture(path, 1) == 0) {
        pe_info tls_info;
        check_int("tls inspect", 0, pe_inspect(path, &tls_info));
        pe_image tls_img;
        check_int("tls rejected", 1, load_at(path, GUEST_BASE, GUEST_SPAN,
                                             &tls_img));
    }

    /* Section raw data outside the file is rejected by pe_inspect. */
    if (write_fixture(path, 3) == 0) {
        pe_info bad_info;
        check_int("bad section", 1, pe_inspect(path, &bad_info));
    }

    /* Unknown relocation types fail closed. */
    if (write_fixture(path, 4) == 0) {
        pe_image bad_rel;
        check_int("bad reloc", 1, load_at(path, GUEST_BASE, GUEST_SPAN,
                                          &bad_rel));
    }

    /* A relocation target in allocation padding, outside SizeOfImage, must
     * not be accepted just because the allocation is larger. */
    if (write_fixture(path, 6) == 0) {
        pe_image pad_rel;
        check_int("reloc outside image", 1,
                  load_at(path, GUEST_BASE, GUEST_SPAN, &pad_rel));
    }

    /* HIGHLOW writes must be 4-byte aligned; an unaligned target is malformed
     * even when it is inside the image. */
    if (write_fixture(path, 7) == 0) {
        pe_image unaligned_rel;
        check_int("unaligned reloc", 1,
                  load_at(path, GUEST_BASE, GUEST_SPAN, &unaligned_rel));
        check_u32("failed load clears base", 0, unaligned_rel.base);
    }

    /* A malformed resource tree is rejected before the image is published.
     * pe_load_dynamic_at maps the bytes; the boot path validates the loaded
     * directory before it commits or publishes the module. */
    if (write_fixture(path, 5) == 0) {
        pe_info resource_info;
        check_int("resource inspect", 0, pe_inspect(path, &resource_info));
        pe_image bad_res;
        check_int("resource load", 0,
                  load_at(path, GUEST_BASE, GUEST_SPAN, &bad_res));
        check_int("bad resource", 0, pe_validate_resources(&bad_res));
    }

    unlink(path);
    if (failures) {
        fprintf(stderr, "pe dynamic: %d failure(s)\n", failures);
        return 1;
    }
    printf("pe dynamic: ok\n");
    return 0;
}
