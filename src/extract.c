#include "extract.h"
#include "arc.h"
#include "fs.h"
#include "log.h"

#include <archive.h>
#include <archive_entry.h>
#include <errno.h>
#include <fcntl.h>
#include <mbedtls/md.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include "archive_platform.h"
#include "archive_blake2.h"

#define READ_BUF   (1024 * 1024)
#define WRITE_BUF  (4 * 1024 * 1024)
#define MARGIN     (256LL * 1024 * 1024)  /* kept free on the drive */
#define CHECK_EACH (256LL * 1024 * 1024)
#define OUT_MAX    (FS_PATH_MAX * 2)

static struct {
    char path[FS_PATH_MAX], to[FS_PATH_MAX], password[256];
    int delete_after;
} g_req;

typedef struct {
    arc_t *a;
    long long pos;
    char *buf;
} source_t;

static la_ssize_t src_read(struct archive *la, void *data, const void **out)
{
    source_t *s = data;
    long long n = arc_read(s->a, s->buf, READ_BUF, s->pos);
    if (n < 0) {
        archive_set_error(la, EIO, "the archive could not be read from the drive");
        return ARCHIVE_FATAL;
    }
    s->pos += n;
    *out = s->buf;
    return (la_ssize_t)n;
}

static la_int64_t src_seek(struct archive *la, void *data, la_int64_t off, int whence)
{
    source_t *s = data;
    long long base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? s->pos : arc_size(s->a);
    (void)la;
    if (base + off < 0) return ARCHIVE_FATAL;
    s->pos = base + off;
    return s->pos;
}

static la_int64_t src_skip(struct archive *la, void *data, la_int64_t n)
{
    source_t *s = data;
    (void)la;
    if (n > arc_size(s->a) - s->pos) n = arc_size(s->a) - s->pos;
    s->pos += n;
    return n;
}

static void wipe_password(void)
{
    volatile char *p = g_req.password;
    for (size_t i = 0; i < sizeof(g_req.password); i++) p[i] = 0;
}

/* Where an entry goes under root. Returns 0 for a name that tries to leave it or is too long. */
static int safe_path(const char *root, const char *name, char *out)
{
    size_t o = (size_t)snprintf(out, OUT_MAX, "%s", root);
    int parts = 0;
    while (*name) {
        size_t n = strcspn(name, "/\\");
        if (n > 0 && !(n == 1 && name[0] == '.')) {
            char comp[1024], clean[256];
            if (n >= sizeof(comp) || (n == 2 && name[0] == '.' && name[1] == '.')) return 0;
            memcpy(comp, name, n);
            comp[n] = 0;
            fs_clean_name(comp, clean, sizeof(clean));
            int k = snprintf(out + o, OUT_MAX - o, "/%s", clean);
            if (k < 0 || o + (size_t)k >= FS_PATH_MAX - 1) return 0;
            o += (size_t)k;
            parts++;
        }
        name += n;
        if (*name) name++;
    }
    return parts > 0;
}

/* Creates the folders of path below root */
static int make_dirs(const char *root, const char *path, int last_too)
{
    char p[OUT_MAX];
    snprintf(p, sizeof(p), "%s", path);
    for (char *s = p + strlen(root) + 1; *s; s++)
        if (*s == '/') {
            *s = 0;
            if (mkdir(p, 0777) != 0 && errno != EEXIST) return 0;
            *s = '/';
        }
    return !last_too || mkdir(p, 0777) == 0 || errno == EEXIST;
}

static int write_all(int fd, const char *b, size_t n)
{
    while (n) {
        ssize_t w = write(fd, b, n);
        if (w <= 0) return 0;
        b += w;
        n -= (size_t)w;
    }
    return 1;
}

typedef struct {
    const arc_mac_t *mac;
    uint32_t crc;
    blake2sp_state *b2;
} sum_t;

static int mac_ok(sum_t *s)
{
    uint8_t d[32], raw[32];
    if (!s->mac) return 1;
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (s->mac->kind == 1) {
        uint32_t v = 0;
        for (int i = 0; i < 4; i++) raw[i] = (uint8_t)(s->crc >> (8 * i));
        mbedtls_md_hmac(md, s->mac->key, 32, raw, 4, d);
        for (int i = 0; i < 32; i++) v ^= (uint32_t)d[i] << ((i & 3) * 8);
        for (int i = 0; i < 4; i++)
            if (s->mac->want[i] != (uint8_t)(v >> (8 * i))) return 0;
        return 1;
    }
    blake2sp_final(s->b2, raw, 32);
    mbedtls_md_hmac(md, s->mac->key, 32, raw, 32, d);
    return !memcmp(d, s->mac->want, 32);
}

/* A name that says what it holds when the archive gave none we can read */
static const char *entry_name(struct archive_entry *e)
{
    const char *n = archive_entry_pathname(e);
    if (!n) n = archive_entry_pathname_utf8(e);
    return n ? n : "";
}

static int fail_la(struct archive *la, int had_password, const char *name)
{
    const char *m = archive_error_string(la);
    char msg[192];
    if (!m) m = "unknown error";
    if (strstr(m, "unavailable") || strstr(m, "nsupported") || strstr(m, "not supported")) {
        snprintf(msg, sizeof(msg), "this kind of archive is not supported (%.110s)", m);
        fs_job_error("unsupported", msg);
        return 0;
    }
    if (strstr(m, "assphrase") || strstr(m, "ncrypt")) {
        fs_job_error(had_password ? "wrong_password" : "need_password", had_password ? "wrong password" : "password needed");
        return 0;
    }
    snprintf(msg, sizeof(msg), "%s%s: %.90s", had_password ? "wrong password, or damaged: " : "damaged: ", name, m);
    fs_job_error("damaged", msg);
    return 0;
}

static int free_for(const char *dir, long long need)
{
    long long have = fs_free_bytes(dir);
    char msg[160];
    if (have < 0 || have >= need + MARGIN) return 1;
    snprintf(msg, sizeof(msg), "not enough space: needs %.2f GB, %.2f GB free", (double)(need + MARGIN) / 1073741824.0,
             (double)have / 1073741824.0);
    fs_job_error("space", msg);
    return 0;
}

static int run(arc_t *a, const char *tmp)
{
    char msg[192], path[OUT_MAX], name[300];
    source_t src = { a, 0, malloc(READ_BUF) };
    char *out = malloc(WRITE_BUF);
    blake2sp_state *b2 = malloc(sizeof(*b2));
    struct archive *la = archive_read_new();
    int ok = src.buf && out && b2 && la, index = 0, had_pw = g_req.password[0] != 0, r;
    long long since_check = 0;
    if (!ok) fs_job_error("memory", "out of memory");
    if (ok) {
        archive_read_support_format_zip(la);
        archive_read_support_format_7zip(la);
        archive_read_support_format_rar(la);
        archive_read_support_format_rar5(la);
        archive_read_set_option(la, "zip", "ignorecrc32", NULL);
        if (had_pw) archive_read_add_passphrase(la, g_req.password);
        archive_read_set_read_callback(la, src_read);
        archive_read_set_seek_callback(la, src_seek);
        archive_read_set_skip_callback(la, src_skip);
        archive_read_set_callback_data(la, &src);
        if (archive_read_open1(la) < ARCHIVE_WARN) ok = fail_la(la, had_pw, "archive");
    }
    while (ok && !fs_job_cancelled()) {
        struct archive_entry *e;
        r = archive_read_next_header(la, &e);
        if (r == ARCHIVE_EOF) break;
        if (r < ARCHIVE_WARN) {
            ok = fail_la(la, had_pw, "archive");
            break;
        }
        snprintf(name, sizeof(name), "%s", entry_name(e));
        sum_t sum = { arc_mac(a, index++), 0, b2 };
        if (archive_entry_symlink(e) || archive_entry_filetype(e) == AE_IFLNK) {
            log_line("extract: link left out");
            continue;
        }
        if (archive_entry_hardlink(e)) {
            fs_job_error("damaged", "this archive uses file references, which are not supported");
            ok = 0;
            break;
        }
        if (!safe_path(tmp, name, path)) {
            fs_job_error("unsafe", "the archive has a file name that is not allowed");
            ok = 0;
            break;
        }
        if (archive_entry_filetype(e) == AE_IFDIR) {
            ok = make_dirs(tmp, path, 1);
            if (!ok) fs_job_error("write", "cannot create a folder on the drive");
            continue;
        }
        fs_job_current(path);
        int fd = make_dirs(tmp, path, 0) ? open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666) : -1;
        if (fd < 0) {
            snprintf(msg, sizeof(msg), "cannot create a file on the drive (%s)", strerror(errno));
            fs_job_error("write", msg);
            ok = 0;
            break;
        }
        if (sum.mac && sum.mac->kind == 2) blake2sp_init(b2, 32);
        size_t fill = 0;
        for (;;) {
            la_ssize_t n = fs_job_cancelled() ? 0 : archive_read_data(la, out + fill, WRITE_BUF - fill);
            if (n < 0) {
                ok = fail_la(la, had_pw, name);
                break;
            }
            if (sum.mac && sum.mac->kind == 1) sum.crc = (uint32_t)crc32(sum.crc, (Bytef *)out + fill, (uInt)n);
            if (sum.mac && sum.mac->kind == 2) blake2sp_update(b2, (uint8_t *)out + fill, (size_t)n);
            fill += (size_t)n;
            if (fill == WRITE_BUF || (n == 0 && fill)) {
                if (!write_all(fd, out, fill)) {
                    snprintf(msg, sizeof(msg), "cannot write the file: %s",
                             errno == ENOSPC ? "drive full" : errno == EFBIG ? "too large for this drive" : strerror(errno));
                    fs_job_error("write", msg);
                    ok = 0;
                    break;
                }
                fs_job_add((long long)fill);
                since_check += (long long)fill;
                fill = 0;
                if (since_check >= CHECK_EACH) {
                    since_check = 0;
                    if (!(ok = free_for(tmp, 0))) break;
                }
            }
            if (n == 0) break;
        }
        if (close(fd) != 0 && ok) {
            fs_job_error("write", "cannot write the file");
            ok = 0;
        }
        if (ok && !fs_job_cancelled() && !mac_ok(&sum)) {
            snprintf(msg, sizeof(msg), "damaged: %.120s", name);
            fs_job_error("damaged", msg);
            ok = 0;
        }
    }
    if (la) archive_read_free(la);
    free(src.buf);
    free(out);
    free(b2);
    return ok && !fs_job_cancelled();
}

/* The folder an archive opens into: its name without .part1.rar, .zip.001 and the like */
static void base_name(const char *path, char *out, size_t n)
{
    const char *s = strrchr(path, '/') + 1;
    char clean[256];
    fs_clean_name(s, clean, sizeof(clean));
    for (int again = 1; again;) {
        char *dot = strrchr(clean, '.');
        again = 0;
        if (!dot || dot == clean) break;
        int num = dot[1] && strspn(dot + 1, "0123456789") == strlen(dot + 1);
        int part = !strncasecmp(dot, ".part", 5) && dot[5] && strspn(dot + 5, "0123456789") == strlen(dot + 5);
        int vol = strlen(dot) == 4 && strchr("rRsSzZ", dot[1]) && strspn(dot + 2, "0123456789") == 2;
        if (!strcasecmp(dot, ".rar") || !strcasecmp(dot, ".zip") || !strcasecmp(dot, ".7z") || part || vol ||
            (num && strlen(dot) == 4)) {
            *dot = 0;
            again = 1;
        }
    }
    snprintf(out, n, "%s", clean);
}

static int job(void)
{
    char err[160], base[256], tmp[OUT_MAX], final[OUT_MAX];
    static const char *const codes[] = { "", "damaged", "missing", "need_password", "wrong_password", "read" };
    int code, known, ok = 0;
    fs_job_current(g_req.path);
    arc_t *a = arc_open(g_req.path, g_req.password, &code, err, sizeof(err));
    if (!a) {
        fs_job_error(codes[code], code == ARC_NEED_PASSWORD ? "password needed" : code == ARC_WRONG_PASSWORD ? "wrong password" : err);
        wipe_password();
        return 0;
    }
    const arc_parts_t *p = arc_parts(a);
    long long need = arc_unpacked(a, &known);
    log_line("extract: %s, %d part(s), %lld bytes unpacked%s", strrchr(g_req.path, '/') + 1, p->n, need, known ? "" : " or more");
    fs_job_total(need);
    base_name(g_req.path, base, sizeof(base));
    snprintf(tmp, sizeof(tmp), "%s/%s.extracting", g_req.to, base);
    for (int i = 0; i < p->n; i++)
        if (fs_path_busy(p->path[i])) {
            fs_job_error("busy", "a part is still being downloaded");
            goto out;
        }
    if (!free_for(g_req.to, need)) goto out;
    if (arc_largest(a) >= 4294967295LL && fs_is_fat32(g_req.to)) {
        fs_job_error("space", "this drive is FAT32 and the archive has a file larger than 4 GB");
        goto out;
    }
    if (mkdir(tmp, 0777) != 0) {
        snprintf(err, sizeof(err), errno == EEXIST ? "%s.extracting is left from before: delete it first" : "cannot create a folder in the target (%s)",
                 errno == EEXIST ? base : strerror(errno));
        fs_job_error("write", err);
        goto out;
    }
    ok = run(a, tmp);
    if (ok) {
        fs_free_name(g_req.to, base, final, sizeof(final));
        if (rename(tmp, final) != 0) {
            fs_job_error("write", "the files were extracted but the folder could not be renamed");
            ok = 0;
        } else {
            log_line("extract: done");
        }
    } else {
        fs_remove_tree(tmp);
    }
    for (int i = 0; ok && g_req.delete_after && i < p->n; i++) {
        if (unlink(p->path[i]) == 0) fs_tell_changed(p->path[i], NULL);
        else log_line("extract: %s could not be deleted (%s)", p->path[i], strerror(errno));
    }
out:
    arc_close(a);
    wipe_password();
    return ok;
}

int extract_start(const char *path, const char *to, const char *password, int delete_after, char *err, size_t errn)
{
    char p[FS_PATH_MAX], d[FS_PATH_MAX];
    struct stat st;
    if (!fs_resolve(path, p, sizeof(p)) || stat(p, &st) != 0 || !S_ISREG(st.st_mode)) {
        snprintf(err, errn, "the archive was not found in the allowed drives");
        return 0;
    }
    if (!fs_resolve(to, d, sizeof(d)) || stat(d, &st) != 0 || !S_ISDIR(st.st_mode)) {
        snprintf(err, errn, "the target folder is outside the allowed drives");
        return 0;
    }
    if (!fs_job_begin(p, d, err, errn)) return 0;
    snprintf(g_req.path, sizeof(g_req.path), "%s", p);
    snprintf(g_req.to, sizeof(g_req.to), "%s", d);
    snprintf(g_req.password, sizeof(g_req.password), "%s", password ? password : "");
    g_req.delete_after = delete_after;
    return fs_job_launch(job, err, errn);
}
