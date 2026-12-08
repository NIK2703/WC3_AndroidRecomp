/* JSON string escaping shared by the x86aot S1 C tools.
 *
 * On Windows every path carries backslashes.  Printing them raw produces a
 * document no strict parser accepts, so every tool that writes a manifest
 * goes through this one function instead of `%s`. */
#ifndef X86AOT_JSON_OUT_H
#define X86AOT_JSON_OUT_H

#include <stdio.h>

/* Write the body of a JSON string; the caller supplies the quotes. */
static void json_string(FILE *f, const char *text)
{
    for (const unsigned char *p = (const unsigned char *)text; *p != 0; ++p) {
        switch (*p) {
        case '"':
            fputs("\\\"", f);
            break;
        case '\\':
            fputs("\\\\", f);
            break;
        case '\b':
            fputs("\\b", f);
            break;
        case '\f':
            fputs("\\f", f);
            break;
        case '\n':
            fputs("\\n", f);
            break;
        case '\r':
            fputs("\\r", f);
            break;
        case '\t':
            fputs("\\t", f);
            break;
        default:
            if (*p < 0x20)
                fprintf(f, "\\u%04X", (unsigned)*p);
            else
                fputc(*p, f);
            break;
        }
    }
}

#endif /* X86AOT_JSON_OUT_H */
