#include "arc.h"

#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <mbedtls/aes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_PARTS 2000

struct arc_cipher {
    mbedtls_aes_context aes;
    uint8_t iv[16];
    long long *off, *len;
    int n;
    long long total;
    arc_cipher_t *next;
};

enum { SEG_MEM, SEG_RAW, SEG_CIPHER };

typedef struct {
    int kind;
    long long start, len, off;
    uint8_t *mem;
    arc_cipher_t *c;
} seg_t;

struct arc {
    arc_parts_t parts;
    long long *start;
    long long raw_size;
    seg_t *seg;
    int nseg, last;
    long long size;
    arc_cipher_t *ciphers;
    long long unpacked, largest;
    int unknown, pack;
    uint8_t *tmp;
    arc_mac_t *mac;
    int nmac;
};

/* ---------------------------------------------------------------- parts on disk */

static int has_suffix(const char *s, const char *suffix)
{
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && strcasecmp(s + a - b, suffix) == 0;
}

static int digits_at(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (!isdigit((unsigned char)s[i])) return 0;
    return 1;
}

/* A file of the folder whose name matches ignoring case */
static int find_file(const char *dir, const char *name, char *out)
{
    snprintf(out, ARC_PATH, "%s/%s", dir, name);
    if (smb_is_path(out)) {
        smb_stat_t st;
        if (smb_stat(out, &st) && !st.dir) return 1;
        smb_entry_t *se = malloc(sizeof(*se) * 512);
        char err[64];
        int cnt = se ? smb_list(dir, se, 512, err, sizeof(err)) : -1, found = 0;
        for (int i = 0; i < cnt && !found; i++) {
            if (strcasecmp(se[i].name, name) == 0) {
                snprintf(out, ARC_PATH, "%s/%s", dir, se[i].name);
                found = 1;
            }
        }
        free(se);
        return found;
    }
    struct stat st;
    if (stat(out, &st) == 0) return 1;
    DIR *d = opendir(dir);
    struct dirent *e;
    int found = 0;
    while (d && !found && (e = readdir(d)) != NULL)
        if (strcasecmp(e->d_name, name) == 0) {
            snprintf(out, ARC_PATH, "%s/%s", dir, e->d_name);
            found = 1;
        }
    if (d) closedir(d);
    return found;
}

static int add_part(arc_parts_t *p, const char *path)
{
    if (p->n >= MAX_PARTS) return 0;
    void *np = realloc(p->path, sizeof(*p->path) * (size_t)(p->n + 1));
    if (!np) return 0;
    p->path = np;
    snprintf(p->path[p->n++], ARC_PATH, "%s", path);
    return 1;
}

/* Adds the files fmt(i) makes for i = first, first+1... Says which one is missing when a later one exists. */
static int add_series(arc_parts_t *p, const char *dir, const char *stem, const char *fmt, int width, int first, char *err,
                      size_t errn)
{
    char name[600], path[ARC_PATH], suffix[32];
    int i = first, missing = -1;
    for (; i < first + MAX_PARTS; i++) {
        snprintf(suffix, sizeof(suffix), fmt, width, i);
        snprintf(name, sizeof(name), "%s%s", stem, suffix);
        if (find_file(dir, name, path)) {
            if (missing >= 0) {
                snprintf(err, errn, "part %d is missing: %s", missing - first + 1, name);
                snprintf(suffix, sizeof(suffix), fmt, width, missing);
                snprintf(err, errn, "part %d is missing: %s%s", missing - first + 1, stem, suffix);
                return 0;
            }
            if (!add_part(p, path)) return 0;
        } else {
            if (missing >= 0 && i > missing + 20) break;
            if (missing < 0) missing = i;
        }
    }
    return 1;
}

static int find_parts(const char *path, arc_parts_t *p, char *err, size_t errn)
{
    char dir[ARC_PATH], name[600], stem[600], first[ARC_PATH];
    const char *slash = strrchr(path, '/');
    if (!slash) return 0;
    snprintf(dir, sizeof(dir), "%.*s", (int)(slash - path), path);
    snprintf(name, sizeof(name), "%s", slash + 1);
    size_t n = strlen(name);

    /* name.part07.rar */
    if (has_suffix(name, ".rar")) {
        size_t e = n - 4, b = e;
        while (b > 0 && isdigit((unsigned char)name[b - 1])) b--;
        if (b < e && b >= 5 && strncasecmp(name + b - 5, ".part", 5) == 0) {
            snprintf(stem, sizeof(stem), "%.*s", (int)b, name);
            if (!add_series(p, dir, stem, "%0*d.rar", (int)(e - b), 1, err, errn)) return 0;
            if (p->n == 0) snprintf(err, errn, "part 1 is missing: %s%0*d.rar", stem, (int)(e - b), 1);
            return p->n > 0;
        }
    }
    /* name.rar, name.r00, name.r01... up to s99 */
    int is_r = n > 4 && name[n - 4] == '.' && strchr("rRsS", name[n - 3]) && digits_at(name + n - 2, 2);
    if (has_suffix(name, ".rar") || is_r) {
        snprintf(stem, sizeof(stem), "%.*s", (int)(n - 4), name);
        snprintf(name, sizeof(name), "%s.rar", stem);
        if (!find_file(dir, name, first)) {
            snprintf(err, errn, "part 1 is missing: %s", name);
            return 0;
        }
        if (!add_part(p, first) || !add_series(p, dir, stem, ".r%0*d", 2, 0, err, errn)) return 0;
        return p->n < 101 || add_series(p, dir, stem, ".s%0*d", 2, 0, err, errn);
    }
    /* name.zip.001, name.7z.001 */
    if (n > 4 && name[n - 4] == '.' && digits_at(name + n - 3, 3)) {
        snprintf(stem, sizeof(stem), "%.*s", (int)(n - 3), name);
        if (!add_series(p, dir, stem, "%0*d", 3, 1, err, errn)) return 0;
        if (p->n == 0) snprintf(err, errn, "part 1 is missing: %s001", stem);
        return p->n > 0;
    }
    /* name.z01, name.z02, ... name.zip */
    int is_z = n > 4 && name[n - 4] == '.' && strchr("zZ", name[n - 3]) && digits_at(name + n - 2, 2);
    if (is_z || has_suffix(name, ".zip")) {
        snprintf(stem, sizeof(stem), "%.*s", (int)(n - 4), name);
        snprintf(name, sizeof(name), "%s.zip", stem);
        if (!find_file(dir, name, first)) {
            snprintf(err, errn, "the last part is missing: %s", name);
            return 0;
        }
        return add_series(p, dir, stem, ".z%0*d", 2, 1, err, errn) && add_part(p, first);
    }
    return add_part(p, path);
}

/* ---------------------------------------------------------------- reading */

long long arc_part_start(const arc_t *a, int part)
{
    return part < a->parts.n ? a->start[part] : a->raw_size;
}

long long arc_raw_read(arc_t *a, void *buf, long long n, long long off)
{
    long long got = 0;
    int lo = 0, hi = a->parts.n - 1;
    if (off < 0 || off >= a->raw_size) return 0;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (a->start[mid] <= off) lo = mid;
        else hi = mid - 1;
    }
    for (int i = lo; i < a->parts.n && got < n; i++) {
        long long in = off + got - a->start[i], k = a->parts.size[i] - in;
        if (k > n - got) k = n - got;
        while (k > 0) {
            long long r = (a->parts.sf && a->parts.sf[i])
                              ? smb_pread(a->parts.sf[i], (char *)buf + got, (size_t)k, in)
                              : (long long)pread(a->parts.fd[i], (char *)buf + got, (size_t)k, (off_t)in);
            if (r <= 0) return -1;
            got += r;
            in += r;
            k -= r;
        }
    }
    return got;
}

/* Bytes of the stream still encrypted */
static int cipher_raw(arc_t *a, const arc_cipher_t *c, uint8_t *buf, long long n, long long off)
{
    for (int i = 0; i < c->n && n > 0; i++) {
        if (off >= c->len[i]) {
            off -= c->len[i];
            continue;
        }
        long long k = c->len[i] - off < n ? c->len[i] - off : n;
        if (arc_raw_read(a, buf, k, c->off[i] + off) != k) return 0;
        buf += k;
        n -= k;
        off = 0;
    }
    return n == 0;
}

static long long cipher_read(arc_t *a, arc_cipher_t *c, uint8_t *out, long long n, long long off)
{
    uint8_t *tmp = a->tmp;
    const long long tmp_size = 256 * 1024;
    long long done = 0;
    if (!tmp && !(tmp = a->tmp = malloc((size_t)tmp_size))) return -1;
    while (done < n) {
        long long at = off + done, base = at & ~15LL, skip = at - base;
        long long k = (n - done + skip + 15) & ~15LL;
        uint8_t iv[16];
        if (k > tmp_size) k = tmp_size;
        if (base + k > (c->total & ~15LL)) k = (c->total & ~15LL) - base;
        if (k <= 0) break;
        if (base == 0) memcpy(iv, c->iv, 16);
        else if (!cipher_raw(a, c, iv, 16, base - 16)) return -1;
        if (!cipher_raw(a, c, tmp, k, base)) return -1;
        mbedtls_aes_crypt_cbc(&c->aes, MBEDTLS_AES_DECRYPT, (size_t)k, iv, tmp, tmp);
        long long use = k - skip < n - done ? k - skip : n - done;
        memcpy(out + done, tmp + skip, (size_t)use);
        done += use;
    }
    return done;
}

long long arc_read(arc_t *a, void *buf, long long n, long long off)
{
    long long got = 0;
    if (off < 0) return -1;
    while (got < n && off < a->size) {
        int lo = 0, hi = a->nseg - 1;
        if (a->last < a->nseg && a->seg[a->last].start <= off && off < a->seg[a->last].start + a->seg[a->last].len)
            lo = hi = a->last;
        while (lo < hi) {
            int mid = (lo + hi + 1) / 2;
            if (a->seg[mid].start <= off) lo = mid;
            else hi = mid - 1;
        }
        seg_t *s = &a->seg[a->last = lo];
        long long in = off - s->start, k = s->len - in, r;
        if (k > n - got) k = n - got;
        uint8_t *out = (uint8_t *)buf + got;
        if (s->kind == SEG_MEM) {
            memcpy(out, s->mem + in, (size_t)k);
            r = k;
        } else if (s->kind == SEG_RAW) {
            r = arc_raw_read(a, out, k, s->off + in);
        } else {
            r = cipher_read(a, s->c, out, k, in);
        }
        if (r != k) return -1;
        got += k;
        off += k;
    }
    return got;
}

/* ---------------------------------------------------------------- building the plain file */

static seg_t *put(arc_t *a, int kind, long long n)
{
    if ((a->nseg & 63) == 0) {
        void *ns = realloc(a->seg, sizeof(seg_t) * (size_t)(a->nseg + 64));
        if (!ns) return NULL;
        a->seg = ns;
    }
    seg_t *s = &a->seg[a->nseg++];
    memset(s, 0, sizeof(*s));
    s->kind = kind;
    s->start = a->size;
    s->len = n;
    a->size += n;
    return s;
}

int arc_put_mem(arc_t *a, const void *p, size_t n)
{
    if (!n) return 1;
    uint8_t *m = malloc(n);
    seg_t *s = m ? put(a, SEG_MEM, (long long)n) : NULL;
    if (!s) {
        free(m);
        return 0;
    }
    memcpy(m, p, n);
    s->mem = m;
    return 1;
}

int arc_put_raw(arc_t *a, long long off, long long n)
{
    if (n <= 0) return n == 0;
    if (off < 0 || off + n > a->raw_size) return 0;
    seg_t *s = put(a, SEG_RAW, n);
    if (s) s->off = off;
    return s != NULL;
}

int arc_put_cipher(arc_t *a, arc_cipher_t *c, long long n)
{
    if (n <= 0) return n == 0;
    if (n > (c->total & ~15LL)) return 0;
    seg_t *s = put(a, SEG_CIPHER, n);
    if (s) s->c = c;
    return s != NULL;
}

arc_cipher_t *arc_cipher_new(arc_t *a, const uint8_t *key, int bits, const uint8_t *iv)
{
    arc_cipher_t *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    mbedtls_aes_init(&c->aes);
    mbedtls_aes_setkey_dec(&c->aes, key, (unsigned)bits);
    memcpy(c->iv, iv, 16);
    c->next = a->ciphers;
    a->ciphers = c;
    return c;
}

int arc_cipher_add(arc_cipher_t *c, long long off, long long n)
{
    long long *o = realloc(c->off, sizeof(*o) * (size_t)(c->n + 1));
    if (!o) return 0;
    c->off = o;
    long long *l = realloc(c->len, sizeof(*l) * (size_t)(c->n + 1));
    if (!l) return 0;
    c->len = l;
    c->off[c->n] = off;
    c->len[c->n++] = n;
    c->total += n;
    return 1;
}

int arc_count(arc_t *a, long long size, const arc_mac_t *mac)
{
    if ((a->nmac & 255) == 0) {
        void *m = realloc(a->mac, sizeof(arc_mac_t) * (size_t)(a->nmac + 256));
        if (!m) return 0;
        a->mac = m;
    }
    if (mac) a->mac[a->nmac] = *mac;
    else memset(&a->mac[a->nmac], 0, sizeof(arc_mac_t));
    a->nmac++;
    if (size < 0) {
        a->unknown = 1;
    } else {
        a->unpacked += size;
        if (size > a->largest) a->largest = size;
    }
    return 1;
}

size_t arc_utf16(const char *s, uint8_t *out, size_t n)
{
    size_t o = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p && o + 4 <= n) {
        unsigned cp = *p++;
        int more = cp >= 0xF0 ? 3 : cp >= 0xE0 ? 2 : cp >= 0xC0 ? 1 : 0;
        if (more) cp &= 0x3Fu >> more;
        while (more-- > 0 && (*p & 0xC0) == 0x80) cp = (cp << 6) | (*p++ & 0x3F);
        if (cp >= 0x10000) {
            unsigned hi = 0xD800 + ((cp - 0x10000) >> 10);
            out[o++] = (uint8_t)hi;
            out[o++] = (uint8_t)(hi >> 8);
            cp = 0xDC00 + ((cp - 0x10000) & 0x3FF);
        }
        out[o++] = (uint8_t)cp;
        out[o++] = (uint8_t)(cp >> 8);
    }
    return o;
}

long long arc_size(const arc_t *a)
{
    return a->size;
}

long long arc_unpacked(const arc_t *a, int *known)
{
    *known = !a->unknown;
    return a->unpacked;
}

long long arc_largest(const arc_t *a)
{
    return a->largest;
}

int arc_pack(const arc_t *a)
{
    return a->pack;
}

const arc_mac_t *arc_mac(const arc_t *a, int index)
{
    return index >= 0 && index < a->nmac && a->mac[index].kind ? &a->mac[index] : NULL;
}

const arc_parts_t *arc_parts(const arc_t *a)
{
    return &a->parts;
}

void arc_close(arc_t *a)
{
    if (!a) return;
    for (int i = 0; a->parts.fd && i < a->parts.n; i++) {
        if (a->parts.fd[i] >= 0) close(a->parts.fd[i]);
        if (a->parts.sf && a->parts.sf[i]) smb_close(a->parts.sf[i]);
    }
    for (int i = 0; i < a->nseg; i++) free(a->seg[i].mem);
    while (a->ciphers) {
        arc_cipher_t *c = a->ciphers;
        a->ciphers = c->next;
        mbedtls_aes_free(&c->aes);
        free(c->off);
        free(c->len);
        free(c);
    }
    free(a->parts.path);
    free(a->parts.fd);
    free(a->parts.sf);
    free(a->parts.size);
    free(a->start);
    free(a->seg);
    free(a->mac);
    free(a->tmp);
    free(a);
}

/* A tar, packed or not: read as it is. Its sizes are only known while reading. */
static int open_tar(arc_t *a, int pack)
{
    a->pack = pack;
    return arc_put_raw(a, 0, a->raw_size) && arc_count(a, -1, NULL) ? ARC_OK : ARC_IO;
}

arc_t *arc_open(const char *path, const char *password, int *code, char *err, size_t errn)
{
    arc_t *a = calloc(1, sizeof(*a));
    uint8_t sig[8], tar[8] = { 0 };
    err[0] = 0;
    *code = ARC_IO;
    if (!a) return NULL;
    if (!find_parts(path, &a->parts, err, errn)) {
        *code = ARC_MISSING;
        goto fail;
    }
    int n = a->parts.n;
    a->parts.fd = malloc(sizeof(int) * (size_t)n);
    a->parts.sf = calloc((size_t)n, sizeof(smb_file_t *));
    a->parts.size = calloc((size_t)n, sizeof(long long));
    a->start = calloc((size_t)n, sizeof(long long));
    if (!a->parts.fd || !a->parts.sf || !a->parts.size || !a->start) goto fail;
    for (int i = 0; i < n; i++) a->parts.fd[i] = -1;
    for (int i = 0; i < n; i++) {
        if (smb_is_path(a->parts.path[i])) {
            smb_stat_t sst;
            char serr[128] = "";
            a->parts.sf[i] = smb_open_read(a->parts.path[i], serr, sizeof(serr));
            if (!a->parts.sf[i] || !smb_stat(a->parts.path[i], &sst)) {
                snprintf(err, errn, "cannot read %s", strrchr(a->parts.path[i], '/') + 1);
                goto fail;
            }
            a->start[i] = a->raw_size;
            a->parts.size[i] = sst.size;
            a->raw_size += a->parts.size[i];
        } else {
            struct stat st;
            a->parts.fd[i] = open(a->parts.path[i], O_RDONLY);
            if (a->parts.fd[i] < 0 || fstat(a->parts.fd[i], &st) != 0) {
                snprintf(err, errn, "cannot read %s", strrchr(a->parts.path[i], '/') + 1);
                goto fail;
            }
            a->start[i] = a->raw_size;
            a->parts.size[i] = (long long)st.st_size;
            a->raw_size += a->parts.size[i];
        }
    }
    if (arc_raw_read(a, sig, 8, 0) != 8) memset(sig, 0, 8);
    if (!memcmp(sig, "Rar!\x1a\x07\x01\x00", 8)) *code = arc_rar5(a, password, err, errn);
    else if (!memcmp(sig, "Rar!\x1a\x07\x00", 7)) *code = arc_rar4(a, password, err, errn);
    else if (!memcmp(sig, "7z\xbc\xaf\x27\x1c", 6)) *code = arc_7z(a, password, err, errn);
    else if (sig[0] == 'P' && sig[1] == 'K') *code = arc_zip(a, err, errn);
    else if (sig[0] == 0x1f && sig[1] == 0x8b) *code = open_tar(a, ARC_TAR_GZ);
    else if (!memcmp(sig, "\xfd""7zXZ", 6)) *code = open_tar(a, ARC_TAR_XZ);
    else if ((arc_raw_read(a, tar, 5, 257) == 5 && !memcmp(tar, "ustar", 5)) || has_suffix(a->parts.path[0], ".tar"))
        *code = open_tar(a, ARC_TAR);
    else {
        *code = ARC_BAD;
        snprintf(err, errn, "this is not a zip, rar, 7z or tar file");
    }
    if (*code == ARC_OK) return a;
fail:
    if (!err[0]) snprintf(err, errn, "the archive is damaged or could not be read");
    arc_close(a);
    return NULL;
}
