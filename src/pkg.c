#include "pkg.h"
#include "fs.h"
#include "log.h"
#include "smb.h"
#include "ui_text.h"
#include "util.h"
#include "version.h"

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __PROSPERO__
#include <dlfcn.h>
#include <ps5/kernel.h>
#endif

#define MAX_JOBS       60
#define MAX_FOUND      500
#define SCAN_DEPTH     6
#define SCAN_ENTRIES   60000
#define JOBS_MAX_BYTES (512 * 1024)
#define PARAM_MAX      (256 * 1024)
#define POLL_MS        3000
#define SILENT_POLLS   20        /* this many without an answer, and how it went is not known */
#define PLAYABLE_MS    30000     /* "playable" with everything copied for this long is the end */
#define ROOM_MARGIN    (512LL * 1024 * 1024)  /* left free on the console after an installation */

#define ERR_SPACE      0x80b21104u
#define ERR_SPACE_2    0x80a30002u
#define ERR_REFUSED    0x80b2116fu

enum { P_WAITING, P_INSTALLING, P_DONE, P_FAILED, P_UNKNOWN, P_COUNT };
static const char *const k_state[P_COUNT] = { "waiting", "installing", "done", "failed", "unknown" };

typedef struct {
    int id, state;
    char path[FS_PATH_MAX];
    pkg_info_t info;
    long long time, got, total;
    unsigned code;
    char error[192];
    int silent;                  /* polls in a row without an answer */
    long long playable;          /* since when, 0 for not yet */
    int delete_after;            /* delete the PKG file only after P_DONE */
} job_t;

typedef struct {
    char path[FS_PATH_MAX];
    pkg_info_t info;
} found_t;

typedef struct {
    char status[17];
    long long got, total;
    unsigned error;
} progress_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static job_t g_jobs[MAX_JOBS];   /* oldest first */
static int g_n;
static found_t g_found[MAX_FOUND];
static int g_nfound;
static volatile int g_scanning, g_scanned, g_running;
static char g_file[FS_PATH_MAX + 32], g_dir[FS_PATH_MAX], g_scan_dir[FS_PATH_MAX];
static pthread_t g_thread, g_scan_thread;
static int g_has_scan;

/* ---------- what a package says about itself ---------- */

static uint32_t be32(const unsigned char *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint32_t le32(const unsigned char *p)
{
    return ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];
}

typedef struct {
    FILE *f;
    smb_file_t *sf;
} pkg_src_t;

static int read_at(pkg_src_t *s, long long off, void *buf, size_t n)
{
    if (off < 0) return 0;
    if (s->sf) return smb_pread(s->sf, buf, n, off) == (long long)n;
    return fseeko(s->f, (off_t)off, SEEK_SET) == 0 && fread(buf, 1, n, s->f) == n;
}

/* Where the CNT header is: at the start (PS4), or where the PS5's wrapper says. -1 when it is not
 * found, -2 when the file is no package. */
static long long cnt_at(pkg_src_t *s)
{
    unsigned char h[0x100], m[4];
    if (!read_at(s, 0, h, sizeof(h))) return -2;
    if (!memcmp(h, "\x7f" "CNT", 4)) return 0;
    size_t where = !memcmp(h, "\x7f" "FIH", 4) ? 0x58 : !memcmp(h, "\x7f" "LIH", 4) ? 0x30 : 0;
    if (!where) return -2;
    long long at = (long long)(((uint64_t)le32(h + where + 4) << 32) | le32(h + where));
    return at > 0 && read_at(s, at, m, 4) && !memcmp(m, "\x7f" "CNT", 4) ? at : -1;
}

/* A fixed field, without what pads it */
static void field(const unsigned char *p, size_t len, char *out, size_t n)
{
    size_t o = 0;
    for (size_t i = 0; i < len && p[i] && o + 1 < n; i++) out[o++] = p[i] < 0x20 ? ' ' : (char)p[i];
    while (o > 0 && out[o - 1] == ' ') o--;
    out[o] = 0;
}

/* param.sfo, the PS4's: a table of keys and one of values */
static void read_sfo(const unsigned char *s, size_t n, pkg_info_t *info, char *category, size_t catn)
{
    if (n < 20 || memcmp(s, "\0PSF", 4)) return;
    uint32_t keys = le32(s + 8), data = le32(s + 12), count = le32(s + 16);
    if (keys >= n || data >= n || count > 1024) return;
    for (uint32_t i = 0; i < count && 20 + (size_t)(i + 1) * 16 <= n; i++) {
        const unsigned char *e = s + 20 + (size_t)i * 16;
        size_t k = (size_t)keys + e[0] + ((size_t)e[1] << 8), v = (size_t)data + le32(e + 12), len = le32(e + 4);
        if (k >= n || v >= n || len > n - v || !memchr(s + k, 0, n - k)) continue;
        const char *key = (const char *)s + k;
        if (!strcmp(key, "TITLE")) field(s + v, len, info->name, sizeof(info->name));
        else if (!strcmp(key, "TITLE_ID")) field(s + v, len, info->title_id, sizeof(info->title_id));
        else if (!strcmp(key, "CATEGORY")) field(s + v, len, category, catn);
        else if (!strcmp(key, "APP_VER")) field(s + v, len, info->version, sizeof(info->version));
        else if (!strcmp(key, "VERSION") && !info->version[0]) field(s + v, len, info->version, sizeof(info->version));
    }
}

/* param.json, the PS5's. Prefer English/Portuguese over the first alphabetical language (often ar-AE). */
static void read_param_json(const char *s, pkg_info_t *info)
{
    const char *p = strchr(s, '{');
    if (!p) return;
    const char *loc = json_get(p, "localizedParameters");
    if (loc) {
        static const char *const langs[] = { "en-US", "en-GB", "pt-BR", "en", NULL };
        char def_lang[16] = "";
        for (int i = 0; langs[i] && !info->name[0]; i++) {
            const char *sub = json_get(loc, langs[i]);
            if (sub) json_str(sub, "titleName", info->name, sizeof(info->name));
        }
        if (!info->name[0] && json_str(loc, "defaultLanguage", def_lang, sizeof(def_lang))) {
            const char *sub = json_get(loc, def_lang);
            if (sub) json_str(sub, "titleName", info->name, sizeof(info->name));
        }
    }
    if (!info->name[0]) {
        const char *name = strstr(s, "\"titleName\"");
        if (name && (name = strchr(name + 11, '"')) != NULL) json_str_at(name, info->name, sizeof(info->name));
    }
    json_str(p, "titleId", info->title_id, sizeof(info->title_id));
    json_str(p, "contentVersion", info->version, sizeof(info->version));
}

static int valid_title_id(const char *id)
{
    size_t n = id ? strlen(id) : 0;
    if (n < 4 || n > 15) return 0;
    for (size_t i = 0; i < n; i++) {
        char c = id[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return 0;
    }
    return 1;
}

int pkg_icon_file(const char *title_id, char *out, size_t n)
{
    struct stat st;
    if (!g_dir[0] || !valid_title_id(title_id)) return 0;
    int k = snprintf(out, n, "%s/icons/%s.png", g_dir, title_id);
    if (k < 0 || (size_t)k >= n) return 0;
    return stat(out, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 8;
}

static void cache_icon(pkg_src_t *s, long long off, uint32_t size, const char *title_id)
{
    char dir[FS_PATH_MAX], out[FS_PATH_MAX];
    struct stat st;
    if (!g_dir[0] || !valid_title_id(title_id) || size <= 8 || size > (1024u * 1024u)) return;
    int dk = snprintf(dir, sizeof(dir), "%s/icons", g_dir);
    int fk = snprintf(out, sizeof(out), "%s/icons/%s.png", g_dir, title_id);
    if (dk < 0 || (size_t)dk >= sizeof(dir) || fk < 0 || (size_t)fk >= sizeof(out)) return;
    if (stat(out, &st) == 0) return;
    unsigned char *buf = malloc(size);
    if (!buf) return;
    if (read_at(s, off, buf, size) && buf[0] == 0x89 && buf[1] == 'P' && buf[2] == 'N' && buf[3] == 'G') {
        mkdir(dir, 0777);
        FILE *f = fopen(out, "wb");
        if (f) {
            fwrite(buf, 1, size, f);
            fclose(f);
        }
    }
    free(buf);
}

int pkg_read(const char *path, pkg_info_t *info, char *err, size_t errn)
{
    unsigned char h[0x100];
    char category[8] = "";
    pkg_src_t s = { 0 };
    uint32_t icon_off = 0, icon_size = 0;
    memset(info, 0, sizeof(*info));
    snprintf(info->kind, sizeof(info->kind), "game");
    if (smb_is_path(path)) {
        smb_stat_t sst;
        s.sf = smb_open_read(path, err, errn);
        if (!s.sf || !smb_stat(path, &sst) || sst.dir) {
            if (!err[0]) snprintf(err, errn, "the file cannot be read");
            if (s.sf) smb_close(s.sf);
            return 0;
        }
        info->size = sst.size;
    } else {
        struct stat st;
        s.f = fopen(path, "rb");
        if (!s.f || fstat(fileno(s.f), &st) != 0) {
            snprintf(err, errn, "the file cannot be read");
            if (s.f) fclose(s.f);
            return 0;
        }
        info->size = (long long)st.st_size;
    }
    long long cnt = cnt_at(&s);
    if (cnt == -2) {
        snprintf(err, errn, "this is not a PKG: the file is incomplete, or it is something else with that name");
        if (s.sf) smb_close(s.sf);
        else fclose(s.f);
        return 0;
    }
    /* A wrapper laid out in another way is still a package: the PS5 reads it by itself */
    if (cnt < 0 || !read_at(&s, cnt, h, sizeof(h))) {
        if (s.sf) smb_close(s.sf);
        else fclose(s.f);
        return 1;
    }
    field(h + 0x40, 36, info->content_id, sizeof(info->content_id));
    uint32_t count = be32(h + 0x10), table = be32(h + 0x18);
    int delta = h[7] == 0x1e || (be32(h + 0x78) & 0x40100000u) != 0, base_meta = 0;
    char *names = NULL;
    size_t names_len = 0;
    /* First the names of the entries, when they have any, then the entries */
    for (int pass = 0; count <= 2048 && pass < 2; pass++) {
        for (uint32_t i = 0; i < count; i++) {
            unsigned char e[32];
            if (!read_at(&s, cnt + table + (long long)i * 32, e, sizeof(e))) break;
            uint32_t id = be32(e), at = be32(e + 4), off = be32(e + 16), size = be32(e + 20);
            if (pass == 0) {
                if (id != 0x200 || size == 0 || size > 65536 || names) continue;
                names = calloc(1, (size_t)size + 1);
                if (names && read_at(&s, cnt + off, names, size)) names_len = size;
                continue;
            }
            const char *nm = at < names_len ? names + at : "";
            if (id == 0x407 || id == 0x408 || !strcmp(nm, "target-deltainfo.dat") || !strcmp(nm, "origin-deltainfo.dat")) delta = 1;
            if ((id == 0x1200 || !strcmp(nm, "icon0.png")) && size > 8 && size <= (1024u * 1024u) && !icon_size) {
                icon_off = off;
                icon_size = size;
            }
            int sfo = id == 0x1000 || !strcmp(nm, "param.sfo"), js = id == 0x2000 || !strcmp(nm, "param.json");
            if ((!sfo && !js) || size == 0 || size > PARAM_MAX) continue;
            unsigned char *b = calloc(1, (size_t)size + 1);
            if (b && read_at(&s, cnt + off, b, size)) {
                if (sfo) read_sfo(b, size, info, category, sizeof(category));
                if (js) {
                    read_param_json((const char *)b, info);
                    base_meta |= strstr((const char *)b, "applicationDrmType") || strstr((const char *)b, "applicationCategoryType");
                }
            }
            free(b);
        }
    }
    free(names);
    if (!info->title_id[0] && strlen(info->content_id) >= 16)
        snprintf(info->title_id, sizeof(info->title_id), "%.9s", info->content_id + 7);
    /* A PS4 package says what it is; a PS5 one is told by what is in it */
    if (!strncmp(category, "gp", 2) || (!category[0] && delta)) snprintf(info->kind, sizeof(info->kind), "update");
    else if (!strncmp(category, "ac", 2) || !strncmp(category, "al", 2) || (!category[0] && cnt > 0 && !base_meta && h[7] == 1))
        snprintf(info->kind, sizeof(info->kind), "dlc");
    if (icon_size) cache_icon(&s, cnt + icon_off, icon_size, info->title_id);
    if (s.sf) smb_close(s.sf);
    else fclose(s.f);
    return 1;
}

/* ---------- the PS5's installer ---------- */

#ifdef __PROSPERO__

#define AUTHID_SYSTEM    0x4801000000000013ULL
#define AUTHID_SHELLCORE 0x3800000000000010ULL

/* The layouts the homebrew community found for libSceAppInstUtil */
typedef struct {
    const char *uri, *ex_uri, *scenario, *content_id, *name, *icon;
    uint64_t rest[8];
} inst_meta_t;

typedef struct {
    char content_id[48];
    int type, platform;
} inst_info_t;

typedef struct {
    char bytes[0x2700];
} inst_playgo_t;

typedef struct {
    char status[16], source[8];
    uint32_t remaining;
    uint64_t got, first_chunk, total;
    uint32_t promote;
    struct {
        int32_t code, version;
        char text[512], type[9];
    } error;
    int32_t local_percent;
    _Bool copy_only;
    char rest[256];
} inst_status_t;

static int (*g_init)(void), (*g_term)(void), (*g_install)(inst_meta_t *, inst_info_t *, inst_playgo_t *);
static int (*g_status)(const char *, inst_status_t *);
static int g_ready;

/* Looked up at run time: a function missing on a firmware must not keep the payload from starting */
static void *symbol(const char *name)
{
    uint32_t handle;
    void *p = dlsym(RTLD_DEFAULT, name);
    if (!p && kernel_dynlib_handle(-1, "libSceAppInstUtil.sprx", &handle) == 0) p = (void *)kernel_dynlib_dlsym(-1, handle, name);
    return p;
}

static int installer_ready(void)
{
    if (g_ready) return 0;
    if (!g_init) {
        g_init = (int (*)(void))symbol("sceAppInstUtilInitialize");
        g_term = (int (*)(void))symbol("sceAppInstUtilTerminate");
        g_install = (int (*)(inst_meta_t *, inst_info_t *, inst_playgo_t *))symbol("sceAppInstUtilInstallByPackage");
        g_status = (int (*)(const char *, inst_status_t *))symbol("sceAppInstUtilGetInstallStatus");
        log_line("pkg: installer functions: initialize %s, terminate %s, install %s, status %s", g_init ? "found" : "missing",
                 g_term ? "found" : "missing", g_install ? "found" : "missing", g_status ? "found" : "missing");
    }
    if (!g_init || !g_install || !g_status) return -1;
    int err = g_init();
    log_line("pkg: installer started (0x%08x)", (unsigned)err);
    g_ready = err == 0;
    return err;
}

static void installer_close(void)
{
    if (g_ready && g_term) log_line("pkg: installer stopped (0x%08x)", (unsigned)g_term());
    g_ready = 0;
}

/* One try, with the process's rights as authid while it lasts (0 for the ones it has) */
static int install_once(const job_t *j, uint64_t authid, char *content_id, size_t n)
{
    /* static: the system may read these after the call returned */
    static char uri[FS_PATH_MAX + 8], name[128];
    static inst_meta_t meta;
    static inst_info_t info;
    static inst_playgo_t playgo;
    int err = installer_ready();
    if (err) return err;
    memset(&meta, 0, sizeof(meta));
    memset(&info, 0, sizeof(info));
    memset(&playgo, 0, sizeof(playgo));
    /* The installer sees the payload's /data as /user/data, and smb:// via local HTTP range stream */
    if (smb_is_path(j->path))
        snprintf(uri, sizeof(uri), "http://127.0.0.1:%d/internal/pkg/%d/%llx.pkg", PSDM_PORT, j->id,
                 (unsigned long long)(j->time ^ (j->id * 0x9e3779b9ULL)));
    else
        snprintf(uri, sizeof(uri), "%s%s", strncmp(j->path, "/data/", 6) ? "" : "/user", j->path);
    snprintf(name, sizeof(name), "%s", j->info.name[0] ? j->info.name : strrchr(j->path, '/') + 1);
    meta.uri = uri;
    meta.ex_uri = meta.scenario = meta.content_id = meta.icon = "";
    meta.name = name;
    uint64_t mine = authid ? kernel_get_ucred_authid(-1) : 0;
    if (mine) kernel_set_ucred_authid(-1, authid);
    err = g_install(&meta, &info, &playgo);
    if (mine) kernel_set_ucred_authid(-1, mine);
    log_line("pkg: install asked for with %s rights: 0x%08x", authid == AUTHID_SYSTEM ? "system" : authid ? "ShellCore" : "our own",
             (unsigned)err);
    if (!err) snprintf(content_id, n, "%.47s", info.content_id);
    return err;
}

static int installer_submit(const job_t *j, char *content_id, size_t n)
{
    /* The firmware is in decimal digits: 0x1360.... is 13.60. The older ones only take a local
     * package under ShellCore's rights (ProsperoMgr). */
    unsigned fw = (unsigned)kernel_get_fw_version() >> 24;
    int err = install_once(j, (fw >> 4) * 10 + (fw & 15) >= 11 ? AUTHID_SYSTEM : AUTHID_SHELLCORE, content_id, n);
    if (!err) return 0;
    /* A refusal leaves the library useless in this process until it is started again (ProsperoMgr) */
    installer_close();
    if ((unsigned)err == ERR_SPACE || (unsigned)err == ERR_SPACE_2) return err;
    err = install_once(j, 0, content_id, n);
    if (err) installer_close();
    return err;
}

static int installer_poll(const char *content_id, progress_t *p)
{
    static inst_status_t s;
    memset(p, 0, sizeof(*p));
    int err = installer_ready();
    if (err) return err;
    memset(&s, 0, sizeof(s));
    err = g_status(content_id, &s);
    if (err) return err;
    snprintf(p->status, sizeof(p->status), "%.16s", s.status);
    p->got = (long long)s.got;
    p->total = (long long)s.total;
    p->error = (unsigned)s.error.code;
    return 0;
}

#else

/* On a PC: a stand-in that takes every package and finishes it in a few polls */
static int g_polls;

static int installer_submit(const job_t *j, char *content_id, size_t n)
{
    g_polls = 0;
    snprintf(content_id, n, "%s", j->info.content_id);
    return 0;
}

static int installer_poll(const char *content_id, progress_t *p)
{
    (void)content_id;
    memset(p, 0, sizeof(*p));
    g_polls++;
    p->total = 4;
    p->got = g_polls < 4 ? g_polls : 4;
    snprintf(p->status, sizeof(p->status), "%s", g_polls < 4 ? "installing" : "completed");
    return 0;
}

#endif

/* ---------- the queue ---------- */

static int is_title_installed(const char *title_id)
{
#ifdef __PROSPERO__
    char p[64];
    struct stat st;
    if (!valid_title_id(title_id)) return 0;
    snprintf(p, sizeof(p), "/user/app/%s", title_id);
    if (stat(p, &st) == 0) return 1;
    snprintf(p, sizeof(p), "/user/appmeta/%s", title_id);
    if (stat(p, &st) == 0) return 1;
    snprintf(p, sizeof(p), "/system_data/priv/appmeta/%s", title_id);
    if (stat(p, &st) == 0) return 1;
    snprintf(p, sizeof(p), "/system_data/priv/appmeta/external/%s", title_id);
    if (stat(p, &st) == 0) return 1;
    snprintf(p, sizeof(p), "/mnt/ext0/user/app/%s", title_id);
    if (stat(p, &st) == 0) return 1;
    snprintf(p, sizeof(p), "/mnt/ext1/user/app/%s", title_id);
    if (stat(p, &st) == 0) return 1;
#else
    (void)title_id;
#endif
    return 0;
}

static pthread_mutex_t g_dump_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { char title_id[16]; char name[128]; } g_dump_titles[MAX_FOUND];
static int g_ndump_titles;

static void dump_title_clear(void)
{
    pthread_mutex_lock(&g_dump_lock);
    g_ndump_titles = 0;
    pthread_mutex_unlock(&g_dump_lock);
}

static void dump_title_add(const char *title_id, const char *name)
{
    if (!title_id || !title_id[0] || !name || !name[0]) return;
    pthread_mutex_lock(&g_dump_lock);
    for (int i = 0; i < g_ndump_titles; i++) {
        if (!strcmp(g_dump_titles[i].title_id, title_id)) {
            pthread_mutex_unlock(&g_dump_lock);
            return;
        }
    }
    if (g_ndump_titles < MAX_FOUND) {
        snprintf(g_dump_titles[g_ndump_titles].title_id, sizeof(g_dump_titles[0].title_id), "%s", title_id);
        snprintf(g_dump_titles[g_ndump_titles].name, sizeof(g_dump_titles[0].name), "%s", name);
        g_ndump_titles++;
    }
    pthread_mutex_unlock(&g_dump_lock);
}

static void dump_title_find(const char *title_id, char *out, size_t n)
{
    out[0] = 0;
    if (!title_id || !title_id[0]) return;
    pthread_mutex_lock(&g_dump_lock);
    for (int i = 0; i < g_ndump_titles; i++) {
        if (!strcmp(g_dump_titles[i].title_id, title_id)) {
            snprintf(out, n, "%s", g_dump_titles[i].name);
            break;
        }
    }
    pthread_mutex_unlock(&g_dump_lock);
}

static void scan_sce_sys(const char *sce_sys_dir)
{
    char p[FS_PATH_MAX], err[128] = "";
    int k = snprintf(p, sizeof(p), "%s/param.json", sce_sys_dir);
    if (k < 0 || (size_t)k >= sizeof(p)) return;
    char *buf = calloc(1, 65536);
    if (!buf) return;
    size_t got = 0;
    if (smb_is_path(p)) {
        smb_file_t *sf = smb_open_read(p, err, sizeof(err));
        if (sf) {
            ssize_t r = smb_pread(sf, buf, 65535, 0);
            if (r > 0) got = (size_t)r;
            smb_close(sf);
        }
    } else {
        FILE *f = fopen(p, "rb");
        if (f) {
            got = fread(buf, 1, 65535, f);
            fclose(f);
        }
    }
    if (got > 0) {
        pkg_info_t tmp = { 0 };
        read_param_json(buf, &tmp);
        if (tmp.title_id[0] && tmp.name[0]) dump_title_add(tmp.title_id, tmp.name);
    }
    free(buf);
}

static void installed_title_name(const char *title_id, char *out, size_t n)
{
    dump_title_find(title_id, out, n);
    if (out[0]) return;
#ifdef __PROSPERO__
    static const char *const jp[] = {
        "/user/appmeta/%s/param.json",
        "/system_data/priv/appmeta/%s/param.json",
        "/system_data/priv/appmeta/external/%s/param.json",
        "/user/app/%s/sce_sys/param.json",
        "/mnt/ext0/user/app/%s/sce_sys/param.json",
        "/mnt/ext1/user/app/%s/sce_sys/param.json",
        NULL
    };
    static const char *const sp[] = {
        "/user/appmeta/%s/param.sfo",
        "/system_data/priv/appmeta/%s/param.sfo",
        "/system_data/priv/appmeta/external/%s/param.sfo",
        "/user/app/%s/sce_sys/param.sfo",
        "/mnt/ext0/user/app/%s/sce_sys/param.sfo",
        "/mnt/ext1/user/app/%s/sce_sys/param.sfo",
        NULL
    };
    char p[128];
    if (!valid_title_id(title_id)) return;
    for (int i = 0; jp[i] && !out[0]; i++) {
        snprintf(p, sizeof(p), jp[i], title_id);
        FILE *f = fopen(p, "rb");
        if (!f) continue;
        char *buf = calloc(1, 65536);
        size_t got = buf ? fread(buf, 1, 65535, f) : 0;
        fclose(f);
        if (got > 0) {
            pkg_info_t tmp = { 0 };
            read_param_json(buf, &tmp);
            if (tmp.name[0]) snprintf(out, n, "%s", tmp.name);
        }
        free(buf);
    }
    for (int i = 0; sp[i] && !out[0]; i++) {
        snprintf(p, sizeof(p), sp[i], title_id);
        FILE *f = fopen(p, "rb");
        if (!f) continue;
        unsigned char *buf = calloc(1, 65536);
        size_t got = buf ? fread(buf, 1, 65535, f) : 0;
        fclose(f);
        if (got > 0) {
            pkg_info_t tmp = { 0 };
            char cat[8] = "";
            read_sfo(buf, got, &tmp, cat, sizeof(cat));
            if (tmp.name[0]) snprintf(out, n, "%s", tmp.name);
        }
        free(buf);
    }
#else
    (void)title_id;
    (void)n;
#endif
}

static void info_json(jb_t *b, const char *path, const pkg_info_t *i)
{
    char icon_p[FS_PATH_MAX], gname[128];
    installed_title_name(i->title_id, gname, sizeof(gname));
    jb_printf(b, "\"path\":");
    jb_str(b, path);
    jb_printf(b, ",\"name\":");
    jb_str(b, i->name);
    jb_printf(b, ",\"title_id\":");
    jb_str(b, i->title_id);
    jb_printf(b, ",\"content_id\":");
    jb_str(b, i->content_id);
    jb_printf(b, ",\"version\":");
    jb_str(b, i->version);
    if (gname[0]) {
        jb_printf(b, ",\"game_name\":");
        jb_str(b, gname);
    }
    jb_printf(b, ",\"kind\":\"%s\",\"size\":%lld,\"has_icon\":%s,\"installed\":%s", i->kind, i->size,
              pkg_icon_file(i->title_id, icon_p, sizeof(icon_p)) ? "true" : "false",
              is_title_installed(i->title_id) ? "true" : "false");
}

/* Free bytes where games are installed: the console's own storage. -1 when it is not known. */
static long long install_free(void)
{
#ifdef __PROSPERO__
    long long f = fs_free_bytes("/user");
    return f >= 0 ? f : fs_free_bytes("/data");
#else
    return fs_free_bytes(g_dir);
#endif
}

/* 0, with the reason in err, when the package does not fit on the console */
static int room_for(long long size, char *err, size_t errn)
{
    long long have = install_free();
    if (have < 0 || size + ROOM_MARGIN <= have) return 1;
    snprintf(err, errn, "not enough space on the PS5: needs %.2f GB, %.2f GB free", (double)size / 1073741824.0,
             (double)have / 1073741824.0);
    return 0;
}

static void jobs_json(jb_t *b, int newest_first)
{
    jb_printf(b, "\"installs\":[");
    for (int i = 0; i < g_n; i++) {
        const job_t *j = &g_jobs[newest_first ? g_n - 1 - i : i];
        jb_printf(b, "%s{\"id\":%d,\"state\":\"%s\",", i ? "," : "", j->id, k_state[j->state]);
        info_json(b, j->path, &j->info);
        jb_printf(b, ",\"time\":%lld,\"got\":%lld,\"total\":%lld,\"code\":%lld,\"delete_after\":%d,\"error\":",
                  j->time, j->got, j->total, (long long)j->code, j->delete_after);
        jb_str(b, j->error);
        jb_printf(b, "}");
    }
    jb_printf(b, "]");
}

static void save_locked(void)
{
    char tmp[FS_PATH_MAX + 40];
    jb_t b;
    jb_init(&b);
    jb_printf(&b, "{");
    jobs_json(&b, 0);
    jb_printf(&b, "}\n");
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_file);
    FILE *f = b.failed ? NULL : fopen(tmp, "wb");
    int ok = f && fwrite(b.buf, 1, b.len, f) == b.len;
    if (f && fclose(f) != 0) ok = 0;
    if (!ok || rename(tmp, g_file) != 0) log_line("pkg: list not saved");
    jb_free(&b);
}

static void load_locked(void)
{
    g_n = 0;
    FILE *f = fopen(g_file, "rb");
    char *s = f ? calloc(1, JOBS_MAX_BYTES) : NULL;
    if (s && fread(s, 1, JOBS_MAX_BYTES - 1, f) > 0) {
        const char *p = json_get(s, "installs"), *item;
        char v[16];
        while (p && g_n < MAX_JOBS && (p = json_next(p, &item)) != NULL) {
            job_t *j = &g_jobs[g_n++];
            memset(j, 0, sizeof(*j));
            j->id = (int)json_num(item, "id", 0);
            json_str(item, "path", j->path, sizeof(j->path));
            json_str(item, "name", j->info.name, sizeof(j->info.name));
            json_str(item, "title_id", j->info.title_id, sizeof(j->info.title_id));
            json_str(item, "content_id", j->info.content_id, sizeof(j->info.content_id));
            json_str(item, "version", j->info.version, sizeof(j->info.version));
            json_str(item, "kind", j->info.kind, sizeof(j->info.kind));
            j->info.size = json_num(item, "size", 0);
            j->time = json_num(item, "time", 0);
            j->got = json_num(item, "got", 0);
            j->total = json_num(item, "total", 0);
            j->code = (unsigned)json_num(item, "code", 0);
            j->delete_after = json_bool(item, "delete_after", 0);
            json_str(item, "error", j->error, sizeof(j->error));
            json_str(item, "state", v, sizeof(v));
            for (int k = 0; k < P_COUNT; k++)
                if (!strcmp(v, k_state[k])) j->state = k;
            if (j->path[0] != '/') g_n--;
        }
    }
    free(s);
    if (f) fclose(f);
    log_line("pkg: %d record(s)", g_n);
}

static const char *file_name(const job_t *j)
{
    return strrchr(j->path, '/') + 1;
}

static job_t *find_locked(int id)
{
    for (int i = 0; i < g_n; i++)
        if (g_jobs[i].id == id) return &g_jobs[i];
    return NULL;
}

static int open_job(const job_t *j)
{
    return j->state == P_WAITING || j->state == P_INSTALLING;
}

static int rank(const job_t *j)
{
    return !strcmp(j->info.kind, "game") ? 0 : !strcmp(j->info.kind, "update") ? 1 : 2;
}

/* The one being installed, or else the next: the oldest waiting, but a game goes before its own
 * updates, and these before its DLC */
static job_t *current_locked(void)
{
    job_t *next = NULL;
    for (int i = 0; i < g_n; i++) {
        job_t *j = &g_jobs[i];
        if (j->state == P_INSTALLING) return j;
        if (j->state != P_WAITING) continue;
        if (!next || (j->info.title_id[0] && !strcmp(j->info.title_id, next->info.title_id) && rank(j) < rank(next))) next = j;
    }
    return next;
}

static void finish_locked(job_t *j, int state, const char *error, unsigned code)
{
    j->state = state;
    j->code = code;
    snprintf(j->error, sizeof(j->error), "%s", error);
    log_line("pkg: %s: %s%s%s (0x%08x)", file_name(j), k_state[state], error[0] ? ": " : "", error, code);
    if (state == P_DONE || state == P_FAILED)
        notify_ps5(ui_text(state == P_DONE ? UI_PKG_DONE : UI_PKG_FAILED), j->info.name[0] ? j->info.name : file_name(j));
    save_locked();
}

static const char *why(unsigned code)
{
    return code == ERR_SPACE || code == ERR_SPACE_2 ? "space" : code == ERR_REFUSED ? "refused" : "installer";
}

static int pkg_exists(const char *path)
{
    if (smb_is_path(path)) {
        smb_stat_t st;
        return smb_stat(path, &st) && !st.dir;
    }
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static void submit(const job_t *copy)
{
    char cid[49] = "";
    char err[160];
    /* Another installation may have taken the room since this one was queued */
    int gone = !pkg_exists(copy->path), full = !gone && !room_for(copy->info.size, err, sizeof(err));
    int code = gone || full ? 0 : installer_submit(copy, cid, sizeof(cid));
    if (full) log_line("pkg: %s: %s", file_name(copy), err);
    pthread_mutex_lock(&g_lock);
    job_t *j = find_locked(copy->id);
    if (j && (gone || full || code)) {
        finish_locked(j, P_FAILED, gone ? "gone" : full ? "space" : why((unsigned)code), (unsigned)code);
    } else if (j) {
        if (cid[0]) snprintf(j->info.content_id, sizeof(j->info.content_id), "%s", cid);
        j->silent = 0;
        j->playable = 0;
        log_line("pkg: the PS5 took %s (%s)", file_name(j), j->info.content_id);
        save_locked();
    }
    pthread_mutex_unlock(&g_lock);
}

static void follow(const job_t *copy)
{
    static char said[17];
    progress_t p;
    int err = installer_poll(copy->info.content_id, &p);
    if (!err && strcmp(said, p.status)) {
        snprintf(said, sizeof(said), "%s", p.status);
        log_line("pkg: status %s, %lld of %lld bytes, error 0x%08x", p.status, p.got, p.total, p.error);
    }
    pthread_mutex_lock(&g_lock);
    job_t *j = find_locked(copy->id);
    char del_path[FS_PATH_MAX] = "";
    if (!j || j->state != P_INSTALLING) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    if (err || !p.status[0] || !strcmp(p.status, "none")) {
        if (++j->silent >= SILENT_POLLS) finish_locked(j, P_UNKNOWN, "unknown", (unsigned)err);
    } else {
        j->silent = 0;
        j->got = p.got;
        j->total = p.total;
        /* A package can be "playable" before its installation ended */
        int played = !strcmp(p.status, "playable") && p.total > 0 && p.got >= p.total;
        if (!played) j->playable = 0;
        else if (!j->playable) j->playable = now_ms();
        if (p.error || !strcmp(p.status, "error")) {
            finish_locked(j, P_FAILED, why(p.error), p.error);
        } else if (!strcmp(p.status, "completed") || (j->playable && now_ms() - j->playable >= PLAYABLE_MS)) {
            if (j->delete_after) snprintf(del_path, sizeof(del_path), "%s", j->path);
            finish_locked(j, P_DONE, "", 0);
        }
    }
    pthread_mutex_unlock(&g_lock);
    if (del_path[0]) {
        int del_ok = smb_is_path(del_path) ? smb_unlink(del_path, NULL, 0) : (unlink(del_path) == 0);
        if (del_ok) {
            fs_tell_changed(del_path, NULL);
            log_line("pkg: deleted %s after install", del_path);
        } else {
            log_line("pkg: could not delete %s (%s)", del_path, smb_is_path(del_path) ? "SMB error" : strerror(errno));
        }
    }
}

static void *worker(void *arg)
{
    static job_t copy;
    (void)arg;
    while (g_running) {
        int fresh = 0, have = 0;
        pthread_mutex_lock(&g_lock);
        job_t *j = current_locked();
        if (j) {
            have = 1;
            fresh = j->state == P_WAITING;
            if (fresh) {
                j->state = P_INSTALLING;
                save_locked();
            }
            copy = *j;
        }
        pthread_mutex_unlock(&g_lock);
        if (have && fresh) submit(&copy);
        else if (have) follow(&copy);
        for (int i = 0; i < (have ? POLL_MS : 500) / 100 && g_running; i++) sleep_ms(100);
    }
    return NULL;
}

int pkg_init(const char *state_dir)
{
    pthread_mutex_lock(&g_lock);
    snprintf(g_file, sizeof(g_file), "%s/pkg.json", state_dir);
    snprintf(g_dir, sizeof(g_dir), "%s", state_dir);
    load_locked();
    pthread_mutex_unlock(&g_lock);
    g_running = 1;
    if (thread_start(&g_thread, worker, NULL, "pkg")) return 1;
    g_running = 0;
    return 0;
}

void pkg_stop(void)
{
    if (!g_running) return;
    g_running = 0;
    pthread_join(g_thread, NULL);
    if (g_has_scan) pthread_join(g_scan_thread, NULL);
    g_has_scan = 0;
}

int pkg_check(const char *path, jb_t *b, char *err, size_t errn)
{
    char real[FS_PATH_MAX];
    pkg_info_t info;
    if (!fs_resolve(path, real, sizeof(real)) || !pkg_exists(real)) {
        snprintf(err, errn, "the package was not found in the allowed drives");
        return 0;
    }
    if (!pkg_read(real, &info, err, errn)) return 0;
    jb_printf(b, "{");
    info_json(b, real, &info);
    jb_printf(b, ",\"free\":%lld,\"margin\":%lld}", install_free(), ROOM_MARGIN);
    return 1;
}

int pkg_install_opts(const char *path, int delete_after, char *err, size_t errn)
{
    char real[FS_PATH_MAX];
    pkg_info_t info;
    if (!fs_resolve(path, real, sizeof(real)) || !pkg_exists(real)) {
        snprintf(err, errn, "the package was not found in the allowed drives");
        return 0;
    }
    if (!pkg_read(real, &info, err, errn)) return 0;
    if (!room_for(info.size, err, errn)) {
        log_line("pkg: %s refused: %s", strrchr(real, '/') + 1, err);
        return 0;
    }
    pthread_mutex_lock(&g_lock);
    int max = 0, there = 0;
    for (int i = 0; i < g_n; i++) {
        if (g_jobs[i].id > max) max = g_jobs[i].id;
        there |= open_job(&g_jobs[i]) && !strcmp(g_jobs[i].path, real);
    }
    /* Full: the oldest one that ended makes room */
    for (int i = 0; !there && g_n == MAX_JOBS && i < g_n; i++) {
        if (open_job(&g_jobs[i])) continue;
        g_n--;
        memmove(&g_jobs[i], &g_jobs[i + 1], sizeof(g_jobs[0]) * (size_t)(g_n - i));
    }
    int ok = !there && g_n < MAX_JOBS;
    if (ok) {
        job_t *j = &g_jobs[g_n++];
        memset(j, 0, sizeof(*j));
        j->id = max + 1;
        snprintf(j->path, sizeof(j->path), "%s", real);
        j->info = info;
        j->time = (long long)time(NULL);
        j->delete_after = delete_after ? 1 : 0;
        log_line("pkg: queued %s (%s, %s, %lld bytes)", file_name(j), info.kind, info.content_id, info.size);
        save_locked();
    } else {
        snprintf(err, errn, there ? "this package is already being installed" : "the list is full");
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}

int pkg_install(const char *path, char *err, size_t errn)
{
    return pkg_install_opts(path, 0, err, errn);
}

int pkg_remove(int id)
{
    pthread_mutex_lock(&g_lock);
    job_t *j = find_locked(id);
    int ok = j && j->state != P_INSTALLING;
    if (ok) {
        g_n--;
        memmove(j, j + 1, sizeof(*j) * (size_t)(g_n - (j - g_jobs)));
        save_locked();
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}

int pkg_is_active(void)
{
    pthread_mutex_lock(&g_lock);
    int on = current_locked() != NULL;
    pthread_mutex_unlock(&g_lock);
    return on;
}

static int inside(const char *path, const char *dir)
{
    size_t n = strlen(dir);
    return strncmp(path, dir, n) == 0 && (path[n] == 0 || path[n] == '/');
}

int pkg_busy_path(const char *path)
{
    int busy = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_n && !busy; i++) busy = open_job(&g_jobs[i]) && inside(g_jobs[i].path, path);
    pthread_mutex_unlock(&g_lock);
    return busy;
}

/* Returns 1 when the path is still there, at its new place */
static int moved_path(char *path, const char *from, const char *to)
{
    char now[FS_PATH_MAX * 2];
    if (!to) return 0;
    snprintf(now, sizeof(now), "%s%s", to, path + strlen(from));
    if (strlen(now) >= FS_PATH_MAX) return 0;
    memcpy(path, now, strlen(now) + 1);
    return 1;
}

void pkg_path_changed(const char *from, const char *to)
{
    pthread_mutex_lock(&g_lock);
    for (int i = g_nfound - 1; i >= 0; i--) {
        if (!inside(g_found[i].path, from) || moved_path(g_found[i].path, from, to)) continue;
        g_nfound--;
        memmove(&g_found[i], &g_found[i + 1], sizeof(g_found[0]) * (size_t)(g_nfound - i));
    }
    int changed = 0;
    for (int i = 0; i < g_n; i++)
        if (inside(g_jobs[i].path, from)) changed |= moved_path(g_jobs[i].path, from, to);
    if (changed) save_locked();
    pthread_mutex_unlock(&g_lock);
}

void pkg_json(jb_t *b)
{
    pthread_mutex_lock(&g_lock);
    jb_printf(b, "{");
    jobs_json(b, 1);
    jb_printf(b, ",\"free\":%lld,\"margin\":%lld", install_free(), ROOM_MARGIN);
    jb_printf(b, ",\"scanning\":%s,\"scanned\":%s,\"found\":[", g_scanning ? "true" : "false", g_scanned ? "true" : "false");
    for (int i = 0; i < g_nfound; i++) {
        jb_printf(b, "%s{", i ? "," : "");
        info_json(b, g_found[i].path, &g_found[i].info);
        jb_printf(b, "}");
    }
    jb_printf(b, "]}");
    pthread_mutex_unlock(&g_lock);
}

/* ---------- looking for packages ---------- */

static int is_pkg_name(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot && (!strcasecmp(dot, ".pkg") || !strcasecmp(dot, ".fpkg"));
}

static void scan_dir(const char *dir, int depth, int *left)
{
    char path[FS_PATH_MAX], err[160];
    if (smb_is_path(dir)) {
        smb_entry_t *se = malloc(sizeof(*se) * 512);
        int cnt = se ? smb_list(dir, se, 512, err, sizeof(err)) : -1;
        for (int i = 0; i < cnt && g_running && *left > 0; i++) {
            (*left)--;
            if (se[i].name[0] == '.') continue;
            int k = snprintf(path, sizeof(path), "%s/%s", dir, se[i].name);
            if (k < 0 || (size_t)k >= sizeof(path)) continue;
            if (se[i].dir) {
                if (!strcasecmp(se[i].name, "sce_sys")) scan_sce_sys(path);
                else if (depth < SCAN_DEPTH) scan_dir(path, depth + 1, left);
            } else if (!se[i].dir && is_pkg_name(se[i].name)) {
                pkg_info_t info;
                if (!pkg_read(path, &info, err, sizeof(err))) continue;
                pthread_mutex_lock(&g_lock);
                if (g_nfound < MAX_FOUND) {
                    snprintf(g_found[g_nfound].path, FS_PATH_MAX, "%s", path);
                    g_found[g_nfound++].info = info;
                }
                pthread_mutex_unlock(&g_lock);
            }
        }
        free(se);
        return;
    }
    DIR *d = opendir(dir);
    struct dirent *e;
    struct stat st;
    while (d && g_running && *left > 0 && (e = readdir(d)) != NULL) {
        (*left)--;
        if (e->d_name[0] == '.') continue;
        int k = snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        if (k < 0 || (size_t)k >= sizeof(path) || lstat(path, &st) != 0) continue;
        /* "user" is where the PS5 keeps the games installed on an extended drive */
        if (S_ISDIR(st.st_mode)) {
            if (!strcasecmp(e->d_name, "sce_sys")) scan_sce_sys(path);
            else if (depth < SCAN_DEPTH && !(depth == 1 && !strcmp(e->d_name, "user"))) scan_dir(path, depth + 1, left);
        } else if (S_ISREG(st.st_mode) && is_pkg_name(e->d_name)) {
            pkg_info_t info;
            if (!pkg_read(path, &info, err, sizeof(err))) continue;
            pthread_mutex_lock(&g_lock);
            if (g_nfound < MAX_FOUND) {
                snprintf(g_found[g_nfound].path, FS_PATH_MAX, "%s", path);
                g_found[g_nfound++].info = info;
            }
            pthread_mutex_unlock(&g_lock);
        }
    }
    if (d) closedir(d);
}

static void *scan_main(void *arg)
{
    jb_t b;
    char root[FS_PATH_MAX], only[FS_PATH_MAX];
    const char *p, *item;
    int left = SCAN_ENTRIES;
    long long start = now_ms();
    (void)arg;
    pthread_mutex_lock(&g_lock);
    snprintf(only, sizeof(only), "%s", g_scan_dir);
    pthread_mutex_unlock(&g_lock);
    if (only[0]) {
        scan_dir(only, 1, &left);
    } else {
        jb_init(&b);
        fs_roots_json(&b);
        for (p = b.failed ? NULL : json_get(b.buf, "roots"); p && (p = json_next(p, &item)) != NULL;)
            if (json_str(item, "path", root, sizeof(root))) scan_dir(root, 1, &left);
        jb_free(&b);
    }
    log_line("pkg: %d package(s) found in %lld ms, %d entries looked at", g_nfound, now_ms() - start, SCAN_ENTRIES - left);
    g_scanned = 1;
    g_scanning = 0;
    return NULL;
}

void pkg_scan_dir(const char *path)
{
    char real[FS_PATH_MAX] = "";
    if (g_scanning) return;
    if (path && path[0]) {
        if (!fs_resolve(path, real, sizeof(real))) return;
        if (smb_is_path(real)) {
            smb_stat_t sst;
            if (!smb_stat(real, &sst) || !sst.dir) return;
        } else {
            struct stat st;
            if (stat(real, &st) != 0 || !S_ISDIR(st.st_mode)) return;
        }
    }
    if (g_has_scan) pthread_join(g_scan_thread, NULL);
    g_scanning = 1;
    dump_title_clear();
    pthread_mutex_lock(&g_lock);
    g_nfound = 0;
    snprintf(g_scan_dir, sizeof(g_scan_dir), "%s", real);
    pthread_mutex_unlock(&g_lock);
    g_has_scan = thread_start(&g_scan_thread, scan_main, NULL, "pkg scan");
    if (!g_has_scan) g_scanning = 0;
}

void pkg_scan(void)
{
    pkg_scan_dir(NULL);
}

int pkg_stream_path(int id, const char *token, char *out, size_t n)
{
    int ok = 0;
    pthread_mutex_lock(&g_lock);
    const job_t *j = find_locked(id);
    if (j && (j->state == P_WAITING || j->state == P_INSTALLING) && smb_is_path(j->path)) {
        char want[32];
        snprintf(want, sizeof(want), "%llx", (unsigned long long)(j->time ^ (j->id * 0x9e3779b9ULL)));
        if (!strcmp(want, token)) {
            snprintf(out, n, "%s", j->path);
            ok = 1;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}
