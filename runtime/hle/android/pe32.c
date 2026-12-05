/* Minimal PE32 mapper and import/export reader.
 *
 * The static path (pe_load) keeps the boot behaviour unchanged.  Runtime
 * optional images go through pe_inspect/pe_load_dynamic_at: the caller owns
 * the guest allocation, and this file validates every header, section,
 * relocation and directory before writing into it. */
#include "host.h"
#include "wc3_debug.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if WC3_DEBUG && (WC3_DEBUG_MEMORY || WC3_DEBUG_BOOT)
#define PE_LOG(...) fprintf(stderr, __VA_ARGS__)
#else
#define PE_LOG(...) ((void)0)
#endif

static uint32_t round_up(uint32_t v, uint32_t a)
{
    return (v + a - 1u) & ~(a - 1u);
}

static int pe_file_range(size_t flen, uint64_t off, uint64_t size)
{
    return off <= flen && size <= (uint64_t)flen - off;
}

static int pe_rva_range(const pe_image *img, uint32_t rva, uint32_t size)
{
    return size <= img->span && rva <= img->span - size;
}

static int pe_span_range(uint32_t span, uint32_t rva, uint32_t size)
{
    return size <= span && rva <= span - size;
}

static uint8_t *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        PE_LOG("[pe] cannot open %s\n", path);
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long n = ftell(f);
    if (n <= 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    uint8_t *b = (uint8_t *)malloc((size_t)n);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) {
        PE_LOG("[pe] cannot read %s\n", path);
        free(b);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return b;
}

static int pe_dir_ok(const pe_opt_header32 *opt, uint32_t span,
                     unsigned index, pe_data_dir *out)
{
    *out = (pe_data_dir){0, 0};
    if (index >= 16u) return 0;
    if ((uint32_t)index >= opt->NumberOfRvaAndSizes) return 0;
    *out = opt->DataDirectory[index];
    if (!out->VirtualAddress && !out->Size) return 0;
    if (!out->VirtualAddress || !out->Size) return -1;
    if (out->VirtualAddress >= span || out->Size > span - out->VirtualAddress)
        return -1;
    return 1;
}

/* Validate a PE32 file without mapping it.  This is deliberately stricter
 * than pe_load(): the static boot image is known, while a runtime plugin is
 * untrusted input.  A failure leaves *out zeroed. */
static int pe_validate_file(const uint8_t *file, size_t flen,
                            const char *path, pe_info *out)
{
    (void)path;
    memset(out, 0, sizeof *out);
    if (!file || flen < sizeof(pe_dos_header)) {
        PE_LOG("[pe] %s: truncated DOS header\n", path);
        return -1;
    }

    pe_dos_header dos;
    memcpy(&dos, file, sizeof dos);
    if (dos.e_magic != 0x5A4Du || dos.e_lfanew < 0) {
        PE_LOG("[pe] %s: not MZ\n", path);
        return -1;
    }
    size_t nt_off = (size_t)dos.e_lfanew;
    if (!pe_file_range(flen, nt_off, 4u + sizeof(pe_file_header))) {
        PE_LOG("[pe] %s: bad e_lfanew\n", path);
        return -1;
    }

    uint32_t signature;
    pe_file_header fh;
    memcpy(&signature, file + nt_off, sizeof signature);
    memcpy(&fh, file + nt_off + 4u, sizeof fh);
    if (signature != 0x00004550u || fh.Machine != PE32_MACHINE_I386 ||
        fh.NumberOfSections == 0 || fh.NumberOfSections > 96u) {
        PE_LOG("[pe] %s: not a supported PE32 image\n", path);
        return -1;
    }
    if (fh.SizeOfOptionalHeader < sizeof(pe_opt_header32)) {
        PE_LOG("[pe] %s: optional header too small\n", path);
        return -1;
    }
    size_t opt_off = nt_off + 4u + sizeof fh;
    if (!pe_file_range(flen, opt_off, fh.SizeOfOptionalHeader)) {
        PE_LOG("[pe] %s: truncated optional header\n", path);
        return -1;
    }

    pe_opt_header32 opt;
    memcpy(&opt, file + opt_off, sizeof opt);
    if (opt.Magic != PE32_MAGIC) {
        PE_LOG("[pe] %s: optional magic %04X is not PE32\n", path, opt.Magic);
        return -1;
    }
    if (!opt.SizeOfImage || !opt.SizeOfHeaders ||
        opt.SizeOfHeaders > opt.SizeOfImage ||
        opt.SizeOfHeaders > flen) {
        PE_LOG("[pe] %s: invalid image/header size\n", path);
        return -1;
    }
    if (opt.SectionAlignment < 0x1000u ||
        (opt.SectionAlignment & (opt.SectionAlignment - 1u)) != 0u ||
        opt.FileAlignment < 0x200u ||
        (opt.FileAlignment & (opt.FileAlignment - 1u)) != 0u ||
        opt.FileAlignment > opt.SectionAlignment ||
        (opt.SizeOfImage % opt.SectionAlignment) != 0u) {
        PE_LOG("[pe] %s: invalid PE alignment\n", path);
        return -1;
    }

    uint64_t span64 = ((uint64_t)opt.SizeOfImage + 0xFFFu) & ~0xFFFull;
    if (span64 == 0u || span64 > 0x10000000ull) {
        PE_LOG("[pe] %s: image span %llX is outside the runtime limit\n",
               path, (unsigned long long)span64);
        return -1;
    }
    uint32_t span = (uint32_t)span64;
    if (opt.AddressOfEntryPoint >= span) {
        PE_LOG("[pe] %s: entry outside image\n", path);
        return -1;
    }

    size_t sec_off = opt_off + fh.SizeOfOptionalHeader;
    uint64_t sec_bytes = (uint64_t)fh.NumberOfSections *
                         sizeof(pe_section_header);
    if (sec_bytes > SIZE_MAX || !pe_file_range(flen, sec_off, sec_bytes)) {
        PE_LOG("[pe] %s: truncated section table\n", path);
        return -1;
    }
    if ((uint64_t)sec_off + sec_bytes > opt.SizeOfHeaders) {
        PE_LOG("[pe] %s: section table is outside SizeOfHeaders\n", path);
        return -1;
    }

    uint32_t prev_lo[96], prev_hi[96];
    unsigned prev_n = 0;
    for (unsigned i = 0; i < fh.NumberOfSections; i++) {
        pe_section_header sec;
        memcpy(&sec, file + sec_off + i * sizeof sec, sizeof sec);
        uint64_t vstart = sec.VirtualAddress;
        uint64_t extent = sec.VirtualSize > sec.SizeOfRawData
                              ? sec.VirtualSize : sec.SizeOfRawData;
        if (extent == 0u) continue;
        if (vstart < opt.SizeOfHeaders ||
            vstart + extent > opt.SizeOfImage) {
            PE_LOG("[pe] %s: section %u outside image\n", path, i);
            return -1;
        }
        if (sec.SizeOfRawData &&
            !pe_file_range(flen, sec.PointerToRawData, sec.SizeOfRawData)) {
            PE_LOG("[pe] %s: section %u raw data outside file\n", path, i);
            return -1;
        }
        uint64_t vhi = vstart + extent;
        for (unsigned j = 0; j < prev_n; j++) {
            if (vstart < prev_hi[j] && prev_lo[j] < vhi) {
                PE_LOG("[pe] %s: overlapping sections %u/%u\n", path, i, j);
                return -1;
            }
        }
        prev_lo[prev_n] = (uint32_t)vstart;
        prev_hi[prev_n] = (uint32_t)vhi;
        prev_n++;
    }

    pe_data_dir exp, imp, res, rel, exc, tls, delay;
    if (pe_dir_ok(&opt, span, PE_DIR_EXPORT, &exp) < 0 ||
        pe_dir_ok(&opt, span, PE_DIR_IMPORT, &imp) < 0 ||
        pe_dir_ok(&opt, span, PE_DIR_RESOURCE, &res) < 0 ||
        pe_dir_ok(&opt, span, PE_DIR_BASERELOC, &rel) < 0 ||
        pe_dir_ok(&opt, span, PE_DIR_EXCEPTION, &exc) < 0 ||
        pe_dir_ok(&opt, span, PE_DIR_TLS, &tls) < 0 ||
        pe_dir_ok(&opt, span, PE_DIR_DELAY_IMPORT, &delay) < 0) {
        PE_LOG("[pe] %s: data directory outside image\n", path);
        return -1;
    }

    out->image_base = opt.ImageBase;
    out->span = span;
    out->entry_rva = opt.AddressOfEntryPoint;
    out->size_of_headers = opt.SizeOfHeaders;
    out->section_alignment = opt.SectionAlignment;
    out->file_alignment = opt.FileAlignment;
    out->number_of_sections = fh.NumberOfSections;
    out->import_rva = imp.VirtualAddress;
    out->import_size = imp.Size;
    out->export_rva = exp.VirtualAddress;
    out->export_size = exp.Size;
    out->reloc_rva = rel.VirtualAddress;
    out->reloc_size = rel.Size;
    out->resource_rva = res.VirtualAddress;
    out->resource_size = res.Size;
    out->exception_rva = exc.VirtualAddress;
    out->exception_size = exc.Size;
    out->tls_rva = tls.VirtualAddress;
    out->tls_size = tls.Size;
    out->delay_import_rva = delay.VirtualAddress;
    out->delay_import_size = delay.Size;
    out->has_relocations = out->reloc_rva != 0u && out->reloc_size != 0u;
    return 0;
}

int pe_inspect(const char *path, pe_info *out)
{
    if (!path || !out) return 1;
    size_t flen = 0;
    uint8_t *file = slurp(path, &flen);
    if (!file) return 1;
    int rc = pe_validate_file(file, flen, path, out);
    free(file);
    return rc == 0 ? 0 : 1;
}

int pe_load(const char *path, uint32_t preferred_base, pe_image *out, int allow_relocate)
{
    size_t flen = 0;
    uint8_t *file = slurp(path, &flen);
    if (!file) return 1;
    pe_dos_header *dos = (pe_dos_header *)file;
    if (flen < sizeof *dos || dos->e_magic != 0x5A4D) {
        fprintf(stderr, "[pe] %s: not MZ\n", path); free(file); return 1;
    }
    if ((size_t)dos->e_lfanew + sizeof(pe_nt_headers32) > flen) {
        fprintf(stderr, "[pe] %s: bad e_lfanew\n", path); free(file); return 1;
    }
    pe_nt_headers32 *nt = (pe_nt_headers32 *)(file + dos->e_lfanew);
    if (nt->Signature != 0x00004550 || nt->OptionalHeader.Magic != 0x10B) {
        fprintf(stderr, "[pe] %s: not PE32\n", path); free(file); return 1;
    }
    pe_opt_header32 *opt = &nt->OptionalHeader;
    uint32_t image_base = opt->ImageBase;
    uint32_t span = round_up(opt->SizeOfImage, 0x1000);
    uint32_t base = preferred_base ? preferred_base : image_base;
    if (base != image_base && !allow_relocate) {
        fprintf(stderr, "[pe] %s: requested base %08X != ImageBase %08X\n",
                path, base, image_base);
        free(file); return 1;
    }
    if (!guest_map(base, span)) {
        fprintf(stderr, "[pe] %s: cannot map at %08X (%X bytes)\n", path, base, span);
        free(file); return 1;
    }
    uint32_t hdr = opt->SizeOfHeaders;
    if (hdr > flen) hdr = (uint32_t)flen;
    memcpy((void *)(uintptr_t)guest_host_ptr(base), file, hdr);

    pe_section_header *sec = (pe_section_header *)((uint8_t *)&nt->OptionalHeader
                                                   + nt->FileHeader.SizeOfOptionalHeader);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        uint32_t copy = sec[i].SizeOfRawData;
        if (copy > sec[i].VirtualSize) copy = sec[i].VirtualSize;
        if (copy && (size_t)sec[i].PointerToRawData + copy <= flen)
            memcpy((void *)(uintptr_t)guest_host_ptr(base + sec[i].VirtualAddress),
                   file + sec[i].PointerToRawData, copy);
    }
    int32_t delta = (int32_t)(base - image_base);
    pe_data_dir rel = opt->DataDirectory[PE_DIR_BASERELOC];
    if (delta && rel.VirtualAddress && rel.Size) {
        uint32_t off = 0;
        while (off < rel.Size) {
            pe_base_reloc *blk = (pe_base_reloc *)(uintptr_t)guest_host_ptr(base + rel.VirtualAddress + off);
            if (blk->SizeOfBlock < sizeof *blk) break;
            unsigned n = (blk->SizeOfBlock - (unsigned)sizeof *blk) / 2;
            uint16_t *e = (uint16_t *)(blk + 1);
            for (unsigned i = 0; i < n; i++) {
                uint32_t type = e[i] >> 12, where = e[i] & 0xFFF;
                if (type == PE_REL_HIGHLOW) {
                    uint32_t *p = (uint32_t *)(uintptr_t)guest_host_ptr(base + blk->VirtualAddress + where);
                    *p += (uint32_t)delta;
                }
            }
            off += blk->SizeOfBlock;
        }
    }
    memset(out, 0, sizeof *out);
    out->base = base;
    out->image_base = image_base;
    out->span = span;
    out->entry = base + opt->AddressOfEntryPoint;
    out->import_rva = opt->DataDirectory[PE_DIR_IMPORT].VirtualAddress;
    out->import_size = opt->DataDirectory[PE_DIR_IMPORT].Size;
    out->export_rva = opt->DataDirectory[PE_DIR_EXPORT].VirtualAddress;
    out->export_size = opt->DataDirectory[PE_DIR_EXPORT].Size;
    out->reloc_rva = opt->DataDirectory[PE_DIR_BASERELOC].VirtualAddress;
    out->reloc_size = opt->DataDirectory[PE_DIR_BASERELOC].Size;
    out->resource_rva = opt->DataDirectory[PE_DIR_RESOURCE].VirtualAddress;
    out->resource_size = opt->DataDirectory[PE_DIR_RESOURCE].Size;
    out->stamp = nt->FileHeader.TimeDateStamp;
    out->path = path;
    free(file);
#if WC3_DEBUG && WC3_DEBUG_MEMORY
    fprintf(stderr, "[pe] %s -> %08X, entry %08X, span %X\n",
            path, base, out->entry, span);
#endif
    return 0;
}

/* Copy a validated image into an already mapped/zeroed guest range and apply
 * its HIGHLOW relocations.  The range remains owned by the caller: on failure
 * it must call wc3_guest_image_free() (or guest_unmap()) itself. */
int pe_load_dynamic_at(const char *path, uint32_t base, uint32_t span,
                       pe_image *out)
{
    if (!path || !out || !base || !span) return 1;
    memset(out, 0, sizeof *out);
    if ((base & 0xFFFu) != 0u || (span & 0xFFFu) != 0u) return 1;
    if ((uint64_t)base + span > 0x100000000ull) return 1;

    size_t flen = 0;
    uint8_t *file = slurp(path, &flen);
    if (!file) return 1;

    pe_info info;
    if (pe_validate_file(file, flen, path, &info) != 0) {
        free(file);
        return 1;
    }
    if (info.span > span) {
        PE_LOG("[pe] %s: image span %X does not fit allocation %X\n",
               path, info.span, span);
        free(file);
        return 1;
    }
    if (info.exception_rva || info.tls_rva || info.delay_import_rva) {
        PE_LOG("[pe] %s: TLS/exception/delay-import is not supported\n", path);
        free(file);
        return 1;
    }
    uint32_t delta = base - info.image_base;
    if (delta != 0u && !info.has_relocations) {
        PE_LOG("[pe] %s: rebase to %08X needs relocations\n", path, base);
        free(file);
        return 1;
    }

    uint8_t *guest = (uint8_t *)(uintptr_t)guest_host_ptr(base);
    if (!guest) {
        free(file);
        return 1;
    }

    memcpy(guest, file, info.size_of_headers);

    pe_dos_header dos;
    memcpy(&dos, file, sizeof dos);
    size_t nt_off = (size_t)dos.e_lfanew;
    pe_file_header fh;
    memcpy(&fh, file + nt_off + 4u, sizeof fh);
    size_t opt_off = nt_off + 4u + sizeof fh;
    size_t sec_off = opt_off + fh.SizeOfOptionalHeader;
    for (unsigned i = 0; i < fh.NumberOfSections; i++) {
        pe_section_header sec;
        memcpy(&sec, file + sec_off + i * sizeof sec, sizeof sec);
        uint32_t copy = sec.SizeOfRawData;
        if (sec.VirtualSize && copy > sec.VirtualSize) copy = sec.VirtualSize;
        if (copy) {
            memcpy(guest + sec.VirtualAddress,
                   file + sec.PointerToRawData, copy);
        }
    }

    if (info.reloc_rva && info.reloc_size) {
        uint32_t off = 0;
        while (off < info.reloc_size) {
            uint32_t blk_rva = info.reloc_rva + off;
            if (!pe_span_range(info.span, blk_rva,
                               (uint32_t)sizeof(pe_base_reloc))) {
                goto bad;
            }
            pe_base_reloc blk;
            memcpy(&blk, guest + blk_rva, sizeof blk);
            if (blk.SizeOfBlock < sizeof blk ||
                blk.SizeOfBlock > info.reloc_size - off ||
                ((blk.SizeOfBlock - (uint32_t)sizeof blk) & 1u) != 0u) {
                goto bad;
            }
            unsigned n = (blk.SizeOfBlock - (unsigned)sizeof blk) / 2u;
            for (unsigned i = 0; i < n; i++) {
                uint16_t e;
                uint32_t entry_rva = blk_rva + (uint32_t)sizeof blk + i * 2u;
                if (!pe_span_range(info.span, entry_rva, 2u)) {
                    goto bad;
                }
                memcpy(&e, guest + entry_rva, sizeof e);
                uint32_t type = e >> 12;
                uint32_t where = e & 0x0FFFu;
                if (type == PE_REL_ABSOLUTE) continue;
                if (type != PE_REL_HIGHLOW) goto bad;
                uint64_t target64 = (uint64_t)blk.VirtualAddress + where;
                if (target64 > 0xFFFFFFFFull) goto bad;
                uint32_t target = (uint32_t)target64;
                if ((target & 3u) != 0u ||
                    !pe_span_range(info.span, target, 4u)) {
                    goto bad;
                }
                if (delta != 0u) {
                    uint32_t old;
                    memcpy(&old, guest + target, sizeof old);
                    old += delta;
                    memcpy(guest + target, &old, sizeof old);
                }
            }
            off += blk.SizeOfBlock;
        }
        if (off != info.reloc_size) goto bad;
    }

    memset(out, 0, sizeof *out);
    out->base = base;
    out->image_base = info.image_base;
    out->span = info.span;
    out->entry = info.entry_rva ? base + info.entry_rva : 0;
    out->import_rva = info.import_rva;
    out->import_size = info.import_size;
    out->export_rva = info.export_rva;
    out->export_size = info.export_size;
    out->reloc_rva = info.reloc_rva;
    out->reloc_size = info.reloc_size;
    out->resource_rva = info.resource_rva;
    out->resource_size = info.resource_size;
    out->stamp = fh.TimeDateStamp;
    out->path = path;
    free(file);
    PE_LOG("[pe] dynamic %s -> %08X, entry %08X, span %X\n",
           path, base, out->entry, span);
    return 0;

bad:
    memset(out, 0, sizeof *out);
    free(file);
    PE_LOG("[pe] %s: malformed relocation table\n", path);
    return 1;
}

static const pe_export_dir *export_dir(const pe_image *img)
{
    if (!img->export_rva) return NULL;
    if (!pe_rva_range(img, img->export_rva, (uint32_t)sizeof(pe_export_dir)))
        return NULL;
    return (const pe_export_dir *)(uintptr_t)guest_host_ptr(
        img->base + img->export_rva);
}

int pe_validate_exports(const pe_image *img)
{
    if (!img || !img->export_rva) return 1;
    if (!pe_rva_range(img, img->export_rva, img->export_size) ||
        img->export_size < sizeof(pe_export_dir)) {
        return 0;
    }
    const pe_export_dir *d = export_dir(img);
    if (!d) return 0;
    uint32_t max_items = img->span / 4u;
    if (d->NumberOfFunctions > max_items || d->NumberOfNames > max_items)
        return 0;
    if (d->NumberOfFunctions &&
        (!d->AddressOfFunctions ||
         !pe_rva_range(img, d->AddressOfFunctions,
                       d->NumberOfFunctions * (uint32_t)sizeof(uint32_t))))
        return 0;
    if (d->NumberOfNames &&
        (!d->AddressOfNames || !d->AddressOfNameOrdinals ||
         !pe_rva_range(img, d->AddressOfNames,
                       d->NumberOfNames * (uint32_t)sizeof(uint32_t)) ||
         !pe_rva_range(img, d->AddressOfNameOrdinals,
                       d->NumberOfNames * (uint32_t)sizeof(uint16_t))))
        return 0;

    const uint32_t *funcs = d->NumberOfFunctions
        ? (const uint32_t *)(uintptr_t)guest_host_ptr(
              img->base + d->AddressOfFunctions)
        : NULL;
    const uint32_t *names = d->NumberOfNames
        ? (const uint32_t *)(uintptr_t)guest_host_ptr(
              img->base + d->AddressOfNames)
        : NULL;
    const uint16_t *ords = d->NumberOfNames
        ? (const uint16_t *)(uintptr_t)guest_host_ptr(
              img->base + d->AddressOfNameOrdinals)
        : NULL;

    for (uint32_t i = 0; i < d->NumberOfFunctions; i++) {
        uint32_t rva = funcs[i];
        if (rva && rva >= img->span) return 0;
        /* A function RVA inside the export directory is a forwarder string.
         * This loader does not resolve forwarders, so reject the image rather
         * than publishing an export that cannot be called. */
        if (rva >= img->export_rva &&
            rva < img->export_rva + img->export_size)
            return 0;
    }
    for (uint32_t i = 0; i < d->NumberOfNames; i++) {
        if (ords[i] >= d->NumberOfFunctions) return 0;
        if (!names[i] || names[i] >= img->span) return 0;
        uint32_t left = img->span - names[i];
        if (!memchr((const uint8_t *)(uintptr_t)guest_host_ptr(
                        img->base + names[i]), 0, left))
            return 0;
    }
    return 1;
}

uint32_t pe_export(const pe_image *img, const char *name)
{
    const pe_export_dir *d = export_dir(img);
    if (!d) return 0;
    const uint32_t *funcs = (const uint32_t *)(uintptr_t)guest_host_ptr(img->base + d->AddressOfFunctions);
    const uint32_t *names = (const uint32_t *)(uintptr_t)guest_host_ptr(img->base + d->AddressOfNames);
    const uint16_t *ords = (const uint16_t *)(uintptr_t)guest_host_ptr(img->base + d->AddressOfNameOrdinals);
    for (uint32_t i = 0; i < d->NumberOfNames; i++) {
        const char *n = (const char *)(uintptr_t)guest_host_ptr(img->base + names[i]);
        if (strcmp(n, name) == 0) {
            if (ords[i] >= d->NumberOfFunctions) return 0;
            uint32_t rva = funcs[ords[i]];
            if (!rva) return 0;
            if (rva >= img->export_rva && rva < img->export_rva + img->export_size) {
                fprintf(stderr, "[pe] %s: forwarder export %s ignored\n", img->path, name);
                return 0;
            }
            return img->base + rva;
        }
    }
    return 0;
}

uint32_t pe_export_ordinal(const pe_image *img, uint16_t ordinal)
{
    const pe_export_dir *d = export_dir(img);
    if (!d) return 0;
    if (ordinal < d->Base) return 0;
    uint32_t index = (uint32_t)ordinal - d->Base;
    if (index >= d->NumberOfFunctions) return 0;
    const uint32_t *funcs = (const uint32_t *)(uintptr_t)guest_host_ptr(img->base + d->AddressOfFunctions);
    uint32_t rva = funcs[index];
    if (!rva) return 0;
    if (rva >= img->export_rva && rva < img->export_rva + img->export_size) {
        fprintf(stderr, "[pe] %s: forwarder ordinal %u ignored\n", img->path, ordinal);
        return 0;
    }
    return img->base + rva;
}

/* ---- resources: STRINGTABLE ---------------------------------------- */

typedef struct {
    uint32_t Characteristics;
    uint32_t TimeDateStamp;
    uint16_t MajorVersion, MinorVersion;
    uint16_t NumberOfNamedEntries, NumberOfIdEntries;
} res_dir;

typedef struct {
    uint32_t Name;          /* high bit set -> offset to a name string */
    uint32_t OffsetToData;  /* high bit set -> offset to a subdirectory */
} res_dir_entry;

typedef struct {
    uint32_t OffsetToData;  /* RVA */
    uint32_t Size;
    uint32_t CodePage;
    uint32_t Reserved;
} res_data_entry;

#define RT_STRING 6

/* Read a structure from the declared resource directory.  Offsets are
 * relative to resource_rva and must stay inside resource_size. */
static int res_read(const pe_image *img, uint32_t off, void *out, size_t n)
{
    if (!img || !out || off > img->resource_size ||
        n > (size_t)(img->resource_size - off))
        return 0;
    uint64_t rva = (uint64_t)img->resource_rva + off;
    if (rva > 0xFFFFFFFFull ||
        !pe_rva_range(img, (uint32_t)rva, (uint32_t)n))
        return 0;
    memcpy(out, (const void *)(uintptr_t)guest_host_ptr(
                     img->base + (uint32_t)rva), n);
    return 1;
}

static int res_string_ok(const pe_image *img, uint32_t off)
{
    if (off >= img->resource_size) return 0;
    uint32_t left = img->resource_size - off;
    uint64_t rva = (uint64_t)img->resource_rva + off;
    if (rva > 0xFFFFFFFFull) return 0;
    const char *s = (const char *)(uintptr_t)guest_host_ptr(
        img->base + (uint32_t)rva);
    return memchr(s, 0, left) != NULL;
}

/* Validate the whole resource tree before pe_string_resource can walk it.
 * Depth and entry budget bound cycles and malformed fan-out. */
static int res_validate_dir(const pe_image *img, uint32_t off, unsigned depth,
                            uint32_t *budget)
{
    if (depth > 8u) return 0;
    res_dir d;
    if (!res_read(img, off, &d, sizeof d)) return 0;
    uint32_t total = (uint32_t)d.NumberOfNamedEntries +
                     (uint32_t)d.NumberOfIdEntries;
    if (total > *budget) return 0;
    *budget -= total;
    uint64_t entries_off = (uint64_t)off + sizeof d;
    if (entries_off + (uint64_t)total * sizeof(res_dir_entry) >
        img->resource_size)
        return 0;
    for (uint32_t i = 0; i < total; i++) {
        res_dir_entry e;
        if (!res_read(img, (uint32_t)(entries_off +
                                      (uint64_t)i * sizeof e),
                      &e, sizeof e))
            return 0;
        if (e.Name & 0x80000000u) {
            if (!res_string_ok(img, e.Name & 0x7FFFFFFFu)) return 0;
        }
        if (e.OffsetToData & 0x80000000u) {
            if (!res_validate_dir(img, e.OffsetToData & 0x7FFFFFFFu,
                                  depth + 1u, budget))
                return 0;
        } else {
            res_data_entry de;
            if (!res_read(img, e.OffsetToData, &de, sizeof de)) return 0;
            if (de.Size &&
                (!de.OffsetToData ||
                 !pe_rva_range(img, de.OffsetToData, de.Size)))
                return 0;
        }
    }
    return 1;
}

int pe_validate_resources(const pe_image *img)
{
    if (!img) return 0;
    if (!img->resource_rva && !img->resource_size) return 1;
    if (!img->resource_rva || !img->resource_size) return 0;
    if (!pe_rva_range(img, img->resource_rva, img->resource_size)) return 0;
    uint32_t budget = img->resource_size / sizeof(res_dir_entry) + 1u;
    return res_validate_dir(img, 0, 0, &budget);
}

/* Walk type -> name -> language and return the data entry, or NULL. */
static const res_data_entry *res_find(const pe_image *img, unsigned type,
                                      unsigned name)
{
    if (!img->resource_rva || !img->resource_size) return NULL;
    uint32_t root = img->base + img->resource_rva;
    const res_dir *d = (const res_dir *)(uintptr_t)guest_host_ptr(root);
    const res_dir_entry *e = (const res_dir_entry *)(d + 1);

    const res_dir *found = NULL;
    unsigned total = d->NumberOfNamedEntries + d->NumberOfIdEntries;
    for (unsigned i = 0; i < total; i++) {
        if (!(e[i].Name & 0x80000000u) && (e[i].Name & 0xFFFFu) == type &&
            (e[i].OffsetToData & 0x80000000u)) {
            found = (const res_dir *)(uintptr_t)guest_host_ptr(root + (e[i].OffsetToData & 0x7FFFFFFFu));
            break;
        }
    }
    if (!found) return NULL;

    d = found;
    e = (const res_dir_entry *)(d + 1);
    total = d->NumberOfNamedEntries + d->NumberOfIdEntries;
    found = NULL;
    for (unsigned i = 0; i < total; i++) {
        if (!(e[i].Name & 0x80000000u) && (e[i].Name & 0xFFFFu) == name &&
            (e[i].OffsetToData & 0x80000000u)) {
            found = (const res_dir *)(uintptr_t)guest_host_ptr(root + (e[i].OffsetToData & 0x7FFFFFFFu));
            break;
        }
    }
    if (!found) return NULL;

    d = found;
    e = (const res_dir_entry *)(d + 1);
    total = d->NumberOfNamedEntries + d->NumberOfIdEntries;
    if (!total) return NULL;
    /* The language level is a leaf: a subdirectory here is not a data entry
     * and must not be interpreted as one. */
    if (e[0].OffsetToData & 0x80000000u) return NULL;
    /* First language is enough: the launcher's messages are the same text. */
    return (const res_data_entry *)(uintptr_t)guest_host_ptr(root + e[0].OffsetToData);
}

int pe_string_resource(const pe_image *img, unsigned id, char *out, size_t cap)
{
    if (!img || !out || cap < 2) return 0;
    out[0] = 0;
    if (!img->resource_rva || !img->resource_size) return 0;
    const res_data_entry *de = res_find(img, RT_STRING, (id >> 4) + 1);
    if (!de) return 0;
    if (!pe_rva_range(img, de->OffsetToData, de->Size)) return 0;

    const uint8_t *blk = (const uint8_t *)(uintptr_t)guest_host_ptr(img->base + de->OffsetToData);
    uint32_t size = de->Size;
    unsigned want = id & 15;
    uint32_t off = 0;
    for (unsigned i = 0; i < 16 && off + 2 <= size; i++) {
        uint16_t len = (uint16_t)(blk[off] | (blk[off + 1] << 8));
        off += 2;
        if (off + (uint32_t)len * 2 > size) return 0;
        if (i == want) {
            size_t o = 0;
            for (uint16_t k = 0; k < len && o + 1 < cap; k++) {
                uint16_t w = (uint16_t)(blk[off + k * 2] | (blk[off + k * 2 + 1] << 8));
                out[o++] = (w < 0x80) ? (char)w : '?';   /* ASCII subset */
            }
            out[o] = 0;
            return (int)o;
        }
        off += (uint32_t)len * 2;
    }
    return 0;
}

int pe_bind_imports(const pe_image *img,
                    uint32_t (*resolve)(const char *, const char *, uint16_t, void *),
                    void *user) {
    if (!img->import_rva) return 0;
    unsigned bound = 0, missing = 0;
    pe_import_descriptor *d = (pe_import_descriptor *)(uintptr_t)guest_host_ptr(img->base + img->import_rva);
    for (; d->Name; d++) {
        const char *dll = (const char *)(uintptr_t)guest_host_ptr(img->base + d->Name);
        uint32_t *ilt = (uint32_t *)(uintptr_t)guest_host_ptr(img->base
                        + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
        uint32_t *iat = (uint32_t *)(uintptr_t)guest_host_ptr(img->base + d->FirstThunk);
        for (; *ilt; ilt++, iat++) {
            uint32_t va = 0;
            if (*ilt & PE_ORDINAL_FLAG) {
                va = resolve(dll, NULL, (uint16_t)(*ilt & 0xFFFF), user);
                if (!va) { fprintf(stderr, "[pe] %s: unresolved %s#%u\n",
                                   img->path, dll, *ilt & 0xFFFF); missing++; }
            } else {
                const char *nm = (const char *)(uintptr_t)guest_host_ptr(img->base + *ilt + 2);
                va = resolve(dll, nm, 0, user);
                if (!va) { fprintf(stderr, "[pe] %s: unresolved %s!%s\n",
                                   img->path, dll, nm); missing++; }
            }
            if (va) bound++;
            *iat = va;
        }
    }
#if WC3_DEBUG && WC3_DEBUG_MEMORY
    fprintf(stderr, "[pe] %s: bound %u imports, %u unresolved\n", img->path, bound, missing);
#else
    (void)bound;
#endif
    return (int)missing;
}

static int pe_string_in_image(const pe_image *img, uint32_t rva,
                              const char **out)
{
    if (!pe_rva_range(img, rva, 1u)) return 0;
    const char *s = (const char *)(uintptr_t)guest_host_ptr(img->base + rva);
    size_t left = img->span - rva;
    if (!memchr(s, 0, left)) return 0;
    *out = s;
    return 1;
}

int pe_bind_imports_strict(const pe_image *img,
                           uint32_t (*resolve)(const char *, const char *,
                                               uint16_t, void *),
                           void *user)
{
    if (!img || !resolve) return -1;
    if (!img->import_rva) return 0;
    if (!pe_rva_range(img, img->import_rva, (uint32_t)sizeof(pe_import_descriptor)))
        return -1;

    uint32_t desc_rva = img->import_rva;
    uint32_t descriptors = 0;
    unsigned bound = 0, missing = 0;
    for (;;) {
        if (img->import_size &&
            desc_rva - img->import_rva + sizeof(pe_import_descriptor) >
                img->import_size)
            return -1;
        if (!pe_rva_range(img, desc_rva,
                          (uint32_t)sizeof(pe_import_descriptor)))
            return -1;
        pe_import_descriptor desc;
        memcpy(&desc, (const void *)(uintptr_t)guest_host_ptr(
                          img->base + desc_rva), sizeof desc);
        if (!desc.Name) break;
        if (++descriptors > img->span / sizeof(pe_import_descriptor))
            return -1;

        const char *dll = NULL;
        if (!pe_string_in_image(img, desc.Name, &dll) || !dll[0])
            return -1;
        if (!desc.FirstThunk ||
            !pe_rva_range(img, desc.FirstThunk, (uint32_t)sizeof(uint32_t)))
            return -1;
        uint32_t ilt_rva = desc.OriginalFirstThunk
                               ? desc.OriginalFirstThunk : desc.FirstThunk;
        if (!pe_rva_range(img, ilt_rva, (uint32_t)sizeof(uint32_t)))
            return -1;

        uint32_t index = 0;
        for (;;) {
            uint32_t ilt_off = index * (uint32_t)sizeof(uint32_t);
            if (!pe_rva_range(img, ilt_rva + ilt_off,
                              (uint32_t)sizeof(uint32_t)) ||
                !pe_rva_range(img, desc.FirstThunk + ilt_off,
                              (uint32_t)sizeof(uint32_t)))
                return -1;
            uint32_t ilt;
            memcpy(&ilt, (const void *)(uintptr_t)guest_host_ptr(
                             img->base + ilt_rva + ilt_off), sizeof ilt);
            if (!ilt) break;
            if (++index > img->span / sizeof(uint32_t)) return -1;

            uint32_t va = 0;
            if (ilt & PE_ORDINAL_FLAG) {
                va = resolve(dll, NULL, (uint16_t)(ilt & 0xFFFFu), user);
            } else {
                uint32_t name_rva = ilt & ~PE_ORDINAL_FLAG;
                const char *name = NULL;
                if (!name_rva || !pe_rva_range(img, name_rva, 2u) ||
                    !pe_string_in_image(img, name_rva + 2u, &name))
                    return -1;
                va = resolve(dll, name, 0, user);
            }
            if (va) bound++;
            else missing++;
            memcpy((void *)(uintptr_t)guest_host_ptr(
                       img->base + desc.FirstThunk + ilt_off),
                   &va, sizeof va);
        }
        desc_rva += sizeof(pe_import_descriptor);
    }
    PE_LOG("[pe] %s: strict bound %u imports, %u unresolved\n",
           img->path, bound, missing);
    (void)bound;
    return (int)missing;
}
