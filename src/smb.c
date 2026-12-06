#include "smb.h"
#include "log.h"
#include "settings.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "smb2.h"
#include "libsmb2.h"

#define SMB_SESSIONS 8
#define SMB_CHUNK    (512 * 1024)

typedef struct {
    int used;
    char host[128];
    char share[128];
    char user[128];
    char pass[128];
    struct smb2_context *ctx;
    pthread_mutex_t lock;
} smb_sess_t;

struct smb_file {
    struct smb2_context *ctx;
    struct smb2fh *fh;
    pthread_mutex_t lock;
    long long pos;
};

static pthread_mutex_t g_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static smb_sess_t g_pool[SMB_SESSIONS];
static int g_pool_init;

static void ensure_pool(void)
{
    if (g_pool_init) return;
    for (int i = 0; i < SMB_SESSIONS; i++) pthread_mutex_init(&g_pool[i].lock, NULL);
    g_pool_init = 1;
}

int smb_is_path(const char *path)
{
    return path && !strncasecmp(path, "smb://", 6);
}

int smb_parse_url(const char *url, char *host, size_t hn, char *share, size_t sn, char *rel, size_t rn)
{
    if (!smb_is_path(url)) return 0;
    const char *p = url + 6;
    for (const char *c = p; *c; c++)
        if ((unsigned char)*c < ' ' || *c == 127 || *c == '\\' || *c == '?' || *c == '#') return 0;

    size_t hlen = strcspn(p, "/");
    if (hlen == 0 || hlen >= hn || memchr(p, '@', hlen)) return 0;
    for (size_t i = 0; i < hlen; i++) {
        if (isspace((unsigned char)p[i])) return 0;
        host[i] = (char)tolower((unsigned char)p[i]);
    }
    host[hlen] = 0;

    p += hlen;
    if (*p != '/') return 0;
    p++;
    size_t slen = strcspn(p, "/");
    if (slen == 0 || slen >= sn) return 0;
    if ((slen == 1 && p[0] == '.') || (slen == 2 && p[0] == '.' && p[1] == '.')) return 0;
    memcpy(share, p, slen);
    share[slen] = 0;

    p += slen;
    size_t ro = 0;
    while (*p == '/') p++;
    while (*p) {
        size_t seg = strcspn(p, "/");
        if (seg == 0) break;
        if ((seg == 1 && p[0] == '.') || (seg == 2 && p[0] == '.' && p[1] == '.')) return 0;
        if (ro && ro + 1 >= rn) return 0;
        if (ro) rel[ro++] = '/';
        if (ro + seg >= rn) return 0;
        memcpy(rel + ro, p, seg);
        ro += seg;
        p += seg;
        while (*p == '/') p++;
    }
    if (rn) rel[ro] = 0;
    return 1;
}

static int join_url(const char *host, const char *share, const char *rel, char *out, size_t n)
{
    int k = rel[0] ? snprintf(out, n, "smb://%s/%s/%s", host, share, rel) : snprintf(out, n, "smb://%s/%s", host, share);
    return k > 0 && (size_t)k < n;
}

int smb_resolve_path(const char *path, char *out, size_t n)
{
    char host[128], share[128], rel[512];
    if (!smb_parse_url(path, host, sizeof(host), share, sizeof(share), rel, sizeof(rel))) return 0;
    smb_share_t *shares = calloc(SETTINGS_SMB_MAX, sizeof(*shares));
    if (!shares) return 0;
    int count = settings_smb_list(shares, SETTINGS_SMB_MAX);
    int allowed = 0;
    for (int i = 0; i < count && !allowed; i++) {
        char rh[128], rs[128], rrel[512];
        if (!smb_parse_url(shares[i].url, rh, sizeof(rh), rs, sizeof(rs), rrel, sizeof(rrel))) continue;
        if (strcmp(host, rh) || strcasecmp(share, rs)) continue;
        if (!rrel[0]) {
            allowed = 1;
        } else {
            size_t rlen = strlen(rrel);
            if (!strncmp(rel, rrel, rlen) && (rel[rlen] == 0 || rel[rlen] == '/')) allowed = 1;
        }
    }
    free(shares);
    return allowed && join_url(host, share, rel, out, n);
}

static struct smb2_context *open_ctx(const char *host, const char *share, const char *user, const char *pass,
                                     char *err, size_t errn)
{
    struct smb2_context *ctx = smb2_init_context();
    if (!ctx) {
        if (err && errn) snprintf(err, errn, "out of memory");
        return NULL;
    }
    smb2_set_security_mode(ctx, SMB2_NEGOTIATE_SIGNING_ENABLED);
    if (user && user[0]) {
        smb2_set_user(ctx, user);
        smb2_set_password(ctx, pass ? pass : "");
    } else {
        smb2_set_user(ctx, "guest");
        smb2_set_password(ctx, "");
    }
    if (smb2_connect_share(ctx, host, share, NULL) != 0) {
        if (err && errn) snprintf(err, errn, "%s", smb2_get_error(ctx));
        smb2_destroy_context(ctx);
        return NULL;
    }
    return ctx;
}

int smb_probe(const char *url, const char *user, const char *pass, char *err, size_t errn)
{
    char host[128], share[128], rel[512];
    if (!smb_parse_url(url, host, sizeof(host), share, sizeof(share), rel, sizeof(rel))) {
        snprintf(err, errn, "invalid smb:// URL (use smb://host/share)");
        return 0;
    }
    struct smb2_context *ctx = open_ctx(host, share, user, pass, err, errn);
    if (!ctx) return 0;
    if (rel[0]) {
        struct smb2_stat_64 st;
        if (smb2_stat(ctx, rel, &st) != 0 || st.smb2_type != SMB2_TYPE_DIRECTORY) {
            snprintf(err, errn, "SMB folder not found: %s", rel);
            smb2_disconnect_share(ctx);
            smb2_destroy_context(ctx);
            return 0;
        }
    }
    smb2_disconnect_share(ctx);
    smb2_destroy_context(ctx);
    return 1;
}

void smb_reset_sessions(void)
{
    pthread_mutex_lock(&g_pool_lock);
    ensure_pool();
    for (int i = 0; i < SMB_SESSIONS; i++) {
        if (!g_pool[i].used) continue;
        pthread_mutex_lock(&g_pool[i].lock);
        if (g_pool[i].ctx) {
            smb2_disconnect_share(g_pool[i].ctx);
            smb2_destroy_context(g_pool[i].ctx);
            g_pool[i].ctx = NULL;
        }
        g_pool[i].used = 0;
        pthread_mutex_unlock(&g_pool[i].lock);
    }
    pthread_mutex_unlock(&g_pool_lock);
}

static smb_sess_t *acquire_sess(const char *host, const char *share, char *err, size_t errn)
{
    char user[128] = "", pass[128] = "";
    if (!settings_smb_creds(host, share, user, sizeof(user), pass, sizeof(pass))) {
        if (err && errn) snprintf(err, errn, "SMB share not configured");
        return NULL;
    }
    pthread_mutex_lock(&g_pool_lock);
    ensure_pool();
    smb_sess_t *slot = NULL;
    for (int i = 0; i < SMB_SESSIONS; i++) {
        if (g_pool[i].used && !strcmp(g_pool[i].host, host) && !strcasecmp(g_pool[i].share, share)) {
            slot = &g_pool[i];
            break;
        }
    }
    if (!slot) {
        for (int i = 0; i < SMB_SESSIONS; i++) {
            if (!g_pool[i].used) {
                slot = &g_pool[i];
                break;
            }
        }
    }
    if (!slot) slot = &g_pool[0];
    pthread_mutex_lock(&slot->lock);
    if (!slot->used || strcmp(slot->host, host) || strcasecmp(slot->share, share) ||
        strcmp(slot->user, user) || strcmp(slot->pass, pass)) {
        if (slot->ctx) {
            smb2_disconnect_share(slot->ctx);
            smb2_destroy_context(slot->ctx);
            slot->ctx = NULL;
        }
        slot->used = 1;
        snprintf(slot->host, sizeof(slot->host), "%s", host);
        snprintf(slot->share, sizeof(slot->share), "%s", share);
        snprintf(slot->user, sizeof(slot->user), "%s", user);
        snprintf(slot->pass, sizeof(slot->pass), "%s", pass);
    }
    pthread_mutex_unlock(&g_pool_lock);
    if (!slot->ctx) {
        slot->ctx = open_ctx(host, share, user, pass, err, errn);
        if (!slot->ctx) {
            pthread_mutex_unlock(&slot->lock);
            return NULL;
        }
    }
    return slot;
}

static void drop_sess_ctx(smb_sess_t *s)
{
    if (s->ctx) {
        smb2_disconnect_share(s->ctx);
        smb2_destroy_context(s->ctx);
        s->ctx = NULL;
    }
}

int smb_stat(const char *path, smb_stat_t *st)
{
    char norm[512], host[128], share[128], rel[512];
    if (!smb_resolve_path(path, norm, sizeof(norm)) ||
        !smb_parse_url(norm, host, sizeof(host), share, sizeof(share), rel, sizeof(rel)))
        return 0;
    smb_sess_t *s = acquire_sess(host, share, NULL, 0);
    if (!s) return 0;
    struct smb2_stat_64 raw;
    int r = smb2_stat(s->ctx, rel, &raw);
    if (r < 0 && (r == -ECONNRESET || r == -EPIPE || r == -ENOTCONN || r == -ETIMEDOUT)) {
        drop_sess_ctx(s);
        s->ctx = open_ctx(s->host, s->share, s->user, s->pass, NULL, 0);
        if (s->ctx) r = smb2_stat(s->ctx, rel, &raw);
    }
    pthread_mutex_unlock(&s->lock);
    if (r != 0) return 0;
    st->dir = raw.smb2_type == SMB2_TYPE_DIRECTORY;
    st->size = (long long)raw.smb2_size;
    st->mtime = (long long)raw.smb2_mtime;
    return 1;
}

int smb_statvfs(const char *path, long long *free_b, long long *total_b)
{
    char norm[512], host[128], share[128], rel[512];
    if (!smb_resolve_path(path, norm, sizeof(norm)) ||
        !smb_parse_url(norm, host, sizeof(host), share, sizeof(share), rel, sizeof(rel)))
        return 0;
    smb_sess_t *s = acquire_sess(host, share, NULL, 0);
    if (!s) return 0;
    struct smb2_statvfs vfs;
    int r = smb2_statvfs(s->ctx, rel, &vfs);
    if (r < 0 && (r == -ECONNRESET || r == -EPIPE || r == -ENOTCONN || r == -ETIMEDOUT)) {
        drop_sess_ctx(s);
        s->ctx = open_ctx(s->host, s->share, s->user, s->pass, NULL, 0);
        if (s->ctx) r = smb2_statvfs(s->ctx, rel, &vfs);
    }
    pthread_mutex_unlock(&s->lock);
    if (r != 0) return 0;
    unsigned long long bsize = vfs.f_bsize ? vfs.f_bsize : 4096ULL;
    *free_b = (long long)(vfs.f_bavail * bsize);
    *total_b = (long long)(vfs.f_blocks * bsize);
    return 1;
}

int smb_list(const char *path, smb_entry_t *out, int max, char *err, size_t errn)
{
    char norm[512], host[128], share[128], rel[512];
    if (!smb_resolve_path(path, norm, sizeof(norm)) ||
        !smb_parse_url(norm, host, sizeof(host), share, sizeof(share), rel, sizeof(rel))) {
        snprintf(err, errn, "folder outside the allowed drives");
        return -1;
    }
    smb_sess_t *s = acquire_sess(host, share, err, errn);
    if (!s) return -1;
    struct smb2dir *dir = smb2_opendir(s->ctx, rel);
    if (!dir) {
        drop_sess_ctx(s);
        s->ctx = open_ctx(s->host, s->share, s->user, s->pass, err, errn);
        if (s->ctx) dir = smb2_opendir(s->ctx, rel);
    }
    if (!dir) {
        if (s->ctx && err && errn && !err[0]) snprintf(err, errn, "%s", smb2_get_error(s->ctx));
        pthread_mutex_unlock(&s->lock);
        return -1;
    }
    int n = 0;
    struct smb2dirent *de;
    while (n < max && (de = smb2_readdir(s->ctx, dir)) != NULL) {
        if (!strcmp(de->name, ".") || !strcmp(de->name, "..")) continue;
        snprintf(out[n].name, sizeof(out[n].name), "%s", de->name);
        out[n].dir = de->st.smb2_type == SMB2_TYPE_DIRECTORY;
        out[n].size = (long long)de->st.smb2_size;
        out[n].mtime = (long long)de->st.smb2_mtime;
        n++;
    }
    smb2_closedir(s->ctx, dir);
    pthread_mutex_unlock(&s->lock);
    return n;
}

int smb_mkdir(const char *path, char *err, size_t errn)
{
    char norm[512], host[128], share[128], rel[512];
    if (!smb_resolve_path(path, norm, sizeof(norm)) ||
        !smb_parse_url(norm, host, sizeof(host), share, sizeof(share), rel, sizeof(rel)) || !rel[0]) {
        snprintf(err, errn, "folder outside the allowed drives");
        return 0;
    }
    smb_sess_t *s = acquire_sess(host, share, err, errn);
    if (!s) return 0;
    int r = smb2_mkdir(s->ctx, rel);
    if (r != 0 && err && errn) snprintf(err, errn, "%s", smb2_get_error(s->ctx));
    pthread_mutex_unlock(&s->lock);
    return r == 0;
}

int smb_rmdir(const char *path, char *err, size_t errn)
{
    char norm[512], host[128], share[128], rel[512];
    if (!smb_resolve_path(path, norm, sizeof(norm)) ||
        !smb_parse_url(norm, host, sizeof(host), share, sizeof(share), rel, sizeof(rel)) || !rel[0]) {
        snprintf(err, errn, "folder outside the allowed drives");
        return 0;
    }
    smb_sess_t *s = acquire_sess(host, share, err, errn);
    if (!s) return 0;
    int r = smb2_rmdir(s->ctx, rel);
    if (r != 0 && err && errn) snprintf(err, errn, "%s", smb2_get_error(s->ctx));
    pthread_mutex_unlock(&s->lock);
    return r == 0;
}

int smb_unlink(const char *path, char *err, size_t errn)
{
    char norm[512], host[128], share[128], rel[512];
    if (!smb_resolve_path(path, norm, sizeof(norm)) ||
        !smb_parse_url(norm, host, sizeof(host), share, sizeof(share), rel, sizeof(rel)) || !rel[0]) {
        snprintf(err, errn, "file outside the allowed drives");
        return 0;
    }
    smb_sess_t *s = acquire_sess(host, share, err, errn);
    if (!s) return 0;
    int r = smb2_unlink(s->ctx, rel);
    if (r != 0 && err && errn) snprintf(err, errn, "%s", smb2_get_error(s->ctx));
    pthread_mutex_unlock(&s->lock);
    return r == 0;
}

int smb_rename(const char *from, const char *to, char *err, size_t errn)
{
    char nf[512], nt[512], hf[128], sf[128], rf[512], ht[128], st[128], rt[512];
    if (!smb_resolve_path(from, nf, sizeof(nf)) || !smb_resolve_path(to, nt, sizeof(nt)) ||
        !smb_parse_url(nf, hf, sizeof(hf), sf, sizeof(sf), rf, sizeof(rf)) ||
        !smb_parse_url(nt, ht, sizeof(ht), st, sizeof(st), rt, sizeof(rt)) || !rf[0] || !rt[0]) {
        snprintf(err, errn, "path outside the allowed drives");
        return 0;
    }
    if (strcmp(hf, ht) || strcasecmp(sf, st)) {
        snprintf(err, errn, "cannot rename across SMB shares");
        return 0;
    }
    smb_sess_t *s = acquire_sess(hf, sf, err, errn);
    if (!s) return 0;
    int r = smb2_rename(s->ctx, rf, rt);
    if (r != 0 && err && errn) snprintf(err, errn, "%s", smb2_get_error(s->ctx));
    pthread_mutex_unlock(&s->lock);
    return r == 0;
}

static smb_file_t *open_file(const char *path, int flags, char *err, size_t errn)
{
    char norm[512], host[128], share[128], rel[512], user[128] = "", pass[128] = "";
    if (!smb_resolve_path(path, norm, sizeof(norm)) ||
        !smb_parse_url(norm, host, sizeof(host), share, sizeof(share), rel, sizeof(rel)) || !rel[0]) {
        if (err && errn) snprintf(err, errn, "path outside the allowed drives");
        return NULL;
    }
    if (!settings_smb_creds(host, share, user, sizeof(user), pass, sizeof(pass))) {
        if (err && errn) snprintf(err, errn, "SMB share not configured");
        return NULL;
    }
    smb_file_t *f = calloc(1, sizeof(*f));
    if (!f) return NULL;
    pthread_mutex_init(&f->lock, NULL);
    f->ctx = open_ctx(host, share, user, pass, err, errn);
    if (!f->ctx) {
        free(f);
        return NULL;
    }
    f->fh = smb2_open(f->ctx, rel, flags);
    if (!f->fh) {
        if (err && errn) snprintf(err, errn, "%s", smb2_get_error(f->ctx));
        smb2_disconnect_share(f->ctx);
        smb2_destroy_context(f->ctx);
        free(f);
        return NULL;
    }
    return f;
}

smb_file_t *smb_open_read(const char *path, char *err, size_t errn)
{
    return open_file(path, O_RDONLY, err, errn);
}

smb_file_t *smb_open_write(const char *path, int create, int trunc, char *err, size_t errn)
{
    int flags = O_RDWR;
    if (create) flags |= O_CREAT;
    if (trunc) flags |= O_TRUNC;
    return open_file(path, flags, err, errn);
}

long long smb_pread(smb_file_t *f, void *buf, size_t len, long long off)
{
    if (!f || off < 0) return -1;
    pthread_mutex_lock(&f->lock);
    size_t done = 0;
    while (done < len) {
        size_t want = len - done;
        if (want > SMB_CHUNK) want = SMB_CHUNK;
        int r = smb2_pread(f->ctx, f->fh, (uint8_t *)buf + done, (uint32_t)want, (uint64_t)(off + (long long)done));
        if (r < 0) {
            pthread_mutex_unlock(&f->lock);
            return done ? (long long)done : -1;
        }
        if (r == 0) break;
        done += (size_t)r;
        if ((size_t)r < want) break;
    }
    pthread_mutex_unlock(&f->lock);
    return (long long)done;
}

long long smb_pwrite(smb_file_t *f, const void *buf, size_t len, long long off)
{
    if (!f || off < 0) return -1;
    pthread_mutex_lock(&f->lock);
    size_t done = 0;
    while (done < len) {
        size_t want = len - done;
        if (want > SMB_CHUNK) want = SMB_CHUNK;
        int r = smb2_pwrite(f->ctx, f->fh, (const uint8_t *)buf + done, (uint32_t)want,
                            (uint64_t)(off + (long long)done));
        if (r <= 0) {
            pthread_mutex_unlock(&f->lock);
            return done ? (long long)done : -1;
        }
        done += (size_t)r;
    }
    pthread_mutex_unlock(&f->lock);
    return (long long)done;
}

long long smb_read(smb_file_t *f, void *buf, size_t len)
{
    long long r = smb_pread(f, buf, len, f ? f->pos : 0);
    if (r > 0 && f) f->pos += r;
    return r;
}

long long smb_write(smb_file_t *f, const void *buf, size_t len)
{
    long long r = smb_pwrite(f, buf, len, f ? f->pos : 0);
    if (r > 0 && f) f->pos += r;
    return r;
}

int smb_ftruncate(smb_file_t *f, long long size)
{
    if (!f || size < 0) return 0;
    pthread_mutex_lock(&f->lock);
    int r = smb2_ftruncate(f->ctx, f->fh, (uint64_t)size);
    pthread_mutex_unlock(&f->lock);
    return r == 0;
}

void smb_close(smb_file_t *f)
{
    if (!f) return;
    pthread_mutex_lock(&f->lock);
    if (f->fh) smb2_close(f->ctx, f->fh);
    if (f->ctx) {
        smb2_disconnect_share(f->ctx);
        smb2_destroy_context(f->ctx);
    }
    pthread_mutex_unlock(&f->lock);
    pthread_mutex_destroy(&f->lock);
    free(f);
}
