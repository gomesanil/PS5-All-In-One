#include "exhistory.h"
#include "fs.h"
#include "log.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define MAX_REC  60
#define FILE_MAX (4 * 1024 * 1024)
#define PKG_LEN  (FS_PATH_MAX + EXHIST_NAME)

typedef struct {
    int id, npkg;
    long long time;
    char state[12], code[20], error[192], name[256], out[FS_PATH_MAX];
    char pkg[EXHIST_PKGS][PKG_LEN];
} rec_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static rec_t g_rec[MAX_REC];  /* oldest first */
static int g_n;
static unsigned long long g_rev = 1;
static char g_file[FS_PATH_MAX + 32];

/* live: newest first, and only what is still on the drives */
static void write_records(jb_t *b, int live)
{
    jb_printf(b, "{\"extractions\":[");
    for (int i = 0; i < g_n; i++) {
        const rec_t *r = &g_rec[live ? g_n - 1 - i : i];
        struct stat st;
        const char *state = live && !strcmp(r->state, "done") && strncmp(r->out, "smb://", 6) != 0 && stat(r->out, &st) != 0 ? "missing" : r->state;
        jb_printf(b, "%s{\"id\":%d,\"time\":%lld,\"state\":\"%s\",\"code\":", i ? "," : "", r->id, r->time, state);
        jb_str(b, r->code);
        jb_printf(b, ",\"error\":");
        jb_str(b, r->error);
        jb_printf(b, ",\"name\":");
        jb_str(b, r->name);
        jb_printf(b, ",\"out\":");
        jb_str(b, r->out);
        jb_printf(b, ",\"pkgs\":[");
        for (int k = 0, n = 0; k < r->npkg; k++) {
            if (live && strncmp(r->pkg[k], "smb://", 6) != 0 && stat(r->pkg[k], &st) != 0) continue;
            if (n++) jb_printf(b, ",");
            jb_str(b, r->pkg[k]);
        }
        jb_printf(b, "]}");
    }
    jb_printf(b, "]}\n");
}

static void save_locked(void)
{
    char tmp[FS_PATH_MAX + 40];
    jb_t b;
    if (!g_file[0]) return;
    jb_init(&b);
    write_records(&b, 0);
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_file);
    FILE *f = b.failed ? NULL : fopen(tmp, "wb");
    int ok = f && fwrite(b.buf, 1, b.len, f) == b.len;
    if (f && fclose(f) != 0) ok = 0;
    if (!ok || rename(tmp, g_file) != 0) log_line("exhistory: not saved");
    jb_free(&b);
}

void exhist_init(const char *state_dir)
{
    pthread_mutex_lock(&g_lock);
    g_n = 0;
    snprintf(g_file, sizeof(g_file), "%s/extractions.json", state_dir);
    FILE *f = fopen(g_file, "rb");
    char *s = f ? calloc(1, FILE_MAX) : NULL;
    if (s && fread(s, 1, FILE_MAX - 1, f) > 0) {
        const char *p = json_get(s, "extractions"), *item, *q, *one;
        while (p && g_n < MAX_REC && (p = json_next(p, &item)) != NULL) {
            rec_t *r = &g_rec[g_n++];
            memset(r, 0, sizeof(*r));
            r->id = (int)json_num(item, "id", 0);
            r->time = json_num(item, "time", 0);
            json_str(item, "state", r->state, sizeof(r->state));
            json_str(item, "code", r->code, sizeof(r->code));
            json_str(item, "error", r->error, sizeof(r->error));
            json_str(item, "name", r->name, sizeof(r->name));
            json_str(item, "out", r->out, sizeof(r->out));
            for (q = json_get(item, "pkgs"); q && r->npkg < EXHIST_PKGS && (q = json_next(q, &one)) != NULL;)
                if (json_str_at(one, r->pkg[r->npkg], PKG_LEN)) r->npkg++;
        }
    }
    free(s);
    if (f) fclose(f);
    g_rev++;
    log_line("exhistory: %d record(s)", g_n);
    pthread_mutex_unlock(&g_lock);
}

void exhist_add(const exhist_t *e)
{
    const char *slash = strrchr(e->archive, '/');
    pthread_mutex_lock(&g_lock);
    int max = g_n ? g_rec[g_n - 1].id : 0;
    if (g_n == MAX_REC) {
        g_n--;
        memmove(g_rec, g_rec + 1, sizeof(g_rec[0]) * (size_t)g_n);
    }
    rec_t *r = &g_rec[g_n++];
    memset(r, 0, sizeof(*r));
    r->id = max + 1;
    r->time = (long long)time(NULL);
    snprintf(r->state, sizeof(r->state), "%s", e->state);
    snprintf(r->code, sizeof(r->code), "%s", e->code);
    snprintf(r->error, sizeof(r->error), "%s", e->error);
    snprintf(r->name, sizeof(r->name), "%s", slash ? slash + 1 : e->archive);
    snprintf(r->out, sizeof(r->out), "%s", e->out);
    for (int i = 0; i < e->npkg && i < EXHIST_PKGS; i++) snprintf(r->pkg[r->npkg++], PKG_LEN, "%s/%s", r->out, e->pkg[i]);
    g_rev++;
    save_locked();
    pthread_mutex_unlock(&g_lock);
}

/* Returns 1 when path was at or inside from */
static int follow(char *path, size_t n, const char *from, const char *to)
{
    size_t len = strlen(from);
    char moved[PKG_LEN * 2];
    if (strncmp(path, from, len) != 0 || (path[len] != 0 && path[len] != '/')) return 0;
    snprintf(moved, sizeof(moved), "%s%s", to ? to : "", path + len);
    if (to && strlen(moved) < n) memcpy(path, moved, strlen(moved) + 1);
    return 1;
}

void exhist_path_changed(const char *from, const char *to)
{
    int changed = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_n; i++) {
        rec_t *r = &g_rec[i];
        if (strcmp(r->state, "done") != 0) continue;
        if (follow(r->out, sizeof(r->out), from, to)) {
            changed = 1;
            if (!to) snprintf(r->state, sizeof(r->state), "deleted");
        }
        for (int k = 0; k < r->npkg; k++) changed |= follow(r->pkg[k], PKG_LEN, from, to);
    }
    if (changed) {
        g_rev++;
        save_locked();
    }
    pthread_mutex_unlock(&g_lock);
}

int exhist_remove(int id)
{
    int found = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_n && !found; i++) {
        if (g_rec[i].id != id) continue;
        g_n--;
        memmove(&g_rec[i], &g_rec[i + 1], sizeof(g_rec[0]) * (size_t)(g_n - i));
        found = 1;
    }
    if (found) {
        g_rev++;
        save_locked();
    }
    pthread_mutex_unlock(&g_lock);
    return found;
}

int exhist_clear(int only_missing)
{
    int removed = 0;
    pthread_mutex_lock(&g_lock);
    if (!only_missing) {
        removed = g_n;
        g_n = 0;
    } else {
        int keep = 0;
        for (int i = 0; i < g_n; i++) {
            struct stat st;
            if (!strcmp(g_rec[i].state, "done") && (strncmp(g_rec[i].out, "smb://", 6) == 0 || stat(g_rec[i].out, &st) == 0)) {
                if (keep != i) g_rec[keep] = g_rec[i];
                keep++;
            } else {
                removed++;
            }
        }
        g_n = keep;
    }
    if (removed > 0) {
        g_rev++;
        save_locked();
    }
    pthread_mutex_unlock(&g_lock);
    return removed;
}

unsigned long long exhist_rev(void)
{
    pthread_mutex_lock(&g_lock);
    unsigned long long rev = g_rev;
    pthread_mutex_unlock(&g_lock);
    return rev;
}

void exhist_json(jb_t *b)
{
    pthread_mutex_lock(&g_lock);
    write_records(b, 1);
    pthread_mutex_unlock(&g_lock);
}
