/* Zip: libarchive reads and decrypts it. A zip split in .z01 parts gets its index rewritten, so that the
 * joined parts read as one file. */

#include "arc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAIL_MAX (66 * 1024)
#define CD_MAX   (512LL * 1024 * 1024)

static uint64_t le(const uint8_t *p, int n)
{
    uint64_t v = 0;
    for (int i = 0; i < n; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static void put_le(uint8_t *p, uint64_t v, int n)
{
    for (int i = 0; i < n; i++) p[i] = (uint8_t)(v >> (8 * i));
}

int arc_zip(arc_t *a, char *err, size_t errn)
{
    int nparts = arc_parts(a)->n, code = ARC_BAD;
    long long raw = arc_part_start(a, nparts), tail = raw < TAIL_MAX ? raw : TAIL_MAX;
    uint8_t *t = malloc((size_t)tail + 1), *cd = NULL, *ncd = NULL;
    const uint8_t *e = NULL;
    if (!t || arc_raw_read(a, t, tail, raw - tail) != tail) goto done;
    for (long long i = tail - 22; i >= 0 && !e; i--)
        if (!memcmp(t + i, "PK\5\6", 4)) e = t + i;
    if (!e) {
        snprintf(err, errn, "the file is cut short, or the last part is missing");
        code = ARC_MISSING;
        goto done;
    }
    uint64_t disk = le(e + 4, 2), cd_disk = le(e + 6, 2), count = le(e + 10, 2), size = le(e + 12, 4), off = le(e + 16, 4);
    if (e - t >= 20 && !memcmp(e - 20, "PK\6\7", 4)) {
        uint8_t z[56];
        uint64_t zdisk = le(e - 20 + 4, 4), zoff = le(e - 20 + 8, 8);
        long long base = zdisk < (uint64_t)nparts ? arc_part_start(a, (int)zdisk) : 0;
        if (arc_raw_read(a, z, 56, base + (long long)zoff) != 56 || memcmp(z, "PK\6\6", 4)) goto done;
        disk = le(z + 16, 4);
        cd_disk = le(z + 20, 4);
        count = le(z + 32, 8);
        size = le(z + 40, 8);
        off = le(z + 48, 8);
    }
    /* Parts cut with a hex knife (.zip.001) say disk 0: joined, they are the original file */
    int spanned = disk > 0;
    if (spanned && disk + 1 != (uint64_t)nparts) {
        snprintf(err, errn, "this zip has %llu parts and %d are here", (unsigned long long)disk + 1, nparts);
        code = ARC_MISSING;
        goto done;
    }
    long long cd_at = (spanned ? arc_part_start(a, (int)cd_disk) : 0) + (long long)off;
    if (size > (uint64_t)CD_MAX || cd_at < 0 || cd_at + (long long)size > raw || !(cd = malloc((size_t)size + 1)) ||
        arc_raw_read(a, cd, (long long)size, cd_at) != (long long)size)
        goto done;
    if (spanned && !(ncd = malloc((size_t)size + (size_t)count * 32 + 200))) goto done;
    size_t w = 0, p = 0;
    for (uint64_t i = 0; i < count; i++) {
        if (p + 46 > size || memcmp(cd + p, "PK\1\2", 4)) goto done;
        const uint8_t *h = cd + p;
        size_t nl = le(h + 28, 2), xl = le(h + 30, 2), cl = le(h + 32, 2);
        if (p + 46 + nl + xl + cl > size) goto done;
        uint64_t comp = le(h + 20, 4), unp = le(h + 24, 4), dsk = le(h + 34, 2), loc = le(h + 42, 4);
        const uint8_t *x = h + 46 + nl, *xe = x + xl;
        for (const uint8_t *q = x; q + 4 <= xe;) {
            size_t len = le(q + 2, 2);
            if (q + 4 + len > xe) break;
            if (le(q, 2) == 1) {
                const uint8_t *v = q + 4, *ve = v + len;
                if (unp == 0xFFFFFFFF && v + 8 <= ve) { unp = le(v, 8); v += 8; }
                if (comp == 0xFFFFFFFF && v + 8 <= ve) { comp = le(v, 8); v += 8; }
                if (loc == 0xFFFFFFFF && v + 8 <= ve) { loc = le(v, 8); v += 8; }
                if (dsk == 0xFFFF && v + 4 <= ve) dsk = le(v, 4);
            }
            q += 4 + len;
        }
        if (!arc_count(a, (long long)unp, NULL)) goto done;
        if (spanned) {
            if (dsk >= (uint64_t)nparts) goto done;
            uint8_t *o = ncd + w;
            memcpy(o, h, 46 + nl);
            size_t ox = 46 + nl;
            /* sizes and place always in the 64-bit record */
            put_le(o + 20, 0xFFFFFFFF, 4);
            put_le(o + 24, 0xFFFFFFFF, 4);
            put_le(o + 34, 0, 2);
            put_le(o + 42, 0xFFFFFFFF, 4);
            put_le(o + ox, 1, 2);
            put_le(o + ox + 2, 24, 2);
            put_le(o + ox + 4, unp, 8);
            put_le(o + ox + 12, comp, 8);
            put_le(o + ox + 20, (uint64_t)arc_part_start(a, (int)dsk) + loc, 8);
            ox += 28;
            size_t nx = 28;
            for (const uint8_t *q = x; q + 4 <= xe;) {
                size_t len = le(q + 2, 2);
                if (q + 4 + len > xe) break;
                if (le(q, 2) != 1) {
                    memcpy(o + ox, q, 4 + len);
                    ox += 4 + len;
                    nx += 4 + len;
                }
                q += 4 + len;
            }
            put_le(o + 30, nx, 2);
            put_le(o + 32, 0, 2);
            w += ox;
        }
        p += 46 + nl + xl + cl;
    }
    if (!spanned) {
        code = arc_put_raw(a, 0, raw) ? ARC_OK : ARC_IO;
        goto done;
    }
    uint8_t *z = ncd + w;
    memset(z, 0, 98);
    memcpy(z, "PK\6\6", 4);
    put_le(z + 4, 44, 8);
    put_le(z + 12, 45, 2);
    put_le(z + 14, 45, 2);
    put_le(z + 24, count, 8);
    put_le(z + 32, count, 8);
    put_le(z + 40, w, 8);
    put_le(z + 48, (uint64_t)cd_at, 8);
    memcpy(z + 56, "PK\6\7", 4);
    put_le(z + 64, (uint64_t)cd_at + w, 8);
    put_le(z + 72, 1, 4);
    memcpy(z + 76, "PK\5\6", 4);
    put_le(z + 84, 0xFFFF, 2);
    put_le(z + 86, 0xFFFF, 2);
    put_le(z + 88, 0xFFFFFFFF, 4);
    put_le(z + 92, 0xFFFFFFFF, 4);
    code = arc_put_raw(a, 0, cd_at) && arc_put_mem(a, ncd, w + 98) ? ARC_OK : ARC_IO;
done:
    free(t);
    free(cd);
    free(ncd);
    return code;
}
