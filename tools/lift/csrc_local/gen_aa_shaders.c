/* gen_aa_shaders.c - C replacement for tools/gen_aa_shaders.py.
 *
 *   gen_aa_shaders --luts-c PATH [--root DIR]
 *   gen_aa_shaders [--root DIR]
 *
 * Emits the SMAA lookup-table C source (no external tools), or regenerates
 * the SPIR-V headers and aggregator using glslangValidator.
 */
#include "subproc.h"
#include "tool_path.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char *data;
    size_t len, cap;
} sbuf;

static void sb_init(sbuf *b)
{
    b->cap = 256;
    b->len = 0;
    b->data = malloc(b->cap);
    if (!b->data) {
        fprintf(stderr, "gen_aa_shaders: out of memory\n");
        exit(2);
    }
    b->data[0] = 0;
}

static void sb_reserve(sbuf *b, size_t extra)
{
    if (b->len + extra + 1 > b->cap) {
        while (b->len + extra + 1 > b->cap) b->cap *= 2;
        b->data = realloc(b->data, b->cap);
        if (!b->data) {
            fprintf(stderr, "gen_aa_shaders: out of memory\n");
            exit(2);
        }
    }
}

static void sb_puts(sbuf *b, const char *s)
{
    size_t n = strlen(s);
    sb_reserve(b, n);
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = 0;
}

static void sb_putn(sbuf *b, const char *s, size_t n)
{
    sb_reserve(b, n);
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = 0;
}

typedef struct {
    const char *name;
    const char *src;
    const char *macro;
    const char *header;
} shader;

static const shader SHADERS[] = {
    {"aa_fullscreen_vert_spv", "aa_fullscreen.vert",
     "AA_FULLSCREEN_VERT_SPV_SIZE", "aa_shaders_fullscreen_vert.h"},
    {"aa_fxaa_depth_frag_spv", "aa_fxaa_depth.frag",
     "AA_FXAA_DEPTH_FRAG_SPV_SIZE", "aa_shaders_fxaa_depth_frag.h"},
    {"aa_smaa_edges_frag_spv", "aa_smaa_edges.frag",
     "AA_SMAA_EDGES_FRAG_SPV_SIZE", "aa_shaders_smaa_edges_frag.h"},
    {"aa_smaa_weights_frag_spv", "aa_smaa_weights.frag",
     "AA_SMAA_WEIGHTS_FRAG_SPV_SIZE", "aa_shaders_smaa_weights_frag.h"},
    {"aa_smaa_blend_frag_spv", "aa_smaa_blend.frag",
     "AA_SMAA_BLEND_FRAG_SPV_SIZE", "aa_shaders_smaa_blend_frag.h"},
    {"present_grid_frag_spv", "present_grid.frag",
     "PRESENT_GRID_FRAG_SPV_SIZE", "aa_shaders_present_grid_frag.h"},
};
#define NSHADERS (sizeof SHADERS / sizeof SHADERS[0])

static int write_text(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "gen_aa_shaders: cannot write %s: %s\n", path,
                strerror(errno));
        return -1;
    }
    if (fwrite(text, 1, strlen(text), f) != strlen(text) ||
        fclose(f) != 0) {
        fprintf(stderr, "gen_aa_shaders: cannot write %s\n", path);
        return -1;
    }
    return 0;
}

static unsigned char *read_bin(const char *path, size_t *len)
{
    size_t n = 0;
    char *data = wc3_read_file(path, &n);
    if (!data) {
        fprintf(stderr, "missing %s\n", path);
        return NULL;
    }
    *len = n;
    return (unsigned char *)data;
}

static void emit_u32(sbuf *b, const char *name, const unsigned char *data,
                     size_t len)
{
    size_t nw = len / 4, i;
    char line[256];
    sb_puts(b, "static const uint32_t ");
    sb_puts(b, name);
    sb_puts(b, "[] = {\n");
    for (i = 0; i < nw; i += 8) {
        size_t j, end = i + 8 < nw ? i + 8 : nw;
        size_t o = 0;
        o += (size_t)snprintf(line + o, sizeof line - o, "    ");
        for (j = i; j < end; j++) {
            uint32_t w = (uint32_t)data[j * 4] |
                         ((uint32_t)data[j * 4 + 1] << 8) |
                         ((uint32_t)data[j * 4 + 2] << 16) |
                         ((uint32_t)data[j * 4 + 3] << 24);
            o += (size_t)snprintf(line + o, sizeof line - o, "%s0x%08xu",
                                  j == i ? "" : ", ", w);
        }
        o += (size_t)snprintf(line + o, sizeof line - o, ",\n");
        sb_putn(b, line, o);
    }
    sb_puts(b, "};");
}

static void emit_u8(sbuf *b, const char *name, const unsigned char *data,
                    size_t len, int external)
{
    size_t i;
    char line[512];
    sb_puts(b, external ? "const uint8_t " : "static const uint8_t ");
    sb_puts(b, name);
    sb_puts(b, "[] = {\n");
    for (i = 0; i < len; i += 16) {
        size_t j, end = i + 16 < len ? i + 16 : len;
        size_t o = 0;
        o += (size_t)snprintf(line + o, sizeof line - o, "    ");
        for (j = i; j < end; j++)
            o += (size_t)snprintf(line + o, sizeof line - o, "%s0x%02xu",
                                  j == i ? "" : ", ", data[j]);
        o += (size_t)snprintf(line + o, sizeof line - o, ",\n");
        sb_putn(b, line, o);
    }
    sb_puts(b, "};");
}

static int read_luts(const char *root, unsigned char **area, size_t *alen,
                     unsigned char **search, size_t *slen)
{
    char dir[4096], path[4096];
    snprintf(dir, sizeof dir, "%s/runtime/gfx/android/shaders", root);
    snprintf(path, sizeof path, "%s/smaa_area_rgba.bin", dir);
    *area = read_bin(path, alen);
    if (!*area) return -1;
    snprintf(path, sizeof path, "%s/smaa_search_rgba.bin", dir);
    *search = read_bin(path, slen);
    if (!*search) {
        free(*area);
        return -1;
    }
    if (*alen != (size_t)160 * 560 * 4) {
        fprintf(stderr, "area texture must be 160x560 RGBA\n");
        free(*area);
        free(*search);
        return -1;
    }
    if (*slen != (size_t)64 * 16 * 4) {
        fprintf(stderr, "search texture must be 64x16 RGBA\n");
        free(*area);
        free(*search);
        return -1;
    }
    return 0;
}

static int write_luts_c(const char *path, const char *root)
{
    unsigned char *area = NULL, *search = NULL;
    size_t alen = 0, slen = 0;
    sbuf b;
    char dir[4096];
    const char *slash;
    if (read_luts(root, &area, &alen, &search, &slen) != 0) return 1;
    sb_init(&b);
    sb_puts(&b, "/* AUTO-GENERATED by tools/gen_aa_shaders.py --luts-c. Do not edit. */\n");
    sb_puts(&b, "#include <stdint.h>\n\n");
    emit_u8(&b, "aa_smaa_area_rgba", area, alen, 1);
    sb_puts(&b, "\n\n");
    emit_u8(&b, "aa_smaa_search_rgba", search, slen, 1);
    sb_puts(&b, "\n");
    snprintf(dir, sizeof dir, "%s", path);
    slash = strrchr(dir, '/');
#ifdef _WIN32
    {
        const char *bs = strrchr(dir, '\\');
        if (bs && (!slash || bs > slash)) slash = bs;
    }
#endif
    if (slash) {
        char parent[4096];
        size_t n = (size_t)(slash - dir);
        if (n >= sizeof parent) n = sizeof parent - 1;
        memcpy(parent, dir, n);
        parent[n] = 0;
        if (n > 0 && wc3_mkdir_p(parent) != 0) {
            fprintf(stderr, "gen_aa_shaders: cannot create %s\n", parent);
            free(b.data);
            free(area);
            free(search);
            return 1;
        }
    }
    if (write_text(path, b.data) != 0) {
        free(b.data);
        free(area);
        free(search);
        return 1;
    }
    printf("aa_smaa_area_rgba             %6zu bytes\n", alen);
    printf("aa_smaa_search_rgba           %6zu bytes\n", slen);
    free(b.data);
    free(area);
    free(search);
    return 0;
}

static int compile_shader(const char *shader_dir, const char *src,
                          const char *out, unsigned char **data, size_t *len)
{
    char srcpath[4096], outpath[4096];
    char *argv[8];
    char *so = NULL, *se = NULL;
    int rc;
    snprintf(srcpath, sizeof srcpath, "%s/%s", shader_dir, src);
    snprintf(outpath, sizeof outpath, "%s/%s.spv", shader_dir, src);
    argv[0] = (char *)"glslangValidator";
    argv[1] = (char *)"-V";
    argv[2] = (char *)"--target-env";
    argv[3] = (char *)"vulkan1.0";
    argv[4] = (char *)"-o";
    argv[5] = outpath;
    argv[6] = srcpath;
    argv[7] = NULL;
    rc = wc3_run_capture(argv, &so, &se);
    if (rc != 0) {
        if (so) fputs(so, stderr);
        if (se) fputs(se, stderr);
        fprintf(stderr, "glslangValidator failed for %s\n", src);
        free(so);
        free(se);
        return -1;
    }
    free(so);
    free(se);
    (void)out;
    *data = read_bin(outpath, len);
    return *data ? 0 : -1;
}

static int write_spv_header(const char *root, const shader *sh,
                            const unsigned char *data, size_t len)
{
    char path[4096], guard[256];
    size_t i, o = 0, n = strlen(sh->header);
    sbuf b;
    for (i = 0; i < n && o + 1 < sizeof guard; i++) {
        char c = sh->header[i];
        if (c == '.') c = '_';
        else if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        guard[o++] = c;
    }
    guard[o] = 0;
    sb_init(&b);
    {
        char head[512];
        snprintf(head, sizeof head,
                 "/* AUTO-GENERATED from %s. Do not edit. */\n"
                 "#ifndef WC3_GFX_ANDROID_%s\n"
                 "#define WC3_GFX_ANDROID_%s\n"
                 "#include <stdint.h>\n\n",
                 sh->src, guard, guard);
        sb_puts(&b, head);
    }
    emit_u32(&b, sh->name, data, len);
    {
        char tail[512];
        snprintf(tail, sizeof tail,
                 "\n#define %s %zu\n\n#endif /* WC3_GFX_ANDROID_%s */\n",
                 sh->macro, len, guard);
        sb_puts(&b, tail);
    }
    snprintf(path, sizeof path, "%s/runtime/gfx/android/%s", root,
             sh->header);
    if (write_text(path, b.data) != 0) {
        free(b.data);
        return -1;
    }
    free(b.data);
    return 0;
}

static int write_aggregator(const char *root, size_t alen, size_t slen)
{
    char path[4096];
    sbuf b;
    size_t i;
    sb_init(&b);
    sb_puts(&b,
            "/* AUTO-GENERATED from the SPIR-V files in runtime/gfx/android/shaders\n"
            " * and the reference SMAA AreaTex/SearchTex (see shaders/upstream).\n"
            " * Do not edit. */\n"
            "#ifndef WC3_GFX_ANDROID_AA_SHADERS_H\n"
            "#define WC3_GFX_ANDROID_AA_SHADERS_H\n"
            "#include <stdint.h>\n\n");
    for (i = 0; i < NSHADERS; i++) {
        char line[256];
        snprintf(line, sizeof line, "#include \"%s\"\n",
                 SHADERS[i].header);
        sb_puts(&b, line);
    }
    {
        char body[512];
        snprintf(body, sizeof body,
                 "\n"
                 "/* The SMAA lookup tables are generated into the build from the\n"
                 " * canonical .bin files, so this header only repeats their sizes. */\n"
                 "extern const uint8_t aa_smaa_area_rgba[];\n"
                 "#define AA_SMAA_AREA_RGBA_SIZE %zu\n"
                 "extern const uint8_t aa_smaa_search_rgba[];\n"
                 "#define AA_SMAA_SEARCH_RGBA_SIZE %zu\n\n"
                 "#endif /* WC3_GFX_ANDROID_AA_SHADERS_H */\n",
                 alen, slen);
        sb_puts(&b, body);
    }
    snprintf(path, sizeof path, "%s/runtime/gfx/android/aa_shaders.h", root);
    if (write_text(path, b.data) != 0) {
        free(b.data);
        return -1;
    }
    free(b.data);
    return 0;
}

int main(int argc, char **argv)
{
    const char *luts = NULL;
    const char *root_arg = NULL;
    char root[4096], shader_dir[4096];
    unsigned char *area = NULL, *search = NULL;
    unsigned char *spv[NSHADERS];
    size_t alen = 0, slen = 0, spvlen[NSHADERS];
    size_t i;
    int rc = 0;
    for (i = 1; i < (size_t)argc; i++) {
        if (strcmp(argv[i], "--luts-c") == 0 && i + 1 < (size_t)argc)
            luts = argv[++i];
        else if (strcmp(argv[i], "--root") == 0 && i + 1 < (size_t)argc)
            root_arg = argv[++i];
        else {
            fprintf(stderr, "usage: gen_aa_shaders [--luts-c PATH] [--root DIR]\n");
            return 2;
        }
    }
    if (root_arg) {
        if (wc3_path_resolve(root_arg, root, sizeof root) != 0) return 2;
    } else if (wc3_repo_root(argv[0], root, sizeof root) != 0) {
        fprintf(stderr, "gen_aa_shaders: cannot locate repository root\n");
        return 2;
    }
    if (luts) return write_luts_c(luts, root);
    if (read_luts(root, &area, &alen, &search, &slen) != 0) return 1;
    snprintf(shader_dir, sizeof shader_dir, "%s/runtime/gfx/android/shaders",
             root);
    memset(spv, 0, sizeof spv);
    for (i = 0; i < NSHADERS; i++) {
        if (compile_shader(shader_dir, SHADERS[i].src, NULL, &spv[i],
                           &spvlen[i]) != 0) {
            rc = 1;
            goto out;
        }
    }
    for (i = 0; i < NSHADERS; i++) {
        if (write_spv_header(root, &SHADERS[i], spv[i], spvlen[i]) != 0) {
            rc = 1;
            goto out;
        }
    }
    if (write_aggregator(root, alen, slen) != 0) {
        rc = 1;
        goto out;
    }
    for (i = 0; i < NSHADERS; i++)
        printf("%-28s %6zu bytes\n", SHADERS[i].name, spvlen[i]);
    printf("aa_smaa_area_rgba             %6zu bytes\n", alen);
    printf("aa_smaa_search_rgba           %6zu bytes\n", slen);
out:
    for (i = 0; i < NSHADERS; i++) free(spv[i]);
    free(area);
    free(search);
    return rc;
}
