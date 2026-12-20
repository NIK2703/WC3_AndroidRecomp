/* Small helpers used by tools/dist/pc_tunnel.sh.
 *
 * C replacement for the inline Python the tunnel script used for socket
 * probing, JSON shaping, PowerShell key encoding and CRLF conversion.
 */
#include "dist_common.h"
#include "jval.h"
#include "net_util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#define PT_IS_WINDOWS 1
#define PT_UNLINK _unlink
#else
#include <unistd.h>
#define PT_IS_WINDOWS 0
#define PT_UNLINK unlink
#endif

static char *xstrdup(const char *s)
{
    size_t n = strlen(s);
    char *d = malloc(n + 1);
    if (!d) exit(2);
    memcpy(d, s, n + 1);
    return d;
}

/* Decode UTF-8 with replacement (like Python str(bytes, "utf-8", "replace"))
 * and append UTF-16LE code units. */
static void utf16le_append(const unsigned char *s, size_t len,
                           unsigned char **out, size_t *on, size_t *ocap)
{
    size_t i = 0;
    while (i < len) {
        unsigned long cp;
        size_t need = 0, adv = 1;
        unsigned char c = s[i];
        if (c < 0x80) {
            cp = c;
        } else if ((c & 0xE0) == 0xC0) {
            cp = c & 0x1F;
            need = 1;
        } else if ((c & 0xF0) == 0xE0) {
            cp = c & 0x0F;
            need = 2;
        } else if ((c & 0xF8) == 0xF0) {
            cp = c & 0x07;
            need = 3;
        } else {
            cp = 0xFFFD;
        }
        if (need > 0) {
            size_t j;
            int bad = 0;
            if (i + need >= len) {
                cp = 0xFFFD;
                adv = len - i;
                need = 0;
            } else {
                for (j = 0; j < need; j++) {
                    unsigned char cc = s[i + 1 + j];
                    if ((cc & 0xC0) != 0x80) {
                        bad = 1;
                        break;
                    }
                    cp = (cp << 6) | (cc & 0x3F);
                }
                if (bad ||
                    (need == 1 && cp < 0x80) ||
                    (need == 2 && (cp < 0x800 ||
                                   (cp >= 0xD800 && cp <= 0xDFFF))) ||
                    (need == 3 && (cp < 0x10000 || cp > 0x10FFFF))) {
                    cp = 0xFFFD;
                } else {
                    adv = 1 + need;
                }
            }
        }
        i += adv;
        {
            unsigned short u[2];
            size_t n = 0; /* number of UTF-16 code units, not bytes */
            size_t k;
            if (cp <= 0xFFFF) {
                u[n++] = (unsigned short)cp;
            } else {
                unsigned long v = cp - 0x10000;
                u[n++] = (unsigned short)(0xD800 + (v >> 10));
                u[n++] = (unsigned short)(0xDC00 + (v & 0x3FF));
            }
            if (*on + n * 2 > *ocap) {
                size_t cap = *ocap ? *ocap * 2 : 256;
                while (cap < *on + n * 2) cap *= 2;
                *out = realloc(*out, cap);
                if (!*out) exit(2);
                *ocap = cap;
            }
            for (k = 0; k < n; k++) {
                (*out)[(*on)++] = (unsigned char)(u[k] & 0xFF);
                (*out)[(*on)++] = (unsigned char)(u[k] >> 8);
            }
        }
    }
}

static char *base64_encode(const unsigned char *data, size_t len)
{
    static const char tab[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t out_len = ((len + 2) / 3) * 4;
    char *out = malloc(out_len + 1);
    size_t i = 0, o = 0;
    if (!out) exit(2);
    while (i + 3 <= len) {
        unsigned long v = ((unsigned long)data[i] << 16) |
                          ((unsigned long)data[i + 1] << 8) | data[i + 2];
        out[o++] = tab[(v >> 18) & 63];
        out[o++] = tab[(v >> 12) & 63];
        out[o++] = tab[(v >> 6) & 63];
        out[o++] = tab[v & 63];
        i += 3;
    }
    if (i < len) {
        unsigned long v = (unsigned long)data[i] << 16;
        if (i + 1 < len) v |= (unsigned long)data[i + 1] << 8;
        out[o++] = tab[(v >> 18) & 63];
        out[o++] = tab[(v >> 12) & 63];
        out[o++] = (i + 1 < len) ? tab[(v >> 6) & 63] : '=';
        out[o++] = '=';
    }
    out[o] = 0;
    return out;
}

static int cmd_free_port(void)
{
    int port = 0;
    if (wc3_net_free_loopback_port(&port) != 0) return 1;
    printf("%d\n", port);
    return 0;
}

static int cmd_port_open(const char *arg)
{
    char *end = NULL;
    long v;
    if (!arg || !*arg) return 1;
    errno = 0;
    v = strtol(arg, &end, 10);
    if (errno || !end || *end || v < 0 || v > 65535) return 1;
    return wc3_net_probe_loopback((int)v, 0.5) ? 0 : 1;
}

static int cmd_json_address(void)
{
    size_t len = 0;
    char *data = wc3_read_stdin_all(&len);
    char err[256];
    Jv *root;
    const Jv *addr;
    if (!data) return 1;
    root = jv_parse(data, len, err, sizeof err);
    free(data);
    if (!root) {
        fprintf(stderr, "json-address: %s\n", err);
        return 1;
    }
    addr = jv_get(root, "address");
    if (!addr) {
        fprintf(stderr, "json-address: missing address\n");
        jv_free(root);
        return 1;
    }
    if (jv_is_str(addr)) {
        fwrite(addr->str ? addr->str : "", 1, addr->len, stdout);
        fputc('\n', stdout);
    } else if (addr->type == JV_NULL) {
        fputs("None\n", stdout);
    } else if (addr->type == JV_BOOL) {
        fputs(addr->boolean ? "True\n" : "False\n", stdout);
    } else {
        char *dump = jv_dump(addr, -1, 0);
        printf("%s\n", dump ? dump : "");
        free(dump);
    }
    jv_free(root);
    return 0;
}

static int cmd_resolve_json(const char *address)
{
    char *q = wc3_json_quote_ascii_dup(address ? address : "",
                                      strlen(address ? address : ""));
    const char *family = strchr(address ? address : "", ':') ? "ipv6" : "ipv4";
    int rc;
    if (!q) return 1;
    rc = printf("{\"address\": %s, \"family\": \"%s\"}\n", q, family) < 0;
    free(q);
    return rc;
}

static int cmd_key_script(const char *pubkey)
{
    static const char tmpl[] =
        "$ErrorActionPreference='Stop'\n"
        "$key = '%s'\n"
        "function Add-Key([string]$File, [bool]$Admin) {\n"
        "    $dir = Split-Path -Parent $File\n"
        "    New-Item -ItemType Directory -Force -Path $dir | Out-Null\n"
        "    if (-not (Test-Path -LiteralPath $File)) {\n"
        "        New-Item -ItemType File -Path $File | Out-Null\n"
        "    }\n"
        "    $lines = @(Get-Content -LiteralPath $File -ErrorAction SilentlyContinue)\n"
        "    if ($lines -notcontains $key) {\n"
        "        Add-Content -LiteralPath $File -Value $key -Encoding ascii\n"
        "    }\n"
        "    if ($Admin) {\n"
        "        icacls $File /inheritance:r /grant:r \"*S-1-5-32-544:(F)\" \"*S-1-5-18:(F)\" | Out-Null\n"
        "    } else {\n"
        "        icacls $File /inheritance:r /grant:r \"$($env:USERNAME):(R)\" \"*S-1-5-18:(R)\" | Out-Null\n"
        "    }\n"
        "    if ($LASTEXITCODE -ne 0) { throw \"icacls failed for $File\" }\n"
        "}\n"
        "$installed = $false\n"
        "$adminDir = ''\n"
        "if ($env:ProgramData) { $adminDir = Join-Path $env:ProgramData 'ssh' }\n"
        "if ($adminDir -and (Test-Path -LiteralPath $adminDir)) {\n"
        "    try {\n"
        "        Add-Key (Join-Path $adminDir 'administrators_authorized_keys') $true\n"
        "        $installed = $true\n"
        "    } catch {}\n"
        "}\n"
        "if ($env:USERPROFILE) {\n"
        "    try {\n"
        "        Add-Key (Join-Path $env:USERPROFILE '.ssh\\authorized_keys') $false\n"
        "        $installed = $true\n"
        "    } catch {}\n"
        "}\n"
        "if (-not $installed) { exit 1 }\n"
        "exit 0\n";
    size_t klen = pubkey ? strlen(pubkey) : 0;
    size_t i, escaped_len = klen, j = 0;
    char *escaped, *script;
    unsigned char *utf16 = NULL;
    size_t u16len = 0, u16cap = 0;
    char *b64;
    if (!pubkey) pubkey = "";
    for (i = 0; i < klen; i++)
        if (pubkey[i] == '\'') escaped_len += 2;
    escaped = malloc(escaped_len + 1);
    if (!escaped) exit(2);
    for (i = 0; i < klen; i++) {
        if (pubkey[i] == '\'') {
            escaped[j++] = '\'';
            escaped[j++] = '\'';
        } else {
            escaped[j++] = pubkey[i];
        }
    }
    escaped[j] = 0;
    {
        size_t need = sizeof tmpl + escaped_len + 16;
        script = malloc(need);
        if (!script) exit(2);
        snprintf(script, need, tmpl, escaped);
    }
    free(escaped);
    utf16le_append((const unsigned char *)script, strlen(script), &utf16,
                   &u16len, &u16cap);
    free(script);
    b64 = base64_encode(utf16, u16len);
    free(utf16);
    printf("%s\n", b64);
    free(b64);
    return 0;
}

static unsigned char *read_file_all(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    unsigned char *buf = NULL;
    size_t len = 0, cap = 0;
    if (!f) return NULL;
    for (;;) {
        size_t n;
        if (len == cap) {
            size_t nc = cap ? cap * 2 : 4096;
            unsigned char *nb = realloc(buf, nc);
            if (!nb) {
                fclose(f);
                free(buf);
                return NULL;
            }
            buf = nb;
            cap = nc;
        }
        n = fread(buf + len, 1, cap - len, f);
        len += n;
        if (n == 0) {
            if (ferror(f)) {
                fclose(f);
                free(buf);
                return NULL;
            }
            break;
        }
    }
    fclose(f);
    *out_len = len;
    return buf;
}

static int cmd_crlf(const char *path)
{
    size_t len = 0, i, o = 0;
    unsigned char *in, *out;
    FILE *f;
    if (!path) return 1;
    in = read_file_all(path, &len);
    if (!in) {
        fprintf(stderr, "crlf: cannot read %s\n", path);
        return 1;
    }
    out = malloc(len * 2 + 1);
    if (!out) exit(2);
    /* replace(b"\r\n", b"\n").replace(b"\n", b"\r\n") */
    for (i = 0; i < len; i++) {
        if (in[i] == '\r' && i + 1 < len && in[i + 1] == '\n') i++;
        if (in[i] == '\n') {
            out[o++] = '\r';
            out[o++] = '\n';
        } else {
            out[o++] = in[i];
        }
    }
    free(in);
    f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "crlf: cannot write %s\n", path);
        free(out);
        return 1;
    }
    if (o && fwrite(out, 1, o, f) != o) {
        fclose(f);
        free(out);
        return 1;
    }
    fclose(f);
    free(out);
    return 0;
}

typedef struct {
    char *key;
    char *value;
} StateEntry;

static int state_cmp(const void *a, const void *b)
{
    const StateEntry *x = a, *y = b;
    return strcmp(x->key, y->key);
}

static int cmd_state_json(void)
{
    size_t len = 0;
    char *data = wc3_read_stdin_all(&len);
    size_t pos = 0, n = 0, cap = 0;
    StateEntry *entries = NULL;
    size_t i;
    if (!data) return 1;
    while (pos < len) {
        size_t start = pos;
        size_t end;
        char *line;
        char *eq;
        while (pos < len && data[pos] != '\n') pos++;
        end = pos;
        if (pos < len && data[pos] == '\n') pos++;
        if (end > start && data[end - 1] == '\r') end--;
        line = malloc(end - start + 1);
        if (!line) exit(2);
        memcpy(line, data + start, end - start);
        line[end - start] = 0;
        eq = strchr(line, '=');
        if (!eq) {
            free(line);
            continue;
        }
        *eq = 0;
        {
            const char *value = eq + 1;
            size_t vcap = strlen(value) + 1;
            char *word = malloc(vcap);
            int r;
            if (!word) exit(2);
            r = wc3_shlex_first(value, word, vcap);
            if (r < 0) {
                fprintf(stderr, "state-json: unmatched quote in %s\n", line);
                free(word);
                free(line);
                free(data);
                for (i = 0; i < n; i++) {
                    free(entries[i].key);
                    free(entries[i].value);
                }
                free(entries);
                return 1;
            }
            if (r == 0) word[0] = 0;
            for (i = 0; i < n; i++) {
                if (strcmp(entries[i].key, line) == 0) break;
            }
            if (i < n) {
                free(entries[i].value);
                entries[i].value = word;
            } else {
                if (n == cap) {
                    size_t nc = cap ? cap * 2 : 16;
                    StateEntry *ne = realloc(entries, nc * sizeof *ne);
                    if (!ne) exit(2);
                    entries = ne;
                    cap = nc;
                }
                entries[n].key = xstrdup(line);
                entries[n].value = word;
                n++;
            }
        }
        free(line);
    }
    free(data);
    qsort(entries, n, sizeof *entries, state_cmp);
    if (n == 0) {
        printf("{}\n");
    } else {
        fputc('{', stdout);
        for (i = 0; i < n; i++) {
            char *qk = wc3_json_quote_ascii_dup(entries[i].key,
                                                strlen(entries[i].key));
            char *qv = wc3_json_quote_ascii_dup(entries[i].value,
                                                strlen(entries[i].value));
            if (i) fputs(", ", stdout);
            printf("%s: %s", qk, qv);
            free(qk);
            free(qv);
        }
        fputs("}\n", stdout);
    }
    for (i = 0; i < n; i++) {
        free(entries[i].key);
        free(entries[i].value);
    }
    free(entries);
    return 0;
}

int main(int argc, char **argv)
{
    const char *cmd;
#if PT_IS_WINDOWS
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    if (argc < 2) {
        fprintf(stderr,
                "usage: pc_tunnel_tool "
                "{free-port|port-open <port>|json-address|resolve-json <addr>|"
                "key-script <pubkey>|crlf <file>|state-json}\n");
        return 2;
    }
    cmd = argv[1];
    if (strcmp(cmd, "free-port") == 0) return cmd_free_port();
    if (strcmp(cmd, "port-open") == 0) {
        if (argc < 3) return 2;
        return cmd_port_open(argv[2]);
    }
    if (strcmp(cmd, "json-address") == 0) return cmd_json_address();
    if (strcmp(cmd, "resolve-json") == 0) {
        if (argc < 3) return 2;
        return cmd_resolve_json(argv[2]);
    }
    if (strcmp(cmd, "key-script") == 0) {
        if (argc < 3) return 2;
        return cmd_key_script(argv[2]);
    }
    if (strcmp(cmd, "crlf") == 0) {
        if (argc < 3) return 2;
        return cmd_crlf(argv[2]);
    }
    if (strcmp(cmd, "state-json") == 0) return cmd_state_json();
    fprintf(stderr, "pc_tunnel_tool: unknown command: %s\n", cmd);
    return 2;
}
