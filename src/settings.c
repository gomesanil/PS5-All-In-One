#include "settings.h"
#include "fs.h"
#include "log.h"
#include "smb.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define FAV_MAX 16

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_file[FS_PATH_MAX];
static char g_fav[FAV_MAX][FS_PATH_MAX];
static int g_nfav;
static long long g_limit;
static int g_concurrent = 1;
static char g_key[SETTINGS_KEY_MAX];  /* the TorBox key: saved, never sent to the page */
static smb_share_t g_smb[SETTINGS_SMB_MAX];
static int g_nsmb, g_smb_next = 1;

/* secret: the file, with the key; otherwise /api/state, which only says whether there is one */
static void body_locked(jb_t *b, int secret)
{
    jb_printf(b, "{\"limit\":%lld,\"concurrent\":%d,\"favorites\":[", g_limit, g_concurrent);
    for (int i = 0; i < g_nfav; i++) {
        if (i) jb_printf(b, ",");
        jb_str(b, g_fav[i]);
    }
    jb_printf(b, "],\"smb\":[");
    for (int i = 0; i < g_nsmb; i++) {
        if (i) jb_printf(b, ",");
        jb_printf(b, "{\"id\":%d,\"url\":", g_smb[i].id);
        jb_str(b, g_smb[i].url);
        jb_printf(b, ",\"user\":");
        jb_str(b, g_smb[i].user);
        jb_printf(b, ",\"label\":");
        jb_str(b, g_smb[i].label);
        if (secret) {
            jb_printf(b, ",\"pass\":");
            jb_str(b, g_smb[i].pass);
        } else {
            jb_printf(b, ",\"has_pass\":%s", g_smb[i].pass[0] ? "true" : "false");
        }
        jb_printf(b, "}");
    }
    jb_printf(b, "]");
    if (secret && g_key[0]) {
        jb_printf(b, ",\"torbox_key\":");
        jb_str(b, g_key);
    } else if (!secret) {
        jb_printf(b, ",\"torbox\":%s", g_key[0] ? "true" : "false");
    }
    jb_printf(b, "}");
}

static void save_locked(void)
{
    jb_t b;
    char tmp[FS_PATH_MAX + 8];
    jb_init(&b);
    body_locked(&b, 1);
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_file);
    FILE *f = b.failed ? NULL : fopen(tmp, "wb");
    int ok = f && fwrite(b.buf, 1, b.len, f) == b.len;
    if (f && fclose(f) != 0) ok = 0;
    if (!ok || rename(tmp, g_file) != 0) log_line("settings: not saved (%s)", strerror(errno));
    jb_free(&b);
}

static void drop_locked(int i)
{
    g_nfav--;
    if (i < g_nfav) memmove(g_fav[i], g_fav[i + 1], (size_t)(g_nfav - i) * sizeof(g_fav[0]));
}

void settings_init(const char *state_dir)
{
    static char buf[FAV_MAX * FS_PATH_MAX + 8192];
    const char *p, *item;
    pthread_mutex_lock(&g_lock);
    snprintf(g_file, sizeof(g_file), "%s/settings.json", state_dir);
    g_nfav = 0;
    g_nsmb = 0;
    g_smb_next = 1;
    g_limit = 0;
    g_concurrent = 1;
    g_key[0] = 0;
    FILE *f = fopen(g_file, "rb");
    if (f) {
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        buf[n] = 0;
        fclose(f);
        g_limit = json_num(buf, "limit", 0);
        if (g_limit < 0) g_limit = 0;
        int conc = (int)json_num(buf, "concurrent", 1);
        g_concurrent = conc < 1 ? 1 : conc > 3 ? 3 : conc;
        json_str(buf, "torbox_key", g_key, sizeof(g_key));
        for (p = json_get(buf, "favorites"); p && g_nfav < FAV_MAX && (p = json_next(p, &item)) != NULL;)
            if (json_str_at(item, g_fav[g_nfav], FS_PATH_MAX)) g_nfav++;
        for (p = json_get(buf, "smb"); p && g_nsmb < SETTINGS_SMB_MAX && (p = json_next(p, &item)) != NULL;) {
            smb_share_t *s = &g_smb[g_nsmb];
            memset(s, 0, sizeof(*s));
            s->id = (int)json_num(item, "id", g_smb_next);
            if (s->id >= g_smb_next) g_smb_next = s->id + 1;
            json_str(item, "url", s->url, sizeof(s->url));
            json_str(item, "user", s->user, sizeof(s->user));
            json_str(item, "pass", s->pass, sizeof(s->pass));
            json_str(item, "label", s->label, sizeof(s->label));
            if (s->url[0]) g_nsmb++;
        }
    }
    pthread_mutex_unlock(&g_lock);
    log_line("settings: limit %lld bytes/s, %d favourite folder(s), %d SMB share(s), TorBox key %s",
             g_limit, g_nfav, g_nsmb, g_key[0] ? "saved" : "none");
}

long long settings_limit(void)
{
    return __atomic_load_n(&g_limit, __ATOMIC_RELAXED);
}

void settings_set_limit(long long bytes)
{
    pthread_mutex_lock(&g_lock);
    __atomic_store_n(&g_limit, bytes > 0 ? bytes : 0, __ATOMIC_RELAXED);
    save_locked();
    pthread_mutex_unlock(&g_lock);
    log_line("settings: limit %lld bytes/s", g_limit);
}

int settings_concurrent(void)
{
    return __atomic_load_n(&g_concurrent, __ATOMIC_RELAXED);
}

void settings_set_concurrent(int n)
{
    int clamped = n < 1 ? 1 : n > 3 ? 3 : n;
    pthread_mutex_lock(&g_lock);
    __atomic_store_n(&g_concurrent, clamped, __ATOMIC_RELAXED);
    save_locked();
    pthread_mutex_unlock(&g_lock);
    log_line("settings: max concurrent downloads %d", clamped);
}

int settings_favorite(const char *path, int on, char *err, size_t errn)
{
    char dir[FS_PATH_MAX];
    struct stat st;
    smb_stat_t sst;
    if (!on) {
        /* A drive taken out must not keep its favourites there for ever: no path check here */
        snprintf(dir, sizeof(dir), "%s", path);
    } else if (!fs_resolve(path, dir, sizeof(dir)) ||
               (smb_is_path(dir) ? (!smb_stat(dir, &sst) || !sst.dir) : (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)))) {
        snprintf(err, errn, "the folder is outside the allowed drives");
        return 0;
    }
    int at = -1, ok = 1;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_nfav; i++)
        if (!strcmp(g_fav[i], dir)) at = i;
    if (on && at < 0 && g_nfav == FAV_MAX) {
        snprintf(err, errn, "there are already %d favourites", FAV_MAX);
        ok = 0;
    } else if (on && at < 0) {
        snprintf(g_fav[g_nfav++], FS_PATH_MAX, "%s", dir);
        save_locked();
    } else if (!on && at >= 0) {
        drop_locked(at);
        save_locked();
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}

void settings_path_changed(const char *from, const char *to)
{
    size_t n = strlen(from);
    int changed = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = g_nfav - 1; i >= 0; i--) {
        char now[FS_PATH_MAX * 2];
        if (strncmp(g_fav[i], from, n) || (g_fav[i][n] != 0 && g_fav[i][n] != '/')) continue;
        changed = 1;
        if (to) snprintf(now, sizeof(now), "%s%s", to, g_fav[i] + n);
        if (!to || strlen(now) >= FS_PATH_MAX) drop_locked(i);
        else memcpy(g_fav[i], now, strlen(now) + 1);
    }
    if (changed) save_locked();
    pthread_mutex_unlock(&g_lock);
}

int settings_torbox_key(char *out, size_t n)
{
    pthread_mutex_lock(&g_lock);
    snprintf(out, n, "%s", g_key);
    pthread_mutex_unlock(&g_lock);
    return out[0] != 0;
}

void settings_set_torbox_key(const char *key)
{
    pthread_mutex_lock(&g_lock);
    snprintf(g_key, sizeof(g_key), "%s", key);
    save_locked();
    pthread_mutex_unlock(&g_lock);
    log_line("settings: TorBox key %s", key[0] ? "saved" : "removed");
}

int settings_smb_list(smb_share_t *out, int max)
{
    pthread_mutex_lock(&g_lock);
    int n = g_nsmb < max ? g_nsmb : max;
    if (out && n > 0) memcpy(out, g_smb, (size_t)n * sizeof(*out));
    pthread_mutex_unlock(&g_lock);
    return n;
}

int settings_smb_add(const char *url, const char *user, const char *pass, const char *label, char *err, size_t errn)
{
    char host[128], share[128], rel[512], norm[512];
    if (!smb_parse_url(url, host, sizeof(host), share, sizeof(share), rel, sizeof(rel))) {
        if (err && errn) snprintf(err, errn, "invalid smb:// URL (use smb://host/share)");
        return 0;
    }
    if (rel[0]) snprintf(norm, sizeof(norm), "smb://%s/%s/%s", host, share, rel);
    else snprintf(norm, sizeof(norm), "smb://%s/%s", host, share);

    pthread_mutex_lock(&g_lock);
    smb_share_t *s = NULL;
    for (int i = 0; i < g_nsmb; i++) {
        if (!strcasecmp(g_smb[i].url, norm)) {
            s = &g_smb[i];
            break;
        }
    }
    if (!s) {
        if (g_nsmb >= SETTINGS_SMB_MAX) {
            pthread_mutex_unlock(&g_lock);
            if (err && errn) snprintf(err, errn, "there are already %d SMB shares", SETTINGS_SMB_MAX);
            return 0;
        }
        s = &g_smb[g_nsmb++];
        memset(s, 0, sizeof(*s));
        s->id = g_smb_next++;
    }
    snprintf(s->url, sizeof(s->url), "%s", norm);
    snprintf(s->user, sizeof(s->user), "%s", user ? user : "");
    if (pass && pass[0]) snprintf(s->pass, sizeof(s->pass), "%s", pass);
    else if (!user || !user[0]) s->pass[0] = 0;
    snprintf(s->label, sizeof(s->label), "%s", label ? label : "");
    int id = s->id;
    save_locked();
    pthread_mutex_unlock(&g_lock);
    smb_reset_sessions();
    log_line("settings: SMB share %s saved (id %d)", norm, id);
    return id;
}

int settings_smb_remove(int id)
{
    int found = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_nsmb; i++) {
        if (g_smb[i].id != id) continue;
        g_nsmb--;
        if (i < g_nsmb) memmove(&g_smb[i], &g_smb[i + 1], (size_t)(g_nsmb - i) * sizeof(g_smb[0]));
        found = 1;
        break;
    }
    if (found) save_locked();
    pthread_mutex_unlock(&g_lock);
    if (found) smb_reset_sessions();
    return found;
}

int settings_smb_creds(const char *host, const char *share, char *user, size_t un, char *pass, size_t pn)
{
    int found = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_nsmb; i++) {
        char rh[128], rs[128], rrel[512];
        if (!smb_parse_url(g_smb[i].url, rh, sizeof(rh), rs, sizeof(rs), rrel, sizeof(rrel))) continue;
        if (!strcmp(host, rh) && !strcasecmp(share, rs)) {
            if (user && un) snprintf(user, un, "%s", g_smb[i].user);
            if (pass && pn) snprintf(pass, pn, "%s", g_smb[i].pass);
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return found;
}

void settings_json(jb_t *b)
{
    pthread_mutex_lock(&g_lock);
    jb_printf(b, "\"settings\":");
    body_locked(b, 0);
    pthread_mutex_unlock(&g_lock);
}
