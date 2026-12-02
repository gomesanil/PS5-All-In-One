/* 7z with a password: the header is decrypted, the AES steps are taken out of it, and a plain archive
 * is written with the packed streams decrypted. Archives without AES are used as they are. */

#include "arc.h"

#include <lzma.h>
#include <mbedtls/aes.h>
#include <mbedtls/sha256.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#define HDR_MAX    (256LL * 1024 * 1024)
#define MAX_CODERS 8

typedef struct {
    const uint8_t *p, *end;
    int bad;
} rd_t;

static unsigned rd1(rd_t *r)
{
    if (r->p >= r->end) {
        r->bad = 1;
        return 0;
    }
    return *r->p++;
}

static uint64_t rd_num(rd_t *r)
{
    unsigned first = rd1(r), mask = 0x80;
    uint64_t v = 0;
    for (int i = 0; i < 8; i++, mask >>= 1) {
        if (!(first & mask)) return v | (uint64_t)(first & (mask - 1)) << (8 * i);
        v |= (uint64_t)rd1(r) << (8 * i);
    }
    return v;
}

static void rd_skip(rd_t *r, uint64_t n)
{
    if ((uint64_t)(r->end - r->p) < n) r->bad = 1;
    else r->p += n;
}

/* Digests: a bit per item (or all), then four bytes each */
static void skip_digests(rd_t *r, uint64_t n)
{
    uint64_t set = 0;
    if (rd1(r)) {
        set = n;
    } else {
        unsigned b = 0, mask = 0;
        for (uint64_t i = 0; i < n && !r->bad; i++) {
            if (!mask) {
                b = rd1(r);
                mask = 0x80;
            }
            if (b & mask) set++;
            mask >>= 1;
        }
    }
    rd_skip(r, set * 4);
}

typedef struct {
    uint8_t *b;
    size_t n, cap;
    int bad;
} wr_t;

static void wr(wr_t *w, const void *p, size_t n)
{
    if (w->n + n > w->cap) {
        size_t cap = (w->n + n) * 2 + 256;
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

static void wr1(wr_t *w, unsigned v)
{
    uint8_t b = (uint8_t)v;
    wr(w, &b, 1);
}

static void wr_num(wr_t *w, uint64_t v)
{
    unsigned first = 0, mask = 0x80;
    int i = 0;
    for (; i < 8; i++) {
        if (v < (1ULL << (7 * (i + 1)))) {
            first |= (unsigned)(v >> (8 * i));
            break;
        }
        first |= mask;
        mask >>= 1;
    }
    wr1(w, first);
    for (int k = 0; k < i; k++) wr1(w, (unsigned)(v >> (8 * k)) & 0xFF);
}

typedef struct {
    const uint8_t *id, *props;
    unsigned idn, propn, in, out;
    int aes;
} coder_t;

typedef struct {
    coder_t c[MAX_CODERS];
    int n;
    unsigned nin, nout, npack;
    unsigned bind_in[MAX_CODERS * 4], bind_out[MAX_CODERS * 4], pack[MAX_CODERS * 4];
    uint64_t unp[MAX_CODERS * 4];
    int nbind;
} folder_t;

typedef struct {
    uint64_t pos, npack, nfolder;
    uint64_t *size;
    folder_t *f;
    const uint8_t *dig, *dig_end;  /* folder digests, as they are */
} streams_t;

static int read_folder(rd_t *r, folder_t *f)
{
    memset(f, 0, sizeof(*f));
    uint64_t n = rd_num(r);
    if (n == 0 || n > MAX_CODERS) return 0;
    f->n = (int)n;
    for (int i = 0; i < f->n; i++) {
        coder_t *c = &f->c[i];
        unsigned fl = rd1(r);
        c->idn = fl & 15;
        c->id = r->p;
        rd_skip(r, c->idn);
        c->in = c->out = 1;
        if (fl & 0x10) {
            c->in = (unsigned)rd_num(r);
            c->out = (unsigned)rd_num(r);
        }
        if (fl & 0x20) {
            c->propn = (unsigned)rd_num(r);
            c->props = r->p;
            rd_skip(r, c->propn);
        }
        if (r->bad || c->in > 4 || c->out != 1) return 0;
        c->aes = c->idn == 4 && !memcmp(c->id, "\x06\xf1\x07\x01", 4);
        f->nin += c->in;
        f->nout += c->out;
    }
    f->nbind = (int)f->nout - 1;
    for (int i = 0; i < f->nbind; i++) {
        f->bind_in[i] = (unsigned)rd_num(r);
        f->bind_out[i] = (unsigned)rd_num(r);
    }
    if ((int)f->nin < f->nbind) return 0;
    f->npack = f->nin - (unsigned)f->nbind;
    if (f->npack == 1) {
        for (unsigned k = 0; k < f->nin; k++) {
            int bound = 0;
            for (int i = 0; i < f->nbind; i++) bound |= f->bind_in[i] == k;
            if (!bound) f->pack[0] = k;
        }
    } else {
        for (unsigned i = 0; i < f->npack; i++) f->pack[i] = (unsigned)rd_num(r);
    }
    return !r->bad;
}

static void free_streams(streams_t *s)
{
    free(s->size);
    free(s->f);
    memset(s, 0, sizeof(*s));
}

/* PackInfo and UnpackInfo; stops right after UnpackInfo's end mark */
static int read_streams(rd_t *r, streams_t *s)
{
    memset(s, 0, sizeof(*s));
    unsigned t = rd1(r);
    if (t != 6) return 0;
    s->pos = rd_num(r);
    s->npack = rd_num(r);
    if (s->npack > 100000 || !(s->size = calloc(s->npack + 1, sizeof(uint64_t)))) return 0;
    while ((t = rd1(r)) != 0 && !r->bad) {
        if (t == 9) for (uint64_t i = 0; i < s->npack; i++) s->size[i] = rd_num(r);
        else if (t == 10) skip_digests(r, s->npack);
        else return 0;
    }
    if (rd1(r) != 7 || rd1(r) != 11) return 0;
    s->nfolder = rd_num(r);
    if (s->nfolder > 100000 || rd1(r) != 0 || !(s->f = calloc(s->nfolder + 1, sizeof(folder_t)))) return 0;
    for (uint64_t i = 0; i < s->nfolder; i++)
        if (!read_folder(r, &s->f[i])) return 0;
    if (rd1(r) != 12) return 0;
    for (uint64_t i = 0; i < s->nfolder; i++)
        for (unsigned k = 0; k < s->f[i].nout; k++) s->f[i].unp[k] = rd_num(r);
    s->dig = r->p;
    while ((t = rd1(r)) != 0 && !r->bad) {
        if (t != 10) return 0;
        skip_digests(r, s->nfolder);
    }
    s->dig_end = r->p - 1;
    return !r->bad;
}

/* The key of an AES step. 0 when its settings are unknown. */
typedef struct {
    int have, power;
    size_t sn;
    uint8_t salt[16], key[32];
} kdf7_t;

static int aes_key(const coder_t *c, const char *pw, kdf7_t *last, uint8_t *key, uint8_t *iv)
{
    uint8_t salt[16] = { 0 }, raw[1024];
    memset(iv, 0, 16);
    if (c->propn < 1) return 0;
    unsigned b0 = c->props[0], power = b0 & 0x3F, sn = (b0 >> 7) & 1, in = (b0 >> 6) & 1, at = 1;
    if (b0 & 0xC0) {
        if (c->propn < 2) return 0;
        sn += c->props[1] >> 4;
        in += c->props[1] & 15;
        at = 2;
    }
    if (sn > 16 || in > 16 || c->propn < at + sn + in || (power > 24 && power != 0x3F)) return 0;
    memcpy(salt, c->props + at, sn);
    memcpy(iv, c->props + at + sn, in);
    if (last->have && last->power == (int)power && last->sn == sn && !memcmp(last->salt, salt, 16)) {
        memcpy(key, last->key, 32);
        return 1;
    }
    size_t n = arc_utf16(pw, raw + sn, sizeof(raw) - 64);
    memcpy(raw, salt, sn);
    n += sn;
    if (power == 0x3F) {
        memset(key, 0, 32);
        memcpy(key, raw, n < 32 ? n : 32);
        return 1;
    }
    mbedtls_sha256_context h;
    mbedtls_sha256_init(&h);
    mbedtls_sha256_starts(&h, 0);
    for (uint64_t i = 0; i < (1ULL << power); i++) {
        for (int k = 0; k < 8; k++) raw[n + (size_t)k] = (uint8_t)(i >> (8 * k));
        mbedtls_sha256_update(&h, raw, n + 8);
    }
    mbedtls_sha256_finish(&h, key);
    mbedtls_sha256_free(&h);
    last->have = 1;
    last->power = (int)power;
    last->sn = sn;
    memcpy(last->salt, salt, 16);
    memcpy(last->key, key, 32);
    return 1;
}

static int unlzma(const coder_t *c, const uint8_t *in, size_t inn, uint8_t *out, size_t outn)
{
    lzma_filter fl[2] = { { LZMA_FILTER_LZMA1, NULL }, { LZMA_VLI_UNKNOWN, NULL } };
    lzma_stream z = LZMA_STREAM_INIT;
    if (c->idn == 1 && c->id[0] == 0x21) fl[0].id = LZMA_FILTER_LZMA2;
    else if (c->idn != 3 || memcmp(c->id, "\x03\x01\x01", 3)) return 0;
    if (lzma_properties_decode(&fl[0], NULL, c->props, c->propn) != LZMA_OK) return 0;
    lzma_ret e = lzma_raw_decoder(&z, fl);
    z.next_in = in;
    z.avail_in = inn;
    z.next_out = out;
    z.avail_out = outn;
    while (e == LZMA_OK && z.avail_out > 0) e = lzma_code(&z, LZMA_RUN);
    size_t left = z.avail_out;
    lzma_end(&z);
    free(fl[0].options);
    return left == 0;
}

/* Reads off..off+n of a stream; with an AES step, decrypted */
static uint8_t *load(arc_t *a, long long off, uint64_t packed, uint64_t n, const uint8_t *key, const uint8_t *iv)
{
    if (packed > (uint64_t)HDR_MAX || n > packed) return NULL;
    uint8_t *b = malloc((size_t)packed + 16);
    if (!b || arc_raw_read(a, b, (long long)packed, off) != (long long)packed) {
        free(b);
        return NULL;
    }
    if (key) {
        mbedtls_aes_context x;
        uint8_t v[16];
        memcpy(v, iv, 16);
        mbedtls_aes_init(&x);
        mbedtls_aes_setkey_dec(&x, key, 256);
        mbedtls_aes_crypt_cbc(&x, MBEDTLS_AES_DECRYPT, (size_t)packed & ~(size_t)15, v, b, b);
        mbedtls_aes_free(&x);
    }
    return b;
}

static int any_aes(const streams_t *s)
{
    for (uint64_t i = 0; i < s->nfolder; i++)
        for (int k = 0; k < s->f[i].n; k++)
            if (s->f[i].c[k].aes) return 1;
    return 0;
}

/* Writes folder f without its AES steps; sizes[] gets the packed sizes, in order. */
static int plain_folder(const folder_t *f, wr_t *w, wr_t *unp)
{
    unsigned in_at[MAX_CODERS], in_new[MAX_CODERS * 4], out_new[MAX_CODERS];
    unsigned ni = 0, no = 0, at = 0;
    int keep[MAX_CODERS], kept = 0;
    unsigned pack[MAX_CODERS * 4];
    for (int i = 0; i < f->n; i++) {
        in_at[i] = at;
        at += f->c[i].in;
        int bound = 0;
        for (int k = 0; k < f->nbind; k++) bound |= f->bind_out[k] == (unsigned)i;
        keep[i] = !f->c[i].aes || !bound;  /* an AES step nothing reads from becomes Copy */
        kept += keep[i];
        out_new[i] = no;
        for (unsigned k = 0; k < f->c[i].in; k++) in_new[in_at[i] + k] = ni + k;
        if (keep[i]) {
            ni += f->c[i].in;
            no++;
        }
    }
    for (unsigned k = 0; k < f->npack; k++) {
        pack[k] = f->pack[k];
        for (int i = 0; i < f->n; i++)
            if (!keep[i] && in_at[i] == f->pack[k])
                for (int b = 0; b < f->nbind; b++)
                    if (f->bind_out[b] == (unsigned)i) pack[k] = f->bind_in[b];
    }
    wr_num(w, (uint64_t)kept);
    for (int i = 0; i < f->n; i++) {
        const coder_t *c = &f->c[i];
        if (!keep[i]) continue;
        wr_num(unp, f->unp[i]);
        if (c->aes) {
            wr1(w, 1);
            wr1(w, 0);
            continue;
        }
        wr1(w, c->idn | (c->in != 1 ? 0x10 : 0) | (c->propn ? 0x20 : 0));
        wr(w, c->id, c->idn);
        if (c->in != 1) {
            wr_num(w, c->in);
            wr_num(w, c->out);
        }
        if (c->propn) {
            wr_num(w, c->propn);
            wr(w, c->props, c->propn);
        }
    }
    for (int b = 0; b < f->nbind; b++) {
        if (!keep[f->bind_out[b]]) continue;
        wr_num(w, in_new[f->bind_in[b]]);
        wr_num(w, out_new[f->bind_out[b]]);
    }
    if (f->npack > 1)
        for (unsigned k = 0; k < f->npack; k++) wr_num(w, in_new[pack[k]]);
    return 1;
}

int arc_7z(arc_t *a, const char *pw, char *err, size_t errn)
{
    uint8_t sh[32], *hdr = NULL, key[32], iv[16];
    streams_t s = { 0 };
    wr_t out = { 0 }, fol = { 0 }, unp = { 0 }, sizes = { 0 };
    kdf7_t kdf = { 0 };
    int code = ARC_BAD, was_aes = 0;
    if (arc_raw_read(a, sh, 32, 0) != 32) return ARC_BAD;
    uint64_t off = 0, n = 0;
    for (int i = 0; i < 8; i++) {
        off |= (uint64_t)sh[12 + i] << (8 * i);
        n |= (uint64_t)sh[20 + i] << (8 * i);
    }
    uint32_t crc = sh[28] | sh[29] << 8 | sh[30] << 16 | (uint32_t)sh[31] << 24;
    long long raw = arc_part_start(a, arc_parts(a)->n);
    if (n == 0 || n > (uint64_t)HDR_MAX || off > (uint64_t)raw || 32 + off + n > (uint64_t)raw) {
        snprintf(err, errn, "the file is cut short, or a part is missing");
        return ARC_MISSING;
    }
    hdr = load(a, 32 + (long long)off, n, n, NULL, NULL);
    if (!hdr || crc32(0, hdr, (uInt)n) != crc) goto done;

    /* The header itself may be packed, and encrypted */
    for (int depth = 0; n > 0 && hdr[0] == 0x17 && depth < 4; depth++) {
        rd_t r = { hdr + 1, hdr + n, 0 };
        free_streams(&s);
        if (!read_streams(&r, &s) || s.nfolder != 1 || s.npack < 1) goto done;
        folder_t *f = &s.f[0];
        const coder_t *aes = NULL, *lz = NULL;
        uint64_t final = 0, mid = s.size[0];
        for (int i = 0; i < f->n; i++) {
            int bound = 0;
            for (int b = 0; b < f->nbind; b++) bound |= f->bind_out[b] == (unsigned)i;
            if (!bound) final = f->unp[i];
            if (f->c[i].aes) {
                aes = &f->c[i];
                mid = f->unp[i];
            } else if (!(f->c[i].idn == 1 && f->c[i].id[0] == 0)) {
                lz = &f->c[i];
            }
        }
        if (aes) {
            was_aes = 1;
            if (!pw || !pw[0]) {
                code = ARC_NEED_PASSWORD;
                goto done;
            }
            if (!aes_key(aes, pw, &kdf, key, iv)) goto done;
        }
        if (final == 0 || final > (uint64_t)HDR_MAX) goto done;
        uint8_t *packed = load(a, 32 + (long long)s.pos, s.size[0], mid < s.size[0] ? mid : s.size[0], aes ? key : NULL, iv);
        uint8_t *plain = packed ? malloc((size_t)final + 1) : NULL;
        int ok = plain != NULL;
        if (ok && lz) ok = unlzma(lz, packed, (size_t)mid, plain, (size_t)final);
        else if (ok) {
            ok = final <= s.size[0];
            if (ok) memcpy(plain, packed, (size_t)final);
        }
        if (ok && s.dig_end - s.dig >= 6 && s.dig[0] == 10 && s.dig[1] == 1) {
            uint32_t want = s.dig[2] | s.dig[3] << 8 | s.dig[4] << 16 | (uint32_t)s.dig[5] << 24;
            ok = crc32(0, plain, (uInt)final) == want;
        }
        free(packed);
        free(hdr);
        hdr = plain;
        n = final;
        if (!ok) {
            code = aes ? ARC_WRONG_PASSWORD : ARC_BAD;
            goto done;
        }
    }
    if (n < 2 || hdr[0] != 1) goto done;
    rd_t r = { hdr + 1, hdr + n, 0 };
    if (*r.p != 4) {  /* no packed data at all */
        code = was_aes ? ARC_BAD : arc_put_raw(a, 0, raw) ? ARC_OK : ARC_IO;
        goto done;
    }
    r.p++;
    free_streams(&s);
    if (!read_streams(&r, &s)) goto done;
    for (uint64_t i = 0; i < s.nfolder; i++)
        for (int k = 0; k < s.f[i].n; k++) {
            int bound = 0;
            for (int b = 0; b < s.f[i].nbind; b++) bound |= s.f[i].bind_out[b] == (unsigned)k;
            if (!bound && !arc_count(a, (long long)s.f[i].unp[k], NULL)) goto done;
        }
    if (!was_aes && !any_aes(&s)) {
        code = arc_put_raw(a, 0, raw) ? ARC_OK : ARC_IO;
        goto done;
    }
    if (any_aes(&s) && (!pw || !pw[0])) {
        code = ARC_NEED_PASSWORD;
        goto done;
    }

    /* Streams first: their total says where the header goes, which the first 32 bytes must tell */
    uint64_t data = 0, k = 0;
    for (int pass = 0; pass < 2; pass++) {
        long long at = 32 + (long long)s.pos;
        k = 0;
        if (pass == 1) {
            wr1(&out, 1);
            wr1(&out, 4);
            wr1(&out, 6);
            wr_num(&out, 0);
            wr_num(&out, s.npack);
            wr1(&out, 9);
            wr(&out, sizes.b, sizes.n);
            wr1(&out, 0);
            wr1(&out, 7);
            wr1(&out, 11);
            wr_num(&out, s.nfolder);
            wr1(&out, 0);
            wr(&out, fol.b, fol.n);
            wr1(&out, 12);
            wr(&out, unp.b, unp.n);
            wr(&out, s.dig, (size_t)(s.dig_end - s.dig));
            wr1(&out, 0);
            wr(&out, r.p, (size_t)(r.end - r.p));
            uint8_t nh[32];
            memcpy(nh, sh, 12);
            uint32_t hc = (uint32_t)crc32(0, out.b, (uInt)out.n);
            for (int i = 0; i < 8; i++) {
                nh[12 + i] = (uint8_t)(data >> (8 * i));
                nh[20 + i] = (uint8_t)((uint64_t)out.n >> (8 * i));
            }
            for (int i = 0; i < 4; i++) nh[28 + i] = (uint8_t)(hc >> (8 * i));
            uint32_t sc = (uint32_t)crc32(0, nh + 12, 20);
            for (int i = 0; i < 4; i++) nh[8 + i] = (uint8_t)(sc >> (8 * i));
            if (out.bad || fol.bad || unp.bad || sizes.bad || !arc_put_mem(a, nh, 32)) goto done;
        }
        for (uint64_t i = 0; i < s.nfolder; i++) {
            folder_t *f = &s.f[i];
            if (pass == 0 && !plain_folder(f, &fol, &unp)) goto done;
            for (unsigned p = 0; p < f->npack; p++, k++) {
                if (k >= s.npack) goto done;
                int aes = -1;
                unsigned in = 0;
                for (int c = 0; c < f->n; c++) {
                    if (f->c[c].aes && in == f->pack[p]) aes = c;
                    in += f->c[c].in;
                }
                uint64_t len = aes >= 0 ? f->unp[aes] : s.size[k];
                if (aes >= 0 && len > (s.size[k] & ~15ULL)) goto done;
                if (pass == 0) {
                    wr_num(&sizes, len);
                    data += len;
                } else if (aes >= 0) {
                    if (!aes_key(&f->c[aes], pw, &kdf, key, iv)) goto done;
                    arc_cipher_t *c = arc_cipher_new(a, key, 256, iv);
                    if (!c || !arc_cipher_add(c, at, (long long)s.size[k]) || !arc_put_cipher(a, c, (long long)len)) goto done;
                } else if (!arc_put_raw(a, at, (long long)len)) {
                    goto done;
                }
                at += (long long)s.size[k];
            }
        }
    }
    code = arc_put_mem(a, out.b, out.n) ? ARC_OK : ARC_IO;
done:
    free_streams(&s);
    free(hdr);
    free(out.b);
    free(fol.b);
    free(unp.b);
    free(sizes.b);
    return code;
}
