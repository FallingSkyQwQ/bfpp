#include "bfpp/source.h"
#include "bfpp/platform.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

char *read_source(const char *path)
{
    FILE *f = !strcmp(path, "-") ? stdin : fopen(path, "rb");
    size_t n = 0, cap = 8192;
    char *buf;
    if (!f) {
        fprintf(stderr, "bfpp: cannot open '%s': %s\n", path, strerror(errno));
        exit(1);
    }
    if (f == stdin) set_binary_mode(stdin);
    buf = xmalloc(cap + 1);
    for (;;) {
        size_t got = fread(buf + n, 1, cap - n, f);
        n += got;
        if (ferror(f)) {
            fprintf(stderr, "bfpp: read error on '%s'\n", path);
            exit(1);
        }
        if (feof(f)) break;
        if (n == cap) {
            if (cap >= MAX_SOURCE_BYTES) {
                /* Exactly 64 MiB is allowed, but not a byte more. */
                int extra = fgetc(f);
                if (extra == EOF && !ferror(f)) break;
                fprintf(stderr, "bfpp: source exceeds %u bytes\n", MAX_SOURCE_BYTES);
                exit(1);
            }
            cap *= 2;
            buf = xrealloc(buf, cap + 1);
        }
    }
    if (f != stdin) fclose(f);
    if (memchr(buf, '\0', n))
        compile_error(1, "NUL byte in source (use \\0 inside a string literal)");
    if (n >= 3 && (unsigned char)buf[0] == 0xef &&
        (unsigned char)buf[1] == 0xbb && (unsigned char)buf[2] == 0xbf) {
        n -= 3;
        memmove(buf, buf + 3, n);
    }
    buf[n] = '\0';
    return buf;
}
