/* RAR: the headers of every part are read, and one plain archive in a single part is written from
 * them, with the encryption removed. Written from the published format description
 * (rarlab.com/technote.htm) and tests; no UnRAR code. */

#include "arc.h"

#include <mbedtls/aes.h>
#include <mbedtls/md.h>
#include <mbedtls/pkcs5.h>
#include <mbedtls/sha1.h>
#include <mbedtls/sha256.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#define HDR_MAX (2 * 1024 * 1024)

/* ---------------------------------------------------------------- bytes */

typedef struct {
    const uint8_t *p, *end;
    int bad;
} rd_t;

static uint64_t rd_le(rd_t *r, int n)
{
    uint64_t v = 0;
    if (r->end - r->p < n) {
        r->bad = 1;
        return 0;
    }
    for (int i = 0; i < n; i++) v |= (uint64_t)r->p[i] << (8 * i);
    r->p += n;
    return v;
}

static uint64_t rd_vint(rd_t *r)
{
    uint64_t v = 0;
    for (int shift = 0; shift < 70 && r->p < r->end; shift += 7) {
        uint8_t b = *r->p++;
        if (shift < 64) v |= (uint64_t)(b & 0x7F) << shift;
        if (!(b & 0x80)) return v;
    }
    r->bad = 1;
    return 0;
}

static const uint8_t *rd_bytes(rd_t *r, uint64_t n)
{
    const uint8_t *p = r->p;
    if ((uint64_t)(r->end - r->p) < n) {
        r->bad = 1;
        return NULL;
    }
    r->p += n;
    return p;
}

typedef struct {
    uint8_t *b;
    size_t n, cap;
    int bad;
} wr_t;

static void wr(wr_t *w, const void *p, size_t n)
{
    if (w->n + n > w->cap) {
        size_t cap = (w->n + n) * 2 + 64;
        uint8_t *nb = realloc(w->b, cap);
        if (!nb) {
            w->bad = 1;
            return;
        }
        w->b = nb;
        w->cap = cap;
    }
    if (n) memcpy(w->b + w->n, p, n);
    w->n += n;
}

static void wr_le(wr_t *w, uint64_t v, int n)
{
    uint8_t b[8];
    for (int i = 0; i < n; i++) b[i] = (uint8_t)(v >> (8 * i));
    wr(w, b, (size_t)n);
}

static void wr_vint(wr_t *w, uint64_t v)
{
    uint8_t b[10];
    int n = 0;
    do {
        b[n] = (uint8_t)(v & 0x7F);
        v >>= 7;
        if (v) b[n] |= 0x80;
        n++;
    } while (v);
    wr(w, b, (size_t)n);
}

/* ---------------------------------------------------------------- RAR5 */

typedef struct {
    int have, count;
    uint8_t salt[16], key[32], hash_key[32], check[8];
} kdf5_t;

static void kdf5(const char *pw, const uint8_t *salt, int count, kdf5_t *k)
{
    if (k->have && k->count == count && !memcmp(k->salt, salt, 16)) return;
    uint8_t v[32];
    unsigned it = 1u << count;
    const unsigned char *p = (const unsigned char *)pw;
    size_t n = strlen(pw);
    mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA256, p, n, salt, 16, it, 32, k->key);
    mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA256, p, n, salt, 16, it + 16, 32, k->hash_key);
    mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA256, p, n, salt, 16, it + 32, 32, v);
    memset(k->check, 0, 8);
    for (int i = 0; i < 32; i++) k->check[i % 8] ^= v[i];
    memcpy(k->salt, salt, 16);
    k->count = count;
    k->have = 1;
}

/* The 12 stored bytes: 8 of check and 4 of their SHA-256. 1 right, 0 wrong, -1 unusable. */
static int check5(const uint8_t *stored, const kdf5_t *k)
{
    uint8_t sum[32];
    mbedtls_sha256(stored, 8, sum, 0);
    if (memcmp(sum, stored + 8, 4)) return -1;
    return !memcmp(stored, k->check, 8);
}

typedef struct {
    /* the file being collected, over its parts */
    int open, encrypted, tweaked;
    uint64_t unp, attr, comp, os, fflags;
    uint32_t mtime, crc;
    int has_mtime, has_crc, has_hash;
    uint8_t hash[32];
    wr_t name, extra;
    kdf5_t kdf;
    uint8_t iv[16];
    long long *off, *len;
    int n;
    long long packed;
} file5_t;

static int block5(arc_t *a, const wr_t *body)
{
    wr_t h = { 0 }, full = { 0 };
    wr_vint(&h, body->n);
    wr(&h, body->b, body->n);
    wr_le(&full, crc32(0, h.b, (uInt)h.n), 4);
    wr(&full, h.b, h.n);
    int ok = !h.bad && !full.bad && !body->bad && arc_put_mem(a, full.b, full.n);
    free(h.b);
    free(full.b);
    return ok;
}

static int flush5(arc_t *a, file5_t *f)
{
    wr_t b = { 0 };
    int dir = f->fflags & 1, method = (int)((f->comp >> 7) & 7);
    long long packed = f->packed;
    arc_mac_t mac = { 0 };
    if (f->unp == 0 && !(f->fflags & 8)) {
        /* Nothing to unpack: an empty file in a solid archive confuses the reader */
        f->comp &= ~(uint64_t)0x380;
        f->encrypted = f->n = 0;
        packed = 0;
    } else if (f->encrypted && method == 0 && !(f->fflags & 8) && (long long)f->unp <= packed) packed = (long long)f->unp;
    if (f->tweaked) {
        memcpy(mac.key, f->kdf.hash_key, 32);
        if (f->has_hash) {
            mac.kind = 2;
            memcpy(mac.want, f->hash, 32);
        } else if (f->has_crc) {
            mac.kind = 1;
            for (int i = 0; i < 4; i++) mac.want[i] = (uint8_t)(f->crc >> (8 * i));
        }
        f->has_crc = 0;
    }
    wr_vint(&b, 2);
    wr_vint(&b, (f->extra.n ? 1 : 0) | 2);
    if (f->extra.n) wr_vint(&b, f->extra.n);
    wr_vint(&b, (uint64_t)packed);
    wr_vint(&b, (f->fflags & ~4ULL) | (f->has_crc ? 4 : 0));
    wr_vint(&b, f->unp);
    wr_vint(&b, f->attr);
    if (f->has_mtime) wr_le(&b, f->mtime, 4);
    if (f->has_crc) wr_le(&b, f->crc, 4);
    wr_vint(&b, f->comp);
    wr_vint(&b, f->os);
    wr_vint(&b, f->name.n);
    wr(&b, f->name.b, f->name.n);
    wr(&b, f->extra.b, f->extra.n);
    int ok = block5(a, &b);
    free(b.b);
    if (ok && f->encrypted) {
        arc_cipher_t *c = arc_cipher_new(a, f->kdf.key, 256, f->iv);
        ok = c != NULL;
        for (int i = 0; ok && i < f->n; i++) ok = arc_cipher_add(c, f->off[i], f->len[i]);
        ok = ok && arc_put_cipher(a, c, packed);
    } else {
        for (int i = 0; ok && i < f->n; i++) ok = arc_put_raw(a, f->off[i], f->len[i]);
    }
    if (ok) ok = arc_count(a, dir ? 0 : (f->fflags & 8) ? -1 : (long long)f->unp, &mac);
    f->open = f->n = 0;
    f->packed = 0;
    return ok;
}

static int file5(arc_t *a, file5_t *f, rd_t r, uint64_t hflags, uint64_t extra_size, long long data_off,
                 long long data_size, const char *pw, kdf5_t *kdf, char *err, size_t errn)
{
    int before = (hflags & 8) != 0, after = (hflags & 0x10) != 0;
    if (before != f->open) {
        snprintf(err, errn, "the parts do not belong together");
        return ARC_BAD;
    }
    if (extra_size > (uint64_t)(r.end - r.p)) return ARC_BAD;
    rd_t x = { r.end - extra_size, r.end, 0 };
    r.end -= extra_size;
    if (!before) {
        f->encrypted = f->tweaked = 0;
        f->packed = 0;
        f->n = 0;
    }
    f->fflags = rd_vint(&r);
    f->unp = rd_vint(&r);
    f->attr = rd_vint(&r);
    f->has_mtime = (f->fflags & 2) != 0;
    if (f->has_mtime) f->mtime = (uint32_t)rd_le(&r, 4);
    f->has_crc = (f->fflags & 4) != 0;
    if (f->has_crc) f->crc = (uint32_t)rd_le(&r, 4);
    f->comp = rd_vint(&r);
    f->os = rd_vint(&r);
    uint64_t nlen = rd_vint(&r);
    const uint8_t *name = rd_bytes(&r, nlen);
    if (r.bad) return ARC_BAD;
    f->name.n = f->extra.n = 0;
    wr(&f->name, name, nlen);
    f->has_hash = 0;
    while (x.p < x.end) {
        const uint8_t *rec = x.p;
        uint64_t size = rd_vint(&x);
        const uint8_t *body = rd_bytes(&x, size);
        if (x.bad) return ARC_BAD;
        rd_t e = { body, body + size, 0 };
        uint64_t type = rd_vint(&e);
        if (type == 1) {
            uint64_t ver = rd_vint(&e), fl = rd_vint(&e);
            int count = (int)rd_le(&e, 1);
            const uint8_t *salt = rd_bytes(&e, 16), *iv = rd_bytes(&e, 16);
            const uint8_t *chk = (fl & 1) ? rd_bytes(&e, 12) : NULL;
            if (e.bad || ver != 0 || count > 24) {
                snprintf(err, errn, "unknown RAR encryption");
                return ARC_BAD;
            }
            if (!pw || !pw[0]) return ARC_NEED_PASSWORD;
            kdf5(pw, salt, count, kdf);
            if (chk && check5(chk, kdf) == 0) return ARC_WRONG_PASSWORD;
            f->tweaked = (fl & 2) != 0;
            if (!before) {
                f->encrypted = 1;
                f->kdf = *kdf;
                memcpy(f->iv, iv, 16);
            }
            continue;
        }
        if (type == 2) {
            uint64_t ht = rd_vint(&e);
            const uint8_t *h = rd_bytes(&e, 32);
            if (!e.bad && ht == 0) {
                f->has_hash = 1;
                memcpy(f->hash, h, 32);
            }
        }
        wr(&f->extra, rec, (size_t)(x.p - rec));
    }
    if (f->tweaked && f->has_hash) {
        /* The stored hash is keyed: without the key record it would only fail. Rebuild extra without it. */
        wr_t keep = { 0 };
        rd_t y = { f->extra.b, f->extra.b + f->extra.n, 0 };
        while (y.p < y.end) {
            const uint8_t *rec = y.p;
            uint64_t size = rd_vint(&y);
            const uint8_t *body = rd_bytes(&y, size);
            if (y.bad) break;
            rd_t e = { body, body + size, 0 };
            if (rd_vint(&e) != 2) wr(&keep, rec, (size_t)(y.p - rec));
        }
        free(f->extra.b);
        f->extra = keep;
    }
    long long *no = realloc(f->off, sizeof(*no) * (size_t)(f->n + 1));
    if (!no) return ARC_IO;
    f->off = no;
    long long *nl = realloc(f->len, sizeof(*nl) * (size_t)(f->n + 1));
    if (!nl) return ARC_IO;
    f->len = nl;
    f->off[f->n] = data_off;
    f->len[f->n++] = data_size;
    f->packed += data_size;
    f->open = 1;
    if (after) return ARC_OK;
    return flush5(a, f) ? ARC_OK : ARC_BAD;
}

int arc_rar5(arc_t *a, const char *pw, char *err, size_t errn)
{
    static const uint8_t sig[8] = { 'R', 'a', 'r', '!', 0x1a, 7, 1, 0 };
    uint8_t *buf = malloc(HDR_MAX + 64);
    file5_t f = { 0 };
    kdf5_t kdf = { 0 };
    int code = buf ? ARC_OK : ARC_IO, wrote_main = 0, more = 0;
    if (code == ARC_OK && !arc_put_mem(a, sig, 8)) code = ARC_IO;
    for (int part = 0; code == ARC_OK && part < arc_parts(a)->n; part++) {
        long long off = arc_part_start(a, part), end = arc_part_start(a, part + 1);
        uint8_t s[8];
        int enc_headers = 0;
        if (arc_raw_read(a, s, 8, off) != 8 || memcmp(s, sig, 8)) {
            snprintf(err, errn, "part %d is not a RAR part", part + 1);
            code = ARC_BAD;
            break;
        }
        off += 8;
        more = 0;
        while (code == ARC_OK && off < end) {
            long long got, hdr_at = off, hdr_len;
            uint8_t iv[16];
            long long want = end - off < 64 ? end - off : 64;
            if (enc_headers) {
                if (arc_raw_read(a, iv, 16, off) != 16) { code = ARC_BAD; break; }
                hdr_at += 16;
                if (hdr_at + 16 > end) { code = ARC_BAD; break; }
                if (arc_raw_read(a, buf, 16, hdr_at) != 16) { code = ARC_BAD; break; }
                mbedtls_aes_context aes;
                mbedtls_aes_init(&aes);
                mbedtls_aes_setkey_dec(&aes, kdf.key, 256);
                mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_DECRYPT, 16, iv, buf, buf);
                rd_t r0 = { buf + 4, buf + 16, 0 };
                uint64_t hs = rd_vint(&r0);
                hdr_len = (long long)(r0.p - buf) + (long long)hs;
                long long padded = (hdr_len + 15) & ~15LL;
                if (r0.bad || hs > HDR_MAX - 64 || hdr_at + padded > end) {
                    code = ARC_BAD;
                } else if (padded > 16) {
                    /* iv now holds the first block: the chain goes on */
                    if (arc_raw_read(a, buf + 16, padded - 16, hdr_at + 16) != padded - 16) code = ARC_BAD;
                    else mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_DECRYPT, (size_t)(padded - 16), iv, buf + 16, buf + 16);
                }
                mbedtls_aes_free(&aes);
                if (code != ARC_OK) break;
                off = hdr_at + padded;
            } else {
                got = arc_raw_read(a, buf, want, off);
                rd_t r0 = { buf + 4, buf + (got > 4 ? got : 4), 0 };
                uint64_t hs = rd_vint(&r0);
                hdr_len = (long long)(r0.p - buf) + (long long)hs;
                if (got < 7 || r0.bad || hs > HDR_MAX - 64 || off + hdr_len > end ||
                    arc_raw_read(a, buf, hdr_len, off) != hdr_len) {
                    code = ARC_BAD;
                    break;
                }
                off += hdr_len;
            }
            rd_t r = { buf, buf + hdr_len, 0 };
            uint32_t crc = (uint32_t)rd_le(&r, 4);
            if (crc32(0, buf + 4, (uInt)(hdr_len - 4)) != crc) {
                code = ARC_BAD;
                snprintf(err, errn, "a header is damaged in part %d", part + 1);
                break;
            }
            rd_vint(&r);
            uint64_t type = rd_vint(&r), fl = rd_vint(&r);
            uint64_t extra = (fl & 1) ? rd_vint(&r) : 0, data = (fl & 2) ? rd_vint(&r) : 0;
            if (r.bad || data > (uint64_t)(end - off)) {
                code = ARC_BAD;
                snprintf(err, errn, "part %d is cut short", part + 1);
                break;
            }
            if (type == 1) {
                uint64_t af = rd_vint(&r);
                if (!wrote_main) {
                    wr_t b = { 0 };
                    wr_vint(&b, 1);
                    wr_vint(&b, 0);
                    wr_vint(&b, af & 4);  /* solid */
                    if (!block5(a, &b)) code = ARC_IO;
                    free(b.b);
                    wrote_main = 1;
                }
            } else if (type == 2) {
                code = file5(a, &f, r, fl, extra, off, (long long)data, pw, &kdf, err, errn);
            } else if (type == 4) {
                uint64_t ver = rd_vint(&r), ef = rd_vint(&r);
                int count = (int)rd_le(&r, 1);
                const uint8_t *salt = rd_bytes(&r, 16), *chk = (ef & 1) ? rd_bytes(&r, 12) : NULL;
                if (r.bad || ver != 0 || count > 24) code = ARC_BAD;
                else if (!pw || !pw[0]) code = ARC_NEED_PASSWORD;
                else {
                    kdf5(pw, salt, count, &kdf);
                    if (chk && check5(chk, &kdf) == 0) code = ARC_WRONG_PASSWORD;
                    enc_headers = 1;
                }
            } else if (type == 5) {
                more = (rd_vint(&r) & 1) != 0;
                off += (long long)data;
                break;
            }
            off += (long long)data;
        }
    }
    if (code == ARC_OK && (f.open || more)) {
        snprintf(err, errn, "part %d is missing", arc_parts(a)->n + 1);
        code = ARC_MISSING;
    }
    if (code == ARC_OK) {
        wr_t b = { 0 };
        wr_vint(&b, 5);
        wr_vint(&b, 0);
        wr_vint(&b, 0);
        if (!wrote_main || !block5(a, &b)) code = ARC_BAD;
        free(b.b);
    }
    free(f.off);
    free(f.len);
    free(f.name.b);
    free(f.extra.b);
    free(buf);
    return code;
}

/* ---------------------------------------------------------------- RAR4 */

typedef struct {
    int have;
    uint8_t salt[8], key[16], iv[16];
} kdf4_t;

static void kdf4(const char *pw, const uint8_t *salt, kdf4_t *k)
{
    uint8_t raw[1024];
    if (k->have && !memcmp(k->salt, salt, 8)) return;
    size_t n = arc_utf16(pw, raw, sizeof(raw) - 8);
    memcpy(raw + n, salt, 8);
    n += 8;
    mbedtls_sha1_context c;
    uint8_t d[20];
    mbedtls_sha1_init(&c);
    mbedtls_sha1_starts(&c);
    for (unsigned i = 0; i < 0x40000; i++) {
        uint8_t num[3] = { (uint8_t)i, (uint8_t)(i >> 8), (uint8_t)(i >> 16) };
        mbedtls_sha1_update(&c, raw, n);
        mbedtls_sha1_update(&c, num, 3);
        if ((i & 0x3FFF) == 0) {
            mbedtls_sha1_context t;
            mbedtls_sha1_init(&t);
            mbedtls_sha1_clone(&t, &c);
            mbedtls_sha1_finish(&t, d);
            mbedtls_sha1_free(&t);
            k->iv[i >> 14] = d[19];
        }
    }
    mbedtls_sha1_finish(&c, d);
    mbedtls_sha1_free(&c);
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) k->key[i * 4 + j] = d[i * 4 + 3 - j];
    memcpy(k->salt, salt, 8);
    k->have = 1;
}

static int block4(arc_t *a, uint8_t type, unsigned flags, const wr_t *body)
{
    wr_t h = { 0 }, full = { 0 };
    wr_le(&h, type, 1);
    wr_le(&h, flags, 2);
    wr_le(&h, body->n + 7, 2);
    wr(&h, body->b, body->n);
    wr_le(&full, crc32(0, h.b, (uInt)h.n) & 0xFFFF, 2);
    wr(&full, h.b, h.n);
    int ok = !h.bad && !full.bad && !body->bad && body->n + 7 < 65536 && arc_put_mem(a, full.b, full.n);
    free(h.b);
    free(full.b);
    return ok;
}

typedef struct {
    int open, encrypted;
    unsigned flags;
    uint64_t unp;
    uint8_t os, ver, method;
    uint32_t crc, time, attr;
    wr_t name, ext;
    kdf4_t kdf;
    long long *off, *len;
    int n;
    long long packed;
} file4_t;

static int flush4(arc_t *a, file4_t *f)
{
    wr_t b = { 0 };
    long long packed = f->packed;
    unsigned fl = (f->flags & ~(1u | 2u | 4u | 8u | 0x400u)) | 0x100u | 0x8000u;
    if (f->encrypted && f->method == 0x30 && (long long)f->unp <= packed) packed = (long long)f->unp;
    wr_le(&b, (uint32_t)packed, 4);
    wr_le(&b, (uint32_t)f->unp, 4);
    wr_le(&b, f->os, 1);
    wr_le(&b, f->crc, 4);
    wr_le(&b, f->time, 4);
    wr_le(&b, f->ver, 1);
    wr_le(&b, f->method, 1);
    wr_le(&b, f->name.n, 2);
    wr_le(&b, f->attr, 4);
    wr_le(&b, (uint64_t)packed >> 32, 4);
    wr_le(&b, f->unp >> 32, 4);
    wr(&b, f->name.b, f->name.n);
    wr(&b, f->ext.b, f->ext.n);
    int ok = block4(a, 0x74, fl, &b);
    free(b.b);
    if (ok && f->encrypted) {
        arc_cipher_t *c = arc_cipher_new(a, f->kdf.key, 128, f->kdf.iv);
        ok = c != NULL;
        for (int i = 0; ok && i < f->n; i++) ok = arc_cipher_add(c, f->off[i], f->len[i]);
        ok = ok && arc_put_cipher(a, c, packed);
    } else {
        for (int i = 0; ok && i < f->n; i++) ok = arc_put_raw(a, f->off[i], f->len[i]);
    }
    if (ok) ok = arc_count(a, (f->flags & 0xE0) == 0xE0 ? 0 : (long long)f->unp, NULL);
    f->open = f->n = 0;
    f->packed = 0;
    return ok;
}

static int file4(arc_t *a, file4_t *f, rd_t r, unsigned flags, long long data_off, long long data_size, uint64_t pack_lo,
                 const char *pw, char *err, size_t errn)
{
    int before = (flags & 1) != 0, after = (flags & 2) != 0;
    uint64_t hi = 0;
    (void)pack_lo;
    if (before != f->open) {
        snprintf(err, errn, "the parts do not belong together");
        return ARC_BAD;
    }
    f->unp = rd_le(&r, 4);
    f->os = (uint8_t)rd_le(&r, 1);
    f->crc = (uint32_t)rd_le(&r, 4);
    f->time = (uint32_t)rd_le(&r, 4);
    f->ver = (uint8_t)rd_le(&r, 1);
    f->method = (uint8_t)rd_le(&r, 1);
    uint64_t nlen = rd_le(&r, 2);
    f->attr = (uint32_t)rd_le(&r, 4);
    if (flags & 0x100) {
        rd_le(&r, 4);
        hi = rd_le(&r, 4);
    }
    f->unp |= hi << 32;
    const uint8_t *name = rd_bytes(&r, nlen);
    if (r.bad) return ARC_BAD;
    f->name.n = f->ext.n = 0;
    wr(&f->name, name, nlen);
    const uint8_t *salt = (flags & 0x400) ? rd_bytes(&r, 8) : NULL;
    if (r.bad) return ARC_BAD;
    wr(&f->ext, r.p, (size_t)(r.end - r.p));
    if (!before) {
        f->flags = flags;
        f->encrypted = (flags & 4) != 0;
        f->packed = 0;
        f->n = 0;
        if (f->encrypted) {
            if (!salt || f->ver < 29) {
                snprintf(err, errn, "this RAR uses an old encryption that is not supported");
                return ARC_BAD;
            }
            if (!pw || !pw[0]) return ARC_NEED_PASSWORD;
            kdf4(pw, salt, &f->kdf);
        }
    }
    long long *no = realloc(f->off, sizeof(*no) * (size_t)(f->n + 1));
    if (!no) return ARC_IO;
    f->off = no;
    long long *nl = realloc(f->len, sizeof(*nl) * (size_t)(f->n + 1));
    if (!nl) return ARC_IO;
    f->len = nl;
    f->off[f->n] = data_off;
    f->len[f->n++] = data_size;
    f->packed += data_size;
    f->open = 1;
    if (after) return ARC_OK;
    return flush4(a, f) ? ARC_OK : ARC_BAD;
}

int arc_rar4(arc_t *a, const char *pw, char *err, size_t errn)
{
    static const uint8_t sig[7] = { 'R', 'a', 'r', '!', 0x1a, 7, 0 };
    uint8_t *buf = malloc(65536 + 64);
    file4_t f = { 0 };
    kdf4_t hk = { 0 };
    int code = buf ? ARC_OK : ARC_IO, wrote_main = 0, more = 0;
    if (code == ARC_OK && !arc_put_mem(a, sig, 7)) code = ARC_IO;
    for (int part = 0; code == ARC_OK && part < arc_parts(a)->n; part++) {
        long long off = arc_part_start(a, part), end = arc_part_start(a, part + 1);
        uint8_t s[7];
        int enc_headers = 0;
        if (arc_raw_read(a, s, 7, off) != 7 || memcmp(s, sig, 7)) {
            snprintf(err, errn, "part %d is not a RAR part", part + 1);
            code = ARC_BAD;
            break;
        }
        off += 7;
        more = 0;
        while (code == ARC_OK && off + 7 <= end) {
            long long hdr_len;
            if (enc_headers) {
                uint8_t salt[8], iv[16];
                if (off + 24 > end || arc_raw_read(a, salt, 8, off) != 8 || arc_raw_read(a, buf, 16, off + 8) != 16) {
                    code = ARC_BAD;
                    break;
                }
                kdf4(pw, salt, &hk);
                memcpy(iv, hk.iv, 16);
                mbedtls_aes_context aes;
                mbedtls_aes_init(&aes);
                mbedtls_aes_setkey_dec(&aes, hk.key, 128);
                mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_DECRYPT, 16, iv, buf, buf);
                hdr_len = buf[5] | buf[6] << 8;
                long long padded = (hdr_len + 15) & ~15LL;
                if (hdr_len < 7 || off + 8 + padded > end) code = ARC_WRONG_PASSWORD;
                else if (padded > 16) {
                    if (arc_raw_read(a, buf + 16, padded - 16, off + 24) != padded - 16) code = ARC_BAD;
                    else mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_DECRYPT, (size_t)(padded - 16), iv, buf + 16, buf + 16);
                }
                mbedtls_aes_free(&aes);
                if (code != ARC_OK) break;
                off += 8 + padded;
            } else {
                if (arc_raw_read(a, buf, 7, off) != 7) {
                    code = ARC_BAD;
                    break;
                }
                hdr_len = buf[5] | buf[6] << 8;
                if (hdr_len < 7 || off + hdr_len > end || arc_raw_read(a, buf, hdr_len, off) != hdr_len) {
                    code = ARC_BAD;
                    break;
                }
                off += hdr_len;
            }
            rd_t r = { buf, buf + hdr_len, 0 };
            unsigned crc = (unsigned)rd_le(&r, 2), type = (unsigned)rd_le(&r, 1), fl = (unsigned)rd_le(&r, 2);
            rd_le(&r, 2);
            if ((type == 0x74 || type == 0x73 || enc_headers) && (crc32(0, buf + 2, (uInt)(hdr_len - 2)) & 0xFFFF) != crc) {
                code = enc_headers ? ARC_WRONG_PASSWORD : ARC_BAD;
                break;
            }
            uint64_t data = 0;
            if (fl & 0x8000) {
                rd_t d = r;
                data = rd_le(&d, 4);
                if ((type == 0x74 || type == 0x7A) && (fl & 0x100) && hdr_len >= 36)
                    data |= (uint64_t)(buf[32] | buf[33] << 8 | buf[34] << 16 | (uint32_t)buf[35] << 24) << 32;
            }
            if (data > (uint64_t)(end - off)) {
                snprintf(err, errn, "part %d is cut short", part + 1);
                code = ARC_BAD;
                break;
            }
            if (type == 0x73) {
                if (!wrote_main) {
                    wr_t b = { 0 };
                    wr_le(&b, 0, 6);
                    if (!block4(a, 0x73, fl & 8, &b)) code = ARC_IO;
                    free(b.b);
                    wrote_main = 1;
                }
                if (fl & 0x80) {
                    enc_headers = 1;
                    if (!pw || !pw[0]) code = ARC_NEED_PASSWORD;
                }
            } else if (type == 0x74) {
                uint64_t lo = rd_le(&r, 4);
                code = file4(a, &f, r, fl, off, (long long)data, lo, pw, err, errn);
            } else if (type == 0x7B) {
                more = (fl & 1) != 0;
                break;
            }
            off += (long long)data;
        }
    }
    if (code == ARC_OK && (f.open || more)) {
        snprintf(err, errn, "part %d is missing", arc_parts(a)->n + 1);
        code = ARC_MISSING;
    }
    if (code == ARC_OK) {
        wr_t b = { 0 };
        if (!wrote_main || !block4(a, 0x7B, 0x4000, &b)) code = ARC_BAD;
    }
    free(f.off);
    free(f.len);
    free(f.name.b);
    free(f.ext.b);
    free(buf);
    return code;
}
