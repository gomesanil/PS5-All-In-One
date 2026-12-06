#include "fs.h"
#include "log.h"
#include "settings.h"
#include "smb.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#ifdef __PROSPERO__
#include <sys/mount.h>
#include <sys/param.h>
#endif

#define MAX_ROOTS    16
#define COPY_BUF     (1024 * 1024)
#define JOB_MAX      256
#define FS_QUEUE_MAX 16

static const char *g_default_roots[] = {
    "/data", "/mnt/usb0", "/mnt/usb1", "/mnt/usb2", "/mnt/usb3", "/mnt/usb4", "/mnt/usb5", "/mnt/usb6", "/mnt/usb7",
    "/mnt/ext0", "/mnt/ext1",
};
static char g_roots[MAX_ROOTS][FS_PATH_MAX];
static int g_nroots = -1;
static int (*g_busy)(const char *path);
static void (*g_changed)(const char *from, const char *to);

void fs_set_roots(const char *const *roots, int n)
{
    g_nroots = 0;
    for (int i = 0; i < n && i < MAX_ROOTS; i++) snprintf(g_roots[g_nroots++], FS_PATH_MAX, "%s", roots[i]);
}

void fs_set_busy_check(int (*busy)(const char *path))
{
    g_busy = busy;
}

void fs_set_changed(void (*changed)(const char *from, const char *to))
{
    g_changed = changed;
}

void fs_tell_changed(const char *from, const char *to)
{
    if (g_changed) g_changed(from, to);
}

static void ensure_roots(void)
{
    if (g_nroots < 0)
        fs_set_roots(g_default_roots, (int)(sizeof(g_default_roots) / sizeof(g_default_roots[0])));
}

/* A root counts when it exists and, for the drives, is a mount point of its own: an empty
 * /mnt/usb0 left on the system drive is not a USB drive */
static int root_mounted(const char *root)
{
    struct stat st;
    if (stat(root, &st) != 0 || !S_ISDIR(st.st_mode)) return 0;
#ifdef __PROSPERO__
    if (strcmp(root, "/data") != 0) {
        struct statfs sf;
        if (statfs(root, &sf) != 0 || strcmp(sf.f_mntonname, root) != 0) return 0;
    }
#endif
    return 1;
}

/* path inside (or equal to) dir, both resolved */
static int inside(const char *path, const char *dir)
{
    size_t n = strlen(dir);
    if (n > 1 && dir[n - 1] == '/') n--;
    return strncmp(path, dir, n) == 0 && (path[n] == 0 || path[n] == '/');
}

/* The resolved root holding a resolved path, or NULL */
static const char *root_of(const char *resolved)
{
    char real[FS_PATH_MAX];
    ensure_roots();
    for (int i = 0; i < g_nroots; i++) {
        if (!root_mounted(g_roots[i])) continue;
        char *r = realpath(g_roots[i], NULL);
        if (!r) continue;
        snprintf(real, sizeof(real), "%s", r);
        free(r);
        if (inside(resolved, real)) return g_roots[i];
    }
    return NULL;
}

int fs_resolve(const char *path, char *out, size_t n)
{
    char real[PATH_MAX];
    if (!path || !*path || strlen(path) >= FS_PATH_MAX) return 0;
    if (smb_is_path(path)) {
        smb_stat_t st;
        return smb_resolve_path(path, out, n) && smb_stat(out, &st);
    }
    if (!realpath(path, real) || !root_of(real)) return 0;
    snprintf(out, n, "%s", real);
    return 1;
}

int fs_name_ok(const char *name)
{
    if (!name || !*name || strlen(name) > 255 || !strcmp(name, ".") || !strcmp(name, "..")) return 0;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        if (*p < 0x20 || strchr("/\\:*?\"<>|", *p)) return 0;
    return 1;
}

void fs_clean_name(const char *name, char *out, size_t n)
{
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)name; *p && o + 1 < n; p++)
        out[o++] = (*p < 0x20 || strchr("/\\:*?\"<>|", *p)) ? '_' : (char)*p;
    while (o > 0 && (out[o - 1] == ' ' || out[o - 1] == '.')) o--;  /* exFAT drops them */
    out[o] = 0;
    if (!out[0] || !strcmp(out, ".") || !strcmp(out, "..")) snprintf(out, n, "download");
}

int fs_resolve_new(const char *path, char *out, size_t n)
{
    char dir[FS_PATH_MAX], real[PATH_MAX];
    if (!path || strlen(path) >= FS_PATH_MAX) return 0;
    const char *slash = strrchr(path, '/');
    if (!slash || !fs_name_ok(slash + 1)) return 0;
    snprintf(dir, sizeof(dir), "%.*s", (int)(slash - path), path);
    if (!dir[0]) return 0;
    if (smb_is_path(path)) {
        smb_stat_t st;
        if (!smb_resolve_path(dir, real, sizeof(real)) || !smb_stat(real, &st) || !st.dir) return 0;
        int k = snprintf(out, n, "%s/%s", real, slash + 1);
        return k > 0 && (size_t)k < n;
    }
    if (!realpath(dir, real) || !root_of(real)) return 0;
    int k = snprintf(out, n, "%s/%s", strcmp(real, "/") ? real : "", slash + 1);
    return k > 0 && (size_t)k < n;
}

int fs_is_root(const char *resolved)
{
    if (smb_is_path(resolved)) {
        smb_share_t *shares = calloc(SETTINGS_SMB_MAX, sizeof(*shares));
        if (!shares) return 0;
        int cnt = settings_smb_list(shares, SETTINGS_SMB_MAX), match = 0;
        for (int i = 0; i < cnt && !match; i++)
            if (!strcasecmp(shares[i].url, resolved)) match = 1;
        free(shares);
        return match;
    }
    char real[PATH_MAX];
    ensure_roots();
    for (int i = 0; i < g_nroots; i++)
        if (realpath(g_roots[i], real) && !strcmp(real, resolved)) return 1;
    return 0;
}

int fs_is_dir(const char *resolved)
{
    if (smb_is_path(resolved)) {
        smb_stat_t st;
        return smb_stat(resolved, &st) && st.dir;
    }
    struct stat st;
    return stat(resolved, &st) == 0 && S_ISDIR(st.st_mode);
}

long long fs_free_bytes(const char *path)
{
    if (smb_is_path(path)) {
        long long free_b = -1, total_b = -1;
        return smb_statvfs(path, &free_b, &total_b) ? free_b : -1;
    }
    struct statvfs sv;
    if (statvfs(path, &sv) != 0) return -1;
    return (long long)sv.f_bavail * (long long)sv.f_frsize;
}

void fs_roots_json(jb_t *b)
{
    ensure_roots();
    jb_printf(b, "{\"roots\":[");
    int first = 1;
    for (int i = 0; i < g_nroots; i++) {
        struct statvfs sv;
        if (!root_mounted(g_roots[i]) || statvfs(g_roots[i], &sv) != 0) continue;
        jb_printf(b, "%s{\"path\":", first ? "" : ",");
        jb_str(b, g_roots[i]);
        jb_printf(b, ",\"free\":%lld,\"total\":%lld}", (long long)sv.f_bavail * (long long)sv.f_frsize,
                  (long long)sv.f_blocks * (long long)sv.f_frsize);
        first = 0;
    }
    smb_share_t *shares = calloc(SETTINGS_SMB_MAX, sizeof(*shares));
    int nsmb = shares ? settings_smb_list(shares, SETTINGS_SMB_MAX) : 0;
    for (int i = 0; i < nsmb; i++) {
        long long free_b = -1, total_b = -1;
        smb_statvfs(shares[i].url, &free_b, &total_b);
        jb_printf(b, "%s{\"path\":", first ? "" : ",");
        jb_str(b, shares[i].url);
        jb_printf(b, ",\"free\":%lld,\"total\":%lld}", free_b, total_b);
        first = 0;
    }
    free(shares);
    jb_printf(b, "]}");
}

typedef struct {
    char name[256];
    int dir;
    long long size, mtime;
} entry_t;

static int entry_cmp(const void *a, const void *b)
{
    const entry_t *x = a, *y = b;
    if (x->dir != y->dir) return y->dir - x->dir;
    return strcasecmp(x->name, y->name);
}

int fs_list_json(const char *path, jb_t *b, char *err, size_t errn)
{
    char dir[FS_PATH_MAX];
    if (!fs_resolve(path, dir, sizeof(dir))) {
        snprintf(err, errn, "folder outside the allowed drives");
        return 0;
    }
    int cap = 256, n = 0;
    entry_t *list = malloc(sizeof(*list) * (size_t)cap);
    if (!list) {
        snprintf(err, errn, "out of memory");
        return 0;
    }
    if (smb_is_path(dir)) {
        smb_entry_t *se = malloc(sizeof(*se) * 1024);
        int cnt = se ? smb_list(dir, se, 1024, err, errn) : -1;
        if (!se || cnt < 0) {
            if (!se) snprintf(err, errn, "out of memory");
            free(se);
            free(list);
            return 0;
        }
        if (cnt > cap) {
            entry_t *nl = realloc(list, sizeof(*list) * (size_t)cnt);
            if (nl) { list = nl; cap = cnt; }
        }
        for (int i = 0; i < cnt && i < cap; i++) {
            snprintf(list[n].name, sizeof(list[n].name), "%s", se[i].name);
            list[n].dir = se[i].dir;
            list[n].size = se[i].dir ? 0 : se[i].size;
            list[n].mtime = se[i].mtime;
            n++;
        }
        free(se);
    } else {
        DIR *d = opendir(dir);
        if (!d) {
            snprintf(err, errn, "cannot open the folder (%s)", strerror(errno));
            free(list);
            return 0;
        }
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char full[FS_PATH_MAX * 2];
            struct stat st;
            snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
            if (stat(full, &st) != 0) continue;
            if (n == cap) {
                entry_t *nl = realloc(list, sizeof(*list) * (size_t)cap * 2);
                if (!nl) break;
                list = nl;
                cap *= 2;
            }
            snprintf(list[n].name, sizeof(list[n].name), "%s", e->d_name);
            list[n].dir = S_ISDIR(st.st_mode);
            list[n].size = list[n].dir ? 0 : (long long)st.st_size;
            list[n].mtime = (long long)st.st_mtime;
            n++;
        }
        closedir(d);
    }
    qsort(list, (size_t)n, sizeof(*list), entry_cmp);
    jb_printf(b, "{\"path\":");
    jb_str(b, dir);
    jb_printf(b, ",\"root\":%s,\"entries\":[", fs_is_root(dir) ? "true" : "false");
    for (int i = 0; i < n; i++) {
        jb_printf(b, "%s{\"name\":", i ? "," : "");
        jb_str(b, list[i].name);
        jb_printf(b, ",\"dir\":%s,\"size\":%lld,\"mtime\":%lld}", list[i].dir ? "true" : "false", list[i].size,
                  list[i].mtime);
    }
    jb_printf(b, "]}");
    free(list);
    return 1;
}

int fs_mkdir(const char *path, char *err, size_t errn)
{
    char target[FS_PATH_MAX];
    if (!fs_resolve_new(path, target, sizeof(target))) {
        snprintf(err, errn, "invalid name or folder outside the allowed drives");
        return 0;
    }
    if (smb_is_path(target)) {
        if (!smb_mkdir(target, err, errn)) return 0;
        log_line("fs: folder %s created", target);
        return 1;
    }
    if (mkdir(target, 0777) != 0) {
        snprintf(err, errn, "%s", errno == EEXIST ? "a file or folder with that name exists" : strerror(errno));
        return 0;
    }
    log_line("fs: folder %s created", target);
    return 1;
}

static int busy(const char *resolved)
{
    return g_busy && g_busy(resolved);
}

int fs_rename(const char *path, const char *name, char *err, size_t errn)
{
    char src[FS_PATH_MAX], dst[FS_PATH_MAX * 2];
    struct stat st;
    if (!fs_resolve(path, src, sizeof(src)) || fs_is_root(src)) {
        snprintf(err, errn, "this item cannot be renamed");
        return 0;
    }
    if (!fs_name_ok(name)) {
        snprintf(err, errn, "invalid name");
        return 0;
    }
    if (busy(src)) {
        snprintf(err, errn, "a download or an installation is using it");
        return 0;
    }
    snprintf(dst, sizeof(dst), "%.*s/%s", (int)(strrchr(src, '/') - src), src, name);
    if (smb_is_path(src)) {
        smb_stat_t sst;
        if (smb_stat(dst, &sst)) {
            snprintf(err, errn, "a file or folder with that name exists");
            return 0;
        }
        if (!smb_rename(src, dst, err, errn)) return 0;
        fs_tell_changed(src, dst);
        log_line("fs: renamed %s to %s", src, name);
        return 1;
    }
    if (lstat(dst, &st) == 0) {
        snprintf(err, errn, "a file or folder with that name exists");
        return 0;
    }
    if (rename(src, dst) != 0) {
        snprintf(err, errn, "%s", strerror(errno));
        return 0;
    }
    fs_tell_changed(src, dst);
    log_line("fs: renamed %s to %s", src, name);
    return 1;
}

/* ---------------------------------------------------------------- jobs */

enum { JOB_COPY, JOB_MOVE, JOB_DELETE, JOB_EXTRACT };
enum { JS_RUNNING, JS_DONE, JS_FAILED, JS_CANCELLED };

typedef struct {
    int op, n;
    char (*paths)[FS_PATH_MAX];
    char to[FS_PATH_MAX];
    long long total;
    int (*fn)(void *);
    void *ctx;
    void (*free_ctx)(void *);
} fs_qitem_t;

static struct {
    pthread_mutex_t lock;
    int present, state, op;
    char paths[JOB_MAX][FS_PATH_MAX];
    int n;
    char to[FS_PATH_MAX];
    long long total, done;     /* bytes for copy and move, items for delete */
    char current[256];
    char error[192], code[24];
    int (*fn)(void *);
    void *ctx;
    void (*free_ctx)(void *);
    volatile int cancel, stop_all;
    char created[JOB_MAX][FS_PATH_MAX * 2];  /* what a copy made, removed if it is cancelled */
    int ncreated;
    fs_qitem_t queue[FS_QUEUE_MAX];
    int qcount;
    pthread_t thread;
    int has_thread;
} g_job = { .lock = PTHREAD_MUTEX_INITIALIZER };

static void free_qitem(fs_qitem_t *q)
{
    free(q->paths);
    if (q->free_ctx && q->ctx) q->free_ctx(q->ctx);
    memset(q, 0, sizeof(*q));
}

static void job_set_current(const char *path)
{
    const char *base = strrchr(path, '/');
    pthread_mutex_lock(&g_job.lock);
    snprintf(g_job.current, sizeof(g_job.current), "%s", base ? base + 1 : path);
    pthread_mutex_unlock(&g_job.lock);
}

static void job_add_done(long long k)
{
    pthread_mutex_lock(&g_job.lock);
    g_job.done += k;
    pthread_mutex_unlock(&g_job.lock);
}

static void job_fail(const char *fmt, const char *a, const char *b)
{
    pthread_mutex_lock(&g_job.lock);
    if (!g_job.error[0]) snprintf(g_job.error, sizeof(g_job.error), fmt, a, b);
    pthread_mutex_unlock(&g_job.lock);
}

/* Bytes (or items, for delete) under path */
static long long measure(const char *path, int items)
{
    if (smb_is_path(path)) {
        smb_stat_t st;
        if (!smb_stat(path, &st)) return 0;
        if (!st.dir) return items ? 1 : st.size;
        long long sum = items ? 1 : 0;
        smb_entry_t *se = malloc(sizeof(*se) * 512);
        char e[64];
        int cnt = se ? smb_list(path, se, 512, e, sizeof(e)) : -1;
        for (int i = 0; i < cnt; i++) {
            char sub[FS_PATH_MAX * 2];
            snprintf(sub, sizeof(sub), "%s/%s", path, se[i].name);
            sum += se[i].dir ? measure(sub, items) : (items ? 1 : se[i].size);
        }
        free(se);
        return sum;
    }
    struct stat st;
    if (lstat(path, &st) != 0) return 0;
    if (!S_ISDIR(st.st_mode)) return items ? 1 : (long long)st.st_size;
    long long sum = items ? 1 : 0;
    DIR *d = opendir(path);
    struct dirent *e;
    if (!d) return sum;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char sub[FS_PATH_MAX * 2];
        snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
        sum += measure(sub, items);
    }
    closedir(d);
    return sum;
}

/* Recursive delete. count adds each removed item to the job's progress. */
static int remove_tree(const char *path, int count)
{
    if (smb_is_path(path)) {
        smb_stat_t sst;
        char err[192];
        if (!smb_stat(path, &sst)) return 1;
        if (sst.dir) {
            smb_entry_t *se = malloc(sizeof(*se) * 512);
            int cnt = se ? smb_list(path, se, 512, err, sizeof(err)) : -1, ok = cnt >= 0;
            if (!ok) job_fail("cannot open %s (%s)", path, se ? err : "out of memory");
            for (int i = 0; ok && i < cnt && (!count || !g_job.cancel); i++) {
                char sub[FS_PATH_MAX * 2];
                snprintf(sub, sizeof(sub), "%s/%s", path, se[i].name);
                ok &= remove_tree(sub, count);
            }
            free(se);
            if (!ok || (count && g_job.cancel)) return 0;
            if (!smb_rmdir(path, err, sizeof(err))) {
                job_fail("cannot remove %s (%s)", path, err);
                return 0;
            }
        } else {
            if (count) job_set_current(path);
            if (!smb_unlink(path, err, sizeof(err))) {
                job_fail("cannot remove %s (%s)", path, err);
                return 0;
            }
        }
        if (count) job_add_done(1);
        return 1;
    }
    struct stat st;
    int ok = 1;
    if (lstat(path, &st) != 0) return errno == ENOENT;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        struct dirent *e;
        if (!d) {
            job_fail("cannot open %s (%s)", path, strerror(errno));
            return 0;
        }
        while ((e = readdir(d)) != NULL && (!count || !g_job.cancel)) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char sub[FS_PATH_MAX * 2];
            snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
            ok &= remove_tree(sub, count);
        }
        closedir(d);
        if (count && g_job.cancel) return 0;
        if (rmdir(path) != 0) {
            job_fail("cannot remove %s (%s)", path, strerror(errno));
            return 0;
        }
    } else {
        if (count) job_set_current(path);
        if (unlink(path) != 0) {
            job_fail("cannot remove %s (%s)", path, strerror(errno));
            return 0;
        }
    }
    if (count) job_add_done(1);
    return ok;
}

static int copy_file(const char *src, const char *dst, char *buf)
{
    int in_fd = -1, out_fd = -1, ok = 0;
    smb_file_t *in_sf = NULL, *out_sf = NULL;
    char e[192] = "";
    if (smb_is_path(src)) {
        in_sf = smb_open_read(src, e, sizeof(e));
        if (!in_sf) {
            job_fail("cannot read %s (%s)", src, e);
            return 0;
        }
    } else {
        struct stat st;
        in_fd = open(src, O_RDONLY);
        if (in_fd < 0 || fstat(in_fd, &st) != 0) {
            job_fail("cannot read %s (%s)", src, strerror(errno));
            if (in_fd >= 0) close(in_fd);
            return 0;
        }
    }
    if (smb_is_path(dst)) {
        out_sf = smb_open_write(dst, 1, 1, e, sizeof(e));
        if (!out_sf) {
            job_fail("cannot write %s (%s)", dst, e);
            if (in_sf) smb_close(in_sf);
            else close(in_fd);
            return 0;
        }
    } else {
        out_fd = open(dst, O_WRONLY | O_CREAT | O_EXCL, 0666);
        if (out_fd < 0) {
            job_fail("cannot write %s (%s)", dst, strerror(errno));
            if (in_sf) smb_close(in_sf);
            else close(in_fd);
            return 0;
        }
    }
    job_set_current(src);
    for (;;) {
        if (g_job.cancel) break;
        long long r = in_sf ? smb_read(in_sf, buf, COPY_BUF) : (long long)read(in_fd, buf, COPY_BUF);
        if (r < 0) {
            job_fail("cannot read %s (%s)", src, in_sf ? "SMB read error" : strerror(errno));
            break;
        }
        if (r == 0) {
            ok = 1;
            break;
        }
        long long w = 0;
        while (w < r) {
            long long k = out_sf ? smb_write(out_sf, buf + w, (size_t)(r - w))
                                 : (long long)write(out_fd, buf + w, (size_t)(r - w));
            if (k <= 0) break;
            w += k;
        }
        if (w < r) {
            job_fail("cannot write %s (%s)", dst,
                     out_sf ? "SMB write error" : errno == ENOSPC ? "drive full" : strerror(errno));
            break;
        }
        job_add_done(r);
    }
    if (in_sf) smb_close(in_sf);
    else close(in_fd);
    if (out_sf) smb_close(out_sf);
    else if (close(out_fd) != 0) ok = 0;
    return ok;
}

static int copy_tree(const char *src, const char *dst, char *buf)
{
    if (smb_is_path(src)) {
        smb_stat_t st;
        char err[192];
        if (!smb_stat(src, &st)) {
            job_fail("%s is gone%s", src, "");
            return 0;
        }
        if (!st.dir) return copy_file(src, dst, buf);
        int mk_ok = smb_is_path(dst) ? smb_mkdir(dst, err, sizeof(err)) : (mkdir(dst, 0777) == 0);
        if (!mk_ok) {
            job_fail("cannot create %s (%s)", dst, smb_is_path(dst) ? err : strerror(errno));
            return 0;
        }
        smb_entry_t *se = malloc(sizeof(*se) * 512);
        int cnt = se ? smb_list(src, se, 512, err, sizeof(err)) : -1, ok = cnt >= 0;
        if (!ok) job_fail("cannot open %s (%s)", src, se ? err : "out of memory");
        for (int i = 0; ok && i < cnt && !g_job.cancel; i++) {
            char s[FS_PATH_MAX * 2], t[FS_PATH_MAX * 2];
            snprintf(s, sizeof(s), "%s/%s", src, se[i].name);
            snprintf(t, sizeof(t), "%s/%s", dst, se[i].name);
            ok = copy_tree(s, t, buf);
        }
        free(se);
        return ok && !g_job.cancel;
    }
    struct stat st;
    if (lstat(src, &st) != 0) {
        job_fail("%s is gone (%s)", src, strerror(errno));
        return 0;
    }
    if (!S_ISDIR(st.st_mode)) return copy_file(src, dst, buf);
    int mk_ok = smb_is_path(dst) ? smb_mkdir(dst, (char [192]){0}, 192) : (mkdir(dst, 0777) == 0);
    if (!mk_ok) {
        job_fail("cannot create %s (%s)", dst, smb_is_path(dst) ? "SMB mkdir error" : strerror(errno));
        return 0;
    }
    DIR *d = opendir(src);
    struct dirent *e;
    int ok = d != NULL;
    while (d && ok && !g_job.cancel && (e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char s[FS_PATH_MAX * 2], t[FS_PATH_MAX * 2];
        snprintf(s, sizeof(s), "%s/%s", src, e->d_name);
        snprintf(t, sizeof(t), "%s/%s", dst, e->d_name);
        ok = copy_tree(s, t, buf);
    }
    if (d) closedir(d);
    return ok && !g_job.cancel;
}

static int path_exists(const char *p)
{
    if (smb_is_path(p)) {
        smb_stat_t st;
        return smb_stat(p, &st);
    }
    struct stat st;
    return lstat(p, &st) == 0;
}

/* A free name for base in dir: "name", then "name (1).ext", "name (2).ext"... */
static void free_target(const char *dir, const char *base, char *out, size_t n)
{
    snprintf(out, n, "%s/%s", dir, base);
    if (!path_exists(out)) return;
    const char *dot = strrchr(base, '.');
    size_t stem = dot && dot != base ? (size_t)(dot - base) : strlen(base);
    for (int i = 1; i < 10000; i++) {
        snprintf(out, n, "%s/%.*s (%d)%s", dir, (int)stem, base, i, base + stem);
        if (!path_exists(out)) return;
    }
}

static void *job_main(void *arg)
{
    (void)arg;
    static const char *names[] = { "copy", "move", "delete", "extraction" }, *states[] = { "", "done", "failed", "cancelled" };
    for (;;) {
        char *buf = g_job.op == JOB_DELETE || g_job.op == JOB_EXTRACT ? NULL : malloc(COPY_BUF);
        int ok = 1;
        if (g_job.op == JOB_EXTRACT) ok = g_job.fn(g_job.ctx);
        if (g_job.op != JOB_DELETE && g_job.op != JOB_EXTRACT && !buf) {
            job_fail("out of memory%s%s", "", "");
            ok = 0;
        }
        for (int i = 0; ok && g_job.op != JOB_EXTRACT && i < g_job.n && !g_job.cancel; i++) {
            const char *src = g_job.paths[i];
            if (g_job.op == JOB_DELETE) {
                ok = remove_tree(src, 1);
                if (ok) fs_tell_changed(src, NULL);
                continue;
            }
            const char *base = strrchr(src, '/') + 1;
            char dst[FS_PATH_MAX * 2];
            free_target(g_job.to, base, dst, sizeof(dst));
            struct stat s1, s2;
            if (g_job.op == JOB_MOVE && smb_is_path(src) && smb_is_path(g_job.to)) {
                char err_mv[64];
                job_set_current(src);
                if (smb_rename(src, dst, err_mv, sizeof(err_mv))) {
                    job_add_done(measure(dst, 0));
                    fs_tell_changed(src, dst);
                    continue;
                }
            } else if (g_job.op == JOB_MOVE && !smb_is_path(src) && !smb_is_path(g_job.to) &&
                       stat(src, &s1) == 0 && stat(g_job.to, &s2) == 0 && s1.st_dev == s2.st_dev) {
                job_set_current(src);
                if (rename(src, dst) == 0) {
                    job_add_done(measure(dst, 0));
                    fs_tell_changed(src, dst);
                    continue;
                }
            }
            snprintf(g_job.created[g_job.ncreated++], sizeof(g_job.created[0]), "%s", dst);
            ok = copy_tree(src, dst, buf);
            if (ok && g_job.op == JOB_MOVE) {
                ok = remove_tree(src, 0);
                fs_tell_changed(src, dst);
                g_job.ncreated--;  /* the copy is now the only one: keep it */
            }
        }
        if (g_job.cancel && g_job.op != JOB_DELETE && g_job.op != JOB_EXTRACT)
            for (int i = 0; i < g_job.ncreated; i++) remove_tree(g_job.created[i], 0);
        free(buf);
        if (g_job.free_ctx && g_job.ctx) g_job.free_ctx(g_job.ctx);
        g_job.ctx = NULL;
        g_job.free_ctx = NULL;

        pthread_mutex_lock(&g_job.lock);
        int final_state = g_job.cancel ? JS_CANCELLED : ok && !g_job.error[0] ? JS_DONE : JS_FAILED;
        log_line("fs: %s of %d item(s) %s%s%s", names[g_job.op], g_job.n, states[final_state], g_job.error[0] ? ": " : "",
                 g_job.error);
        if (!g_job.stop_all && !g_job.cancel && g_job.qcount > 0) {
            fs_qitem_t next = g_job.queue[0];
            if (g_job.qcount > 1) memmove(&g_job.queue[0], &g_job.queue[1], sizeof(g_job.queue[0]) * (size_t)(g_job.qcount - 1));
            g_job.qcount--;
            g_job.op = next.op;
            g_job.n = next.n;
            for (int i = 0; i < next.n; i++) memcpy(g_job.paths[i], next.paths[i], FS_PATH_MAX);
            free(next.paths);
            snprintf(g_job.to, sizeof(g_job.to), "%s", next.to);
            g_job.fn = next.fn;
            g_job.ctx = next.ctx;
            g_job.free_ctx = next.free_ctx;
            g_job.done = 0;
            g_job.total = next.total;
            g_job.current[0] = g_job.error[0] = g_job.code[0] = 0;
            g_job.cancel = 0;
            g_job.ncreated = 0;
            g_job.state = JS_RUNNING;
            pthread_mutex_unlock(&g_job.lock);
            if (g_job.op != JOB_EXTRACT) {
                long long tot = 0;
                for (int i = 0; i < g_job.n; i++) tot += measure(g_job.paths[i], g_job.op == JOB_DELETE);
                pthread_mutex_lock(&g_job.lock);
                g_job.total = tot;
                pthread_mutex_unlock(&g_job.lock);
            }
            continue;
        }
        g_job.state = final_state;
        g_job.current[0] = 0;
        pthread_mutex_unlock(&g_job.lock);
        break;
    }
    return NULL;
}

static int job_start(int op, const char *const *paths, int n, const char *to, char *err, size_t errn)
{
    char resolved[FS_PATH_MAX], dir[FS_PATH_MAX] = "";
    if (n <= 0 || n > JOB_MAX) {
        snprintf(err, errn, "nothing selected, or too many items");
        return 0;
    }
    if (op != JOB_DELETE) {
        if (!fs_resolve(to, dir, sizeof(dir)) || !fs_is_dir(dir)) {
            snprintf(err, errn, "the target folder is outside the allowed drives");
            return 0;
        }
    }
    char (*checked)[FS_PATH_MAX] = calloc((size_t)n, FS_PATH_MAX);
    if (!checked) {
        snprintf(err, errn, "out of memory");
        return 0;
    }
    for (int i = 0; i < n; i++) {
        if (!fs_resolve(paths[i], resolved, sizeof(resolved))) {
            free(checked);
            snprintf(err, errn, "an item is outside the allowed drives");
            return 0;
        }
        if (op != JOB_COPY && fs_is_root(resolved)) {
            free(checked);
            snprintf(err, errn, "a drive itself cannot be moved or deleted");
            return 0;
        }
        if (op != JOB_COPY && busy(resolved)) {
            free(checked);
            snprintf(err, errn, "a download or an installation is using %s", resolved);
            return 0;
        }
        if (op != JOB_DELETE && inside(dir, resolved)) {
            free(checked);
            snprintf(err, errn, "a folder cannot go inside itself");
            return 0;
        }
        snprintf(checked[i], FS_PATH_MAX, "%s", resolved);
    }
    pthread_mutex_lock(&g_job.lock);
    if (g_job.present && g_job.state == JS_RUNNING) {
        if (g_job.qcount >= FS_QUEUE_MAX) {
            pthread_mutex_unlock(&g_job.lock);
            free(checked);
            snprintf(err, errn, "too many file operations queued");
            return 0;
        }
        fs_qitem_t *q = &g_job.queue[g_job.qcount++];
        memset(q, 0, sizeof(*q));
        q->op = op;
        q->n = n;
        q->paths = checked;
        snprintf(q->to, sizeof(q->to), "%s", dir);
        pthread_mutex_unlock(&g_job.lock);
        log_line("fs: queued %s of %d item(s)", op == JOB_COPY ? "copy" : op == JOB_MOVE ? "move" : "delete", n);
        return 1;
    }
    pthread_t old_th = g_job.thread;
    int join_old = g_job.has_thread;
    g_job.has_thread = 0;
    pthread_mutex_unlock(&g_job.lock);
    if (join_old) pthread_join(old_th, NULL);

    long long total = 0;
    for (int i = 0; i < n; i++) total += measure(checked[i], op == JOB_DELETE);
    pthread_mutex_lock(&g_job.lock);
    g_job.present = 1;
    g_job.state = JS_RUNNING;
    g_job.op = op;
    g_job.n = n;
    for (int i = 0; i < n; i++) memcpy(g_job.paths[i], checked[i], FS_PATH_MAX);
    snprintf(g_job.to, sizeof(g_job.to), "%s", dir);
    g_job.fn = NULL;
    g_job.ctx = NULL;
    g_job.free_ctx = NULL;
    g_job.done = 0;
    g_job.total = total;
    g_job.current[0] = g_job.error[0] = g_job.code[0] = 0;
    g_job.cancel = g_job.stop_all = 0;
    g_job.ncreated = 0;
    free(checked);
    if (!thread_start(&g_job.thread, job_main, NULL, "file job")) {
        g_job.state = JS_FAILED;
        pthread_mutex_unlock(&g_job.lock);
        snprintf(err, errn, "could not start the job");
        return 0;
    }
    g_job.has_thread = 1;
    pthread_mutex_unlock(&g_job.lock);
    log_line("fs: %s of %d item(s)%s%s started", op == JOB_COPY ? "copy" : op == JOB_MOVE ? "move" : "delete", n,
             op == JOB_DELETE ? "" : " to ", op == JOB_DELETE ? "" : dir);
    return 1;
}

int fs_job_enqueue(const char *path, const char *to, int (*fn)(void *ctx), void *ctx, void (*free_ctx)(void *),
                   char *err, size_t errn)
{
    pthread_mutex_lock(&g_job.lock);
    if (g_job.present && g_job.state == JS_RUNNING) {
        if (g_job.qcount >= FS_QUEUE_MAX) {
            pthread_mutex_unlock(&g_job.lock);
            snprintf(err, errn, "too many file operations queued");
            return 0;
        }
        char (*paths)[FS_PATH_MAX] = calloc(1, FS_PATH_MAX);
        if (!paths) {
            pthread_mutex_unlock(&g_job.lock);
            snprintf(err, errn, "out of memory");
            return 0;
        }
        snprintf(paths[0], FS_PATH_MAX, "%s", path);
        fs_qitem_t *q = &g_job.queue[g_job.qcount++];
        memset(q, 0, sizeof(*q));
        q->op = JOB_EXTRACT;
        q->n = 1;
        q->paths = paths;
        snprintf(q->to, sizeof(q->to), "%s", to);
        q->fn = fn;
        q->ctx = ctx;
        q->free_ctx = free_ctx;
        pthread_mutex_unlock(&g_job.lock);
        log_line("fs: queued extraction of %s", path);
        return 1;
    }
    pthread_t old_th = g_job.thread;
    int join_old = g_job.has_thread;
    g_job.has_thread = 0;
    pthread_mutex_unlock(&g_job.lock);
    if (join_old) pthread_join(old_th, NULL);

    pthread_mutex_lock(&g_job.lock);
    g_job.present = 1;
    g_job.state = JS_RUNNING;
    g_job.op = JOB_EXTRACT;
    g_job.n = 1;
    snprintf(g_job.paths[0], FS_PATH_MAX, "%s", path);
    snprintf(g_job.to, sizeof(g_job.to), "%s", to);
    g_job.fn = fn;
    g_job.ctx = ctx;
    g_job.free_ctx = free_ctx;
    g_job.done = g_job.total = 0;
    g_job.current[0] = g_job.error[0] = g_job.code[0] = 0;
    g_job.cancel = g_job.stop_all = g_job.ncreated = 0;
    if (!thread_start(&g_job.thread, job_main, NULL, "file job")) {
        g_job.state = JS_FAILED;
        g_job.ctx = NULL;
        g_job.free_ctx = NULL;
        pthread_mutex_unlock(&g_job.lock);
        snprintf(err, errn, "could not start the job");
        return 0;
    }
    g_job.has_thread = 1;
    pthread_mutex_unlock(&g_job.lock);
    return 1;
}

void fs_job_total(long long total)
{
    pthread_mutex_lock(&g_job.lock);
    g_job.total = total;
    pthread_mutex_unlock(&g_job.lock);
}

void fs_job_add(long long n)
{
    job_add_done(n);
}

void fs_job_current(const char *path)
{
    job_set_current(path);
}

int fs_job_cancelled(void)
{
    return g_job.cancel;
}

void fs_job_error(const char *code, const char *msg)
{
    pthread_mutex_lock(&g_job.lock);
    if (!g_job.error[0]) {
        snprintf(g_job.error, sizeof(g_job.error), "%s", msg);
        snprintf(g_job.code, sizeof(g_job.code), "%s", code);
    }
    pthread_mutex_unlock(&g_job.lock);
}

void fs_job_failure(char *code, size_t coden, char *msg, size_t msgn)
{
    pthread_mutex_lock(&g_job.lock);
    snprintf(code, coden, "%s", g_job.code);
    snprintf(msg, msgn, "%s", g_job.error);
    pthread_mutex_unlock(&g_job.lock);
}

int fs_job_running(void)
{
    pthread_mutex_lock(&g_job.lock);
    int running = g_job.present && g_job.state == JS_RUNNING;
    pthread_mutex_unlock(&g_job.lock);
    return running;
}

int fs_path_busy(const char *path)
{
    return busy(path);
}

int fs_is_fat32(const char *path)
{
    if (smb_is_path(path)) return 0;
#ifdef __PROSPERO__
    struct statfs sf;
    return statfs(path, &sf) == 0 && strstr(sf.f_fstypename, "msdos") != NULL;
#else
    (void)path;
    return 0;
#endif
}

void fs_free_name(const char *dir, const char *base, char *out, size_t n)
{
    free_target(dir, base, out, n);
}

void fs_remove_tree(const char *path)
{
    remove_tree(path, 0);
}

int fs_paste(int move, const char *const *paths, int n, const char *to, char *err, size_t errn)
{
    return job_start(move ? JOB_MOVE : JOB_COPY, paths, n, to, err, errn);
}

int fs_delete(const char *const *paths, int n, char *err, size_t errn)
{
    return job_start(JOB_DELETE, paths, n, NULL, err, errn);
}

void fs_job_cancel(void)
{
    pthread_mutex_lock(&g_job.lock);
    g_job.cancel = 1;
    for (int i = 0; i < g_job.qcount; i++) free_qitem(&g_job.queue[i]);
    g_job.qcount = 0;
    pthread_mutex_unlock(&g_job.lock);
}

void fs_job_json(jb_t *b)
{
    static const char *ops[] = { "copy", "move", "delete", "extract" }, *states[] = { "running", "done", "failed", "cancelled" };
    pthread_mutex_lock(&g_job.lock);
    if (!g_job.present) {
        jb_printf(b, "\"job\":null");
    } else {
        jb_printf(b, "\"job\":{\"op\":\"%s\",\"state\":\"%s\",\"count\":%d,\"queued\":%d,\"total\":%lld,\"done\":%lld,\"current\":",
                  ops[g_job.op], states[g_job.state], g_job.n, g_job.qcount, g_job.total, g_job.done);
        jb_str(b, g_job.current);
        jb_printf(b, ",\"to\":");
        jb_str(b, g_job.to);
        jb_printf(b, ",\"path\":");
        jb_str(b, g_job.n ? g_job.paths[0] : "");
        jb_printf(b, ",\"code\":\"%s\",\"error\":", g_job.code);
        jb_str(b, g_job.error);
        jb_printf(b, "}");
    }
    pthread_mutex_unlock(&g_job.lock);
}

void fs_stop(void)
{
    pthread_mutex_lock(&g_job.lock);
    g_job.cancel = 1;
    g_job.stop_all = 1;
    for (int i = 0; i < g_job.qcount; i++) free_qitem(&g_job.queue[i]);
    g_job.qcount = 0;
    pthread_t th = g_job.thread;
    int join_th = g_job.has_thread;
    g_job.has_thread = 0;
    pthread_mutex_unlock(&g_job.lock);
    if (join_th) pthread_join(th, NULL);
}
