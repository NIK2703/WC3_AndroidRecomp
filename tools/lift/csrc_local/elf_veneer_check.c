/* elf_veneer_check.c - verify LLD Cortex-A53 erratum 843419 veneers survived
 * BOLT as 8-byte `ldr; b` functions.
 *
 *   elf_veneer_check <elf>
 *
 * Exit 0 and print the verified count, or exit 1 with a diagnostic.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t rd16(const unsigned char *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const unsigned char *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static void cname(const unsigned char *tab, size_t len, uint32_t off,
                  char *out, size_t cap)
{
    size_t i = 0;
    out[0] = 0;
    if (off >= len) return;
    while (off + i < len && tab[off + i] && i + 1 < cap) {
        unsigned char c = tab[off + i];
        out[i] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
        i++;
    }
    out[i] = 0;
}

typedef struct {
    uint64_t off;
    uint64_t addr;
    uint64_t size;
    uint64_t entsize;
    uint32_t type, link;
} shdr;

int main(int argc, char **argv)
{
    FILE *f;
    unsigned char *data;
    long fsize;
    size_t len, i;
    uint64_t shoff, shnum, shstrndx;
    unsigned entsize;
    shdr *shdrs = NULL;
    int total = 0;
    char bad[4][256];
    int nbad = 0;
    if (argc != 2) {
        fprintf(stderr, "usage: elf_veneer_check <elf>\n");
        return 2;
    }
    f = fopen(argv[1], "rb");
    if (!f) {
        fprintf(stderr, "cannot open %s\n", argv[1]);
        return 2;
    }
    if (fseek(f, 0, SEEK_END) != 0 ||
        (fsize = ftell(f)) < 0) {
        fclose(f);
        fprintf(stderr, "cannot size %s\n", argv[1]);
        return 2;
    }
    rewind(f);
    len = (size_t)fsize;
    data = malloc(len ? len : 1);
    if (!data || fread(data, 1, len, f) != len) {
        fclose(f);
        free(data);
        fprintf(stderr, "cannot read %s\n", argv[1]);
        return 2;
    }
    fclose(f);
    if (len < 64 || data[0] != 0x7f || data[1] != 'E' || data[2] != 'L' ||
        data[3] != 'F' || data[4] != 2) {
        fprintf(stderr, "not ELF64\n");
        free(data);
        return 1;
    }
    shoff = rd64(data + 0x28);
    entsize = rd16(data + 0x3a);
    shnum = rd16(data + 0x3c);
    shstrndx = rd16(data + 0x3e);
    if (entsize != 64 || shnum == 0 || shstrndx >= shnum) {
        fprintf(stderr, "bad ELF section headers\n");
        free(data);
        return 1;
    }
    if (shoff > len || shnum > (len - shoff) / 64) {
        fprintf(stderr, "bad ELF section headers\n");
        free(data);
        return 1;
    }
    shdrs = calloc((size_t)shnum, sizeof *shdrs);
    if (!shdrs) {
        free(data);
        return 2;
    }
    for (i = 0; i < (size_t)shnum; i++) {
        const unsigned char *p = data + shoff + (uint64_t)i * 64;
        shdrs[i].type = rd32(p + 4);
        shdrs[i].addr = rd64(p + 0x10);
        shdrs[i].off = rd64(p + 0x18);
        shdrs[i].size = rd64(p + 0x20);
        shdrs[i].link = rd32(p + 0x28);
        shdrs[i].entsize = rd64(p + 0x38);
    }
    if (shdrs[shstrndx].off > len ||
        shdrs[shstrndx].size > len - shdrs[shstrndx].off) {
        fprintf(stderr, "bad ELF section headers\n");
        free(shdrs);
        free(data);
        return 1;
    }
    for (i = 0; i < (size_t)shnum; i++) {
        shdr *sh = &shdrs[i];
        uint64_t off;
        if (sh->type != 2) continue; /* SHT_SYMTAB */
        if (sh->entsize != 24 || sh->link >= shnum) {
            fprintf(stderr, "bad symtab\n");
            free(shdrs);
            free(data);
            return 1;
        }
        if (sh->off > len || sh->size > len - sh->off) {
            fprintf(stderr, "bad symtab\n");
            free(shdrs);
            free(data);
            return 1;
        }
        {
            const shdr *strsh = &shdrs[sh->link];
            if (strsh->off > len || strsh->size > len - strsh->off) {
                fprintf(stderr, "bad symtab\n");
                free(shdrs);
                free(data);
                return 1;
            }
            for (off = 0; off + 24 <= sh->size; off += 24) {
                const unsigned char *sym = data + sh->off + off;
                uint32_t st_name = rd32(sym);
                uint16_t st_shndx = rd16(sym + 6);
                uint64_t st_value = rd64(sym + 8);
                uint64_t st_size = rd64(sym + 16);
                char name[256];
                const char *prefix = "__CortexA53843419_";
                size_t plen = strlen(prefix);
                cname(data + strsh->off, (size_t)strsh->size, st_name, name,
                      sizeof name);
                if (strncmp(name, prefix, plen) != 0) continue;
                total++;
                if (st_size != 8 || st_shndx >= shnum) {
                    if (nbad < 4)
                        snprintf(bad[nbad++], 256, "%s: size %llu at %#llx",
                                 name, (unsigned long long)st_size,
                                 (unsigned long long)st_value);
                    continue;
                }
                {
                    const shdr *sec = &shdrs[st_shndx];
                    uint64_t foff;
                    uint32_t w0, w1;
                    if (st_value < sec->addr ||
                        st_value - sec->addr >= sec->size) {
                        if (nbad < 4)
                            snprintf(bad[nbad++], 256,
                                     "%s: outside file", name);
                        continue;
                    }
                    foff = sec->off + (st_value - sec->addr);
                    if (foff < sec->off || foff > len || len - foff < 8) {
                        if (nbad < 4)
                            snprintf(bad[nbad++], 256,
                                     "%s: outside file", name);
                        continue;
                    }
                    w0 = rd32(data + foff);
                    w1 = rd32(data + foff + 4);
                    if (((w1 & 0xfc000000u) != 0x14000000u) ||
                        ((w0 & 0x9f000000u) == 0x90000000u) ||
                        ((w0 & 0xfffffc1fu) == 0xd61f0000u)) {
                        if (nbad < 4)
                            snprintf(bad[nbad++], 256, "%s: %08x %08x",
                                     name, w0, w1);
                    }
                }
            }
        }
    }
    free(shdrs);
    free(data);
    if (nbad) {
        fprintf(stderr, "unsafe linker veneers after BOLT: ");
        for (i = 0; i < (size_t)nbad && i < 4; i++)
            fprintf(stderr, "%s%s", i ? ", " : "", bad[i]);
        fprintf(stderr, "\n");
        return 1;
    }
    printf("[app] bolt     %d cortex-a53 veneers verified 8-byte ldr+b\n",
           total);
    return 0;
}
