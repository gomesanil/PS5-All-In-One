#include "web.h"
#include "catch.h"
#include "dl.h"
#include "exhistory.h"
#include "extract.h"
#include "fs.h"
#include "history.h"
#include "http.h"
#include "json.h"
#include "log.h"
#include "pkg.h"
#include "settings.h"
#include "smb.h"
#include "torbox.h"
#include "ui_text.h"
#include "util.h"
#include "version.h"
#include "web_index.h"  /* generated from web/index.html by tools/embed_web.py */

#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define LOG_TAIL    32768
#define HEAD_MAX    16384
#define BODY_MAX    (1024 * 1024)
#define MAX_PATHS   256
#define WEB_WORKERS 6
#define WEB_QUEUE   32
#define FILE_CHUNK  (64 * 1024)

static struct {
    int fd, port;
    pthread_t thread, workers[WEB_WORKERS];
    int nworkers;
    int q[WEB_QUEUE], q_head, q_tail, q_count;
    pthread_mutex_t q_lock;
    pthread_cond_t q_cond;
    volatile int running, exit_asked;
    long long started;
    char log_path[200];
    long long phone;            /* when a phone last asked for the state */
} g_web = { .fd = -1, .q_lock = PTHREAD_MUTEX_INITIALIZER, .q_cond = PTHREAD_COND_INITIALIZER };

static int write_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len > 0) {
        ssize_t w = write(fd, p, len);
        if (w <= 0) return 0;
        p += w;
        len -= (size_t)w;
    }
    return 1;
}

static void respond(int fd, int code, const char *type, const char *extra, const void *body, size_t len)
{
    char hdr[512];
    const char *text = code == 200 ? "OK" : code == 403 ? "Forbidden" : code == 404 ? "Not Found" : code == 409 ? "Conflict" : "Bad Request";
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\n"
                     "%sConnection: close\r\n\r\n",
                     code, text, type, len, extra ? extra : "");
    write_all(fd, hdr, (size_t)n);
    if (len) write_all(fd, body, len);
}

static void respond_json(int fd, int code, jb_t *b)
{
    if (b->failed) respond(fd, 500, "text/plain", NULL, "out of memory", 13);
    else respond(fd, code, "application/json", NULL, b->buf, b->len);
}

/* {"ok":true} or {"ok":false,"error":"..."} */
static void respond_result(int fd, int ok, const char *err)
{
    jb_t b;
    jb_init(&b);
    if (ok) {
        jb_printf(&b, "{\"ok\":true}");
    } else {
        jb_printf(&b, "{\"ok\":false,\"error\":");
        jb_str(&b, err && err[0] ? err : "not possible now");
        jb_printf(&b, "}");
    }
    respond_json(fd, ok ? 200 : 409, &b);
    jb_free(&b);
}

/* The value of key in a query string, URL-decoded */
static int query_get(const char *query, const char *key, char *out, size_t cap)
{
    size_t klen = strlen(key);
    for (const char *p = query; p && *p;) {
        if (!strncmp(p, key, klen) && p[klen] == '=') {
            p += klen + 1;
            size_t o = 0;
            while (*p && *p != '&' && o + 1 < cap) {
                if (*p == '%' && p[1] && p[2]) {
                    char hex[3] = { p[1], p[2], 0 };
                    out[o++] = (char)strtol(hex, NULL, 16);
                    p += 3;
                } else {
                    out[o++] = *p == '+' ? ' ' : *p;
                    p++;
                }
            }
            out[o] = 0;
            return 1;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return 0;
}

#define PHONE_MS 6000

static void send_state(int fd, const char *head)
{
    char agent[256];
    if (http_header(head, strlen(head), "User-Agent", agent, sizeof(agent)) &&
        (strstr(agent, "iPhone") || strstr(agent, "Android") || strstr(agent, "Mobile")))
        __atomic_store_n(&g_web.phone, now_ms(), __ATOMIC_RELAXED);
    long long phone_at = __atomic_load_n(&g_web.phone, __ATOMIC_RELAXED);
    jb_t b;
    char ip[64] = "", address[96] = "";
    if (local_ipv4(ip, sizeof(ip))) snprintf(address, sizeof(address), "http://%s:%d", ip, g_web.port);
    jb_init(&b);
    jb_printf(&b,
              "{\"version\":\"%s\",\"build\":%d,\"lang\":\"%s\",\"uptime\":%lld,\"roots_loaded\":%d,"
              "\"history_rev\":%llu,\"exhist_rev\":%llu,\"phone\":%s,\"address\":",
              PSDM_VERSION, PSDM_BUILD, ui_lang_code(), (now_ms() - g_web.started) / 1000, http_roots_loaded(),
              history_rev(), exhist_rev(), phone_at && now_ms() - phone_at < PHONE_MS ? "true" : "false");
    jb_str(&b, address);
    jb_printf(&b, ",");
    dl_state_json(&b);
    jb_printf(&b, ",");
    settings_json(&b);
    jb_printf(&b, ",");
    fs_job_json(&b);
    jb_printf(&b, ",");
    catch_json(&b);
    jb_printf(&b, ",");
    tb_json(&b);
    jb_printf(&b, "}");
    respond_json(fd, 200, &b);
    jb_free(&b);
}

static void send_log(int fd, const char *query)
{
    char *buf = malloc(LOG_TAIL);
    if (!buf) {
        respond(fd, 500, "text/plain", NULL, "out of memory", 13);
        return;
    }
    char since_s[24];
    struct stat st;
    long size = stat(g_web.log_path, &st) == 0 ? (long)st.st_size : 0;
    long from = size > LOG_TAIL ? size - LOG_TAIL : 0;
    if (query_get(query, "since", since_s, sizeof(since_s))) {
        long since = atol(since_s);
        if (since >= 0 && since <= size) from = since;
        if (size - from > LOG_TAIL) from = size - LOG_TAIL;
    }
    size_t got = 0;
    FILE *f = fopen(g_web.log_path, "rb");
    if (f) {
        fseek(f, from, SEEK_SET);
        got = fread(buf, 1, LOG_TAIL, f);
        fclose(f);
    }
    char extra[64];
    snprintf(extra, sizeof(extra), "X-Log-Offset: %ld\r\n", from + (long)got);
    respond(fd, 200, "text/plain; charset=utf-8", extra, buf, got);
    free(buf);
}

static void send_file(int fd, const char *real, long long size)
{
    FILE *f = NULL;
    smb_file_t *sf = NULL;
    char serr[128] = "";
    if (smb_is_path(real)) {
        sf = smb_open_read(real, serr, sizeof(serr));
        if (!sf) {
            respond_result(fd, 0, serr[0] ? serr : "cannot read SMB file");
            return;
        }
    } else {
        f = fopen(real, "rb");
        if (!f) {
            respond_result(fd, 0, strerror(errno));
            return;
        }
    }
    char *buf = malloc(FILE_CHUNK);
    if (!buf) {
        if (sf) smb_close(sf);
        else fclose(f);
        respond(fd, 500, "text/plain", NULL, "out of memory", 13);
        return;
    }
    const char *slash = strrchr(real, '/'), *raw = slash ? slash + 1 : real;
    char fname[256], hdr[768];
    size_t o = 0;
    for (; *raw && o + 1 < sizeof(fname); raw++) {
        unsigned char c = (unsigned char)*raw;
        if (c < 0x20 || c == '"' || c == '\\' || c == 127) fname[o++] = '_';
        else fname[o++] = (char)c;
    }
    fname[o] = 0;
    int hn = snprintf(hdr, sizeof(hdr),
                      "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: %lld\r\n"
                      "Content-Disposition: attachment; filename=\"%s\"\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                      size, fname[0] ? fname : "download");
    if (hn > 0 && write_all(fd, hdr, (size_t)hn)) {
        for (;;) {
            long long got = sf ? smb_read(sf, buf, FILE_CHUNK) : (long long)fread(buf, 1, FILE_CHUNK, f);
            if (got <= 0) break;
            if (!write_all(fd, buf, (size_t)got)) break;
        }
    }
    free(buf);
    if (sf) smb_close(sf);
    else fclose(f);
}

/* The strings of a JSON array of strings, copied into one block; returns how many */
static int string_list(const char *arr, char ***out)
{
    const char *p = arr, *item;
    int n = 0;
    char **list = calloc(MAX_PATHS, sizeof(char *));
    if (!list) return 0;
    while (p && n < MAX_PATHS && (p = json_next(p, &item)) != NULL) {
        list[n] = malloc(FS_PATH_MAX);
        if (!list[n] || !json_str_at(item, list[n], FS_PATH_MAX)) {
            free(list[n]);
            break;
        }
        n++;
    }
    *out = list;
    return n;
}

static void free_list(char **list, int n)
{
    for (int i = 0; i < n; i++) free(list[i]);
    free(list);
}

/* The headers given with a link. Returns 1 with *opts set (NULL when none was given), or 0 with err set. */
static int read_opts(const char *body, http_opts_t *o, const http_opts_t **opts, char *err, size_t errn)
{
    char *v = malloc(sizeof(o->cookie) + 1);
    if (!v) {
        snprintf(err, errn, "out of memory");
        return 0;
    }
    const struct { const char *key; char *to; size_t size; } f[] = {
        { "cookie", o->cookie, sizeof(o->cookie) }, { "auth", o->auth, sizeof(o->auth) },
        { "referer", o->referer, sizeof(o->referer) }, { "agent", o->agent, sizeof(o->agent) },
    };
    memset(o, 0, sizeof(*o));
    *opts = NULL;
    for (int i = 0; i < 4; i++) {
        json_str(body, f[i].key, v, sizeof(o->cookie) + 1);
        if (strlen(v) >= f[i].size) {
            snprintf(err, errn, "the %s is too long", f[i].key);
            free(v);
            return 0;
        }
        snprintf(f[i].to, f[i].size, "%s", v);
        if (v[0]) *opts = o;
    }
    free(v);
    return 1;
}

static void api_downloads(int fd, const char *method, const char *rest, const char *body)
{
    char *url = malloc(HTTP_URL_MAX);
    http_opts_t *opts_buf = malloc(sizeof(*opts_buf));
    char err[192] = "", dir[FS_PATH_MAX], name[256];
    const http_opts_t *opts;
    if (!url || !opts_buf) {
        free(url);
        free(opts_buf);
        respond(fd, 500, "text/plain", NULL, "out of memory", 13);
        return;
    }
    if (!rest[0]) {
        if (strcmp(method, "POST") != 0) {
            respond(fd, 400, "text/plain", NULL, "use POST", 8);
            free(url);
            free(opts_buf);
            return;
        }
        if (!json_str(body, "url", url, HTTP_URL_MAX) || !json_str(body, "dir", dir, sizeof(dir))) {
            respond_result(fd, 0, "url and dir are required");
            free(url);
            free(opts_buf);
            return;
        }
        json_str(body, "name", name, sizeof(name));
        int id = !read_opts(body, opts_buf, &opts, err, sizeof(err)) ? 0 :
                 dl_add_opts(url, dir, name, (int)json_num(body, "connections", 0), json_bool(body, "insecure", 1),
                             json_bool(body, "extract", 0), opts, err, sizeof(err));
        free(url);
        free(opts_buf);
        if (!id) {
            jb_t b;
            jb_init(&b);
            jb_printf(&b, "{\"ok\":false,\"error\":");
            jb_str(&b, err);
            jb_printf(&b, "}");
            respond_json(fd, 400, &b);
            jb_free(&b);
            return;
        }
        jb_t b;
        jb_init(&b);
        jb_printf(&b, "{\"ok\":true,\"id\":%d}", id);
        respond_json(fd, 200, &b);
        jb_free(&b);
        return;
    }
    int id = atoi(rest);
    const char *action = strchr(rest, '/');
    if (!strcmp(method, "DELETE") && !action) {
        respond_result(fd, dl_remove(id), "no such download");
    } else if (strcmp(method, "POST") != 0 || !action) {
        respond(fd, 404, "text/plain", NULL, "not found", 9);
    } else if (!strcmp(action, "/pause")) {
        respond_result(fd, dl_pause(id), NULL);
    } else if (!strcmp(action, "/resume")) {
        respond_result(fd, dl_resume(id), NULL);
    } else if (!strcmp(action, "/retry")) {
        respond_result(fd, dl_retry(id, json_get(body, "insecure") ? json_bool(body, "insecure", 0) : -1), NULL);
    } else if (!strcmp(action, "/url")) {
        int ok = json_str(body, "url", url, HTTP_URL_MAX) && read_opts(body, opts_buf, &opts, err, sizeof(err)) &&
                 dl_set_url(id, url, opts, 1, err, sizeof(err));
        respond_result(fd, ok, err[0] ? err : "url is required");
    } else if (!strcmp(action, "/move")) {
        char dir_arg[16] = "";
        int ok = json_str(body, "dir", dir_arg, sizeof(dir_arg)) && dl_move(id, dir_arg);
        respond_result(fd, ok, "cannot reorder");
    } else {
        respond(fd, 404, "text/plain", NULL, "not found", 9);
    }
    free(url);
    free(opts_buf);
}

static void api_fs(int fd, const char *method, const char *rest, const char *query, const char *body)
{
    char err[192] = "", path[FS_PATH_MAX], name[256], to[FS_PATH_MAX], op[16];
    jb_t b;
    jb_init(&b);
    if (!strcmp(rest, "roots")) {
        fs_roots_json(&b);
        respond_json(fd, 200, &b);
    } else if (!strcmp(rest, "list")) {
        if (!query_get(query, "path", path, sizeof(path)) || !fs_list_json(path, &b, err, sizeof(err)))
            respond_result(fd, 0, err[0] ? err : "path is required");
        else
            respond_json(fd, 200, &b);
    } else if (!strcmp(rest, "download") && !strcmp(method, "GET")) {
        char real[FS_PATH_MAX];
        long long fsize = -1;
        int ok_file = query_get(query, "path", path, sizeof(path)) && fs_resolve(path, real, sizeof(real));
        if (ok_file) {
            if (smb_is_path(real)) {
                smb_stat_t sst;
                if (smb_stat(real, &sst) && !sst.dir) fsize = sst.size;
                else ok_file = 0;
            } else {
                struct stat st;
                if (stat(real, &st) == 0 && S_ISREG(st.st_mode)) fsize = (long long)st.st_size;
                else ok_file = 0;
            }
        }
        if (!ok_file) respond_result(fd, 0, "file not found in the allowed drives");
        else send_file(fd, real, fsize);
    } else if (strcmp(method, "POST") != 0) {
        respond(fd, 400, "text/plain", NULL, "use POST", 8);
    } else if (!strcmp(rest, "mkdir")) {
        respond_result(fd, json_str(body, "path", path, sizeof(path)) && fs_mkdir(path, err, sizeof(err)), err);
    } else if (!strcmp(rest, "rename")) {
        int ok = json_str(body, "path", path, sizeof(path)) && json_str(body, "name", name, sizeof(name)) &&
                 fs_rename(path, name, err, sizeof(err));
        respond_result(fd, ok, err);
    } else if (!strcmp(rest, "paste")) {
        char **list = NULL;
        int n = string_list(json_get(body, "from"), &list);
        int ok = json_str(body, "op", op, sizeof(op)) && json_str(body, "to", to, sizeof(to)) &&
                 (!strcmp(op, "copy") || !strcmp(op, "move")) &&
                 fs_paste(!strcmp(op, "move"), (const char *const *)list, n, to, err, sizeof(err));
        free_list(list, n);
        respond_result(fd, ok, err[0] ? err : "op, from and to are required");
    } else if (!strcmp(rest, "delete")) {
        char **list = NULL;
        int n = string_list(json_get(body, "paths"), &list);
        int ok = fs_delete((const char *const *)list, n, err, sizeof(err));
        free_list(list, n);
        respond_result(fd, ok, err);
    } else if (!strcmp(rest, "extract")) {
        char pw[256] = "";
        char **only = NULL;
        int nonly = string_list(json_get(body, "only"), &only);
        json_str(body, "password", pw, sizeof(pw));
        int ok = json_str(body, "path", path, sizeof(path)) && json_str(body, "to", to, sizeof(to)) &&
                 extract_start_only(path, to, pw, json_bool(body, "subfolder", 1), json_bool(body, "delete", 0),
                                    (const char *const *)only, nonly, err, sizeof(err));
        free_list(only, nonly);
        memset(pw, 0, sizeof(pw));
        respond_result(fd, ok, err[0] ? err : "path and to are required");
    } else if (!strcmp(rest, "archive/list")) {
        char pw[256] = "", code[24] = "";
        json_str(body, "password", pw, sizeof(pw));
        int ok = json_str(body, "path", path, sizeof(path)) && extract_list(path, pw, &b, code, sizeof(code), err, sizeof(err));
        memset(pw, 0, sizeof(pw));
        if (ok) {
            respond_json(fd, 200, &b);
        } else {
            jb_free(&b);
            jb_init(&b);
            jb_printf(&b, "{\"ok\":false,\"code\":");
            jb_str(&b, code);
            jb_printf(&b, ",\"error\":");
            jb_str(&b, err[0] ? err : "path is required");
            jb_printf(&b, "}");
            respond_json(fd, 409, &b);
        }
    } else if (!strcmp(rest, "job/cancel")) {
        fs_job_cancel();
        respond_result(fd, 1, NULL);
    } else {
        respond(fd, 404, "text/plain", NULL, "not found", 9);
    }
    jb_free(&b);
}

static void api_pkg(int fd, const char *method, const char *rest, const char *body)
{
    char err[192] = "", path[FS_PATH_MAX];
    if (!rest[0] && !strcmp(method, "GET")) {
        jb_t b;
        jb_init(&b);
        pkg_json(&b);
        respond_json(fd, 200, &b);
        jb_free(&b);
    } else if (!strncmp(rest, "icon/", 5) && !strcmp(method, "GET")) {
        char id[32];
        snprintf(id, sizeof(id), "%s", rest + 5);
        size_t len = strlen(id);
        if (len > 4 && !strcmp(id + len - 4, ".png")) id[len - 4] = 0;
        if (!pkg_icon_file(id, path, sizeof(path))) {
            respond(fd, 404, "text/plain", NULL, "not found", 9);
            return;
        }
        FILE *f = fopen(path, "rb");
        if (!f) {
            respond(fd, 404, "text/plain", NULL, "not found", 9);
            return;
        }
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz <= 0 || sz > 1048576) {
            fclose(f);
            respond(fd, 404, "text/plain", NULL, "not found", 9);
            return;
        }
        char *buf = malloc((size_t)sz);
        size_t got = buf ? fread(buf, 1, (size_t)sz, f) : 0;
        fclose(f);
        if (buf && got == (size_t)sz) respond(fd, 200, "image/png", "Cache-Control: public, max-age=604800, immutable\r\n", buf, got);
        else respond(fd, 500, "text/plain", NULL, "read failed", 11);
        free(buf);
    } else if (!strcmp(method, "DELETE")) {
        respond_result(fd, pkg_remove(atoi(rest)), "the PS5 is installing it");
    } else if (strcmp(method, "POST") != 0) {
        respond(fd, 400, "text/plain", NULL, "use POST", 8);
    } else if (!strcmp(rest, "install")) {
        int ok = json_str(body, "path", path, sizeof(path)) && pkg_install_opts(path, json_bool(body, "delete", 0), err, sizeof(err));
        respond_result(fd, ok, err[0] ? err : "path is required");
    } else if (!strcmp(rest, "check")) {
        jb_t b;
        jb_init(&b);
        if (json_str(body, "path", path, sizeof(path)) && pkg_check(path, &b, err, sizeof(err))) respond_json(fd, 200, &b);
        else respond_result(fd, 0, err[0] ? err : "path is required");
        jb_free(&b);
    } else if (!strcmp(rest, "scan")) {
        path[0] = 0;
        if (body) json_str(body, "path", path, sizeof(path));
        pkg_scan_dir(path[0] ? path : NULL);
        respond_result(fd, 1, NULL);
    } else {
        respond(fd, 404, "text/plain", NULL, "not found", 9);
    }
}

static void api_catch(int fd, const char *rest, const char *body)
{
    char err[192] = "";
    if (!rest[0]) {
        respond_result(fd, catch_start((int)json_num(body, "download", 0), g_web.port, err, sizeof(err)), err);
    } else if (!strcmp(rest, "/pick")) {
        respond_result(fd, catch_pick((int)json_num(body, "file", -1), err, sizeof(err)), err);
    } else if (!strcmp(rest, "/cancel")) {
        catch_cancel();
        respond_result(fd, 1, NULL);
    } else {
        respond(fd, 404, "text/plain", NULL, "not found", 9);
    }
}

static void api_torbox(int fd, const char *method, const char *rest, const char *body)
{
    char err[192] = "", dir[FS_PATH_MAX], key[256] = "";
    if (!rest[0] && !strcmp(method, "POST")) {
        char *magnet = malloc(4096);
        if (!magnet) {
            respond(fd, 500, "text/plain", NULL, "out of memory", 13);
            return;
        }
        int ok = (json_str(body, "link", magnet, 4096) || json_str(body, "magnet", magnet, 4096)) &&
                 json_str(body, "dir", dir, sizeof(dir));
        respond_result(fd, ok && tb_add(magnet, dir, (int)json_num(body, "connections", 0), err, sizeof(err)), err[0] ? err : "link and dir are required");
        memset(magnet, 0, 4096);
        free(magnet);
    } else if (!strcmp(rest, "/key") && !strcmp(method, "POST")) {
        int ok = json_str(body, "key", key, sizeof(key));
        if (ok && !key[0]) settings_set_torbox_key("");
        else if (ok && (ok = tb_check_key(key, err, sizeof(err))) != 0) settings_set_torbox_key(key);
        respond_result(fd, ok, err[0] ? err : "key is required");
        memset(key, 0, sizeof(key));
    } else if (!strcmp(rest, "/pick") && !strcmp(method, "POST")) {
        int *ids = calloc(TB_MAX_FILES, sizeof(int));
        if (!ids) {
            respond(fd, 500, "text/plain", NULL, "out of memory", 13);
            return;
        }
        int n = 0;
        const char *item;
        const char *p = json_get(body, "files");
        if (p && *p != '[') p = NULL;
        while (p && n < TB_MAX_FILES && (p = json_next(p, &item)) != NULL) ids[n++] = atoi(item);
        respond_result(fd, tb_pick((int)json_num(body, "id", 0), ids, n, err, sizeof(err)), err);
        free(ids);
    } else if (rest[0] == '/' && !strcmp(method, "DELETE")) {
        respond_result(fd, tb_remove(atoi(rest + 1)), "no such link");
    } else {
        respond(fd, 404, "text/plain", NULL, "not found", 9);
    }
}

/* Reads the request: head, then a body of Content-Length bytes. Returns the head length or 0. */
static size_t read_request(int fd, char *head, char **body)
{
    size_t n = 0;
    char *end = NULL;
    struct pollfd p = { fd, POLLIN, 0 };
    *body = NULL;
    while (n < HEAD_MAX - 1 && poll(&p, 1, 1500) > 0) {
        ssize_t r = read(fd, head + n, HEAD_MAX - 1 - n);
        if (r <= 0) break;
        n += (size_t)r;
        head[n] = 0;
        if ((end = strstr(head, "\r\n\r\n")) != NULL) break;
    }
    if (!end) return 0;
    size_t head_len = (size_t)(end - head) + 4, have = n - head_len, len = 0;
    for (char *h = head; h < end; h = strstr(h, "\r\n") + 2)
        if (!strncasecmp(h, "Content-Length:", 15)) {
            len = (size_t)strtoul(h + 15, NULL, 10);
            break;
        }
    if (len > BODY_MAX) len = BODY_MAX;
    *body = malloc(len + 1);
    if (!*body) return 0;
    if (have > len) have = len;
    memcpy(*body, head + head_len, have);
    while (have < len && poll(&p, 1, 1500) > 0) {
        ssize_t r = read(fd, *body + have, len - have);
        if (r <= 0) break;
        have += (size_t)r;
    }
    (*body)[have] = 0;
    head[head_len] = 0;
    return head_len;
}

/* The API can delete files, so only our own page may call it. A request another site's page makes
 * carries that site's Origin. The host must be an address or localhost, so that a name pointed at
 * the console (DNS rebinding) is not taken for our page. */
static int from_our_page(const char *head)
{
    char host[128], origin[160], ours[160];
    size_t len = strlen(head);
    if (!http_header(head, len, "Host", host, sizeof(host)) || !host[0]) return 0;
    if (host[strspn(host, "0123456789.:")] != 0 && strcmp(host, "localhost") != 0 &&
        strncmp(host, "localhost:", 10) != 0)
        return 0;
    if (!http_header(head, len, "Origin", origin, sizeof(origin))) return 1;
    snprintf(ours, sizeof(ours), "http://%s", host);
    return strcasecmp(origin, ours) == 0;
}

static void api_smb(int fd, const char *method, const char *rest, const char *body)
{
    char err[192] = "", url[512] = "", user[128] = "", pass[128] = "", label[64] = "";
    if (!rest[0] && !strcmp(method, "POST")) {
        int ok = json_str(body, "url", url, sizeof(url));
        json_str(body, "user", user, sizeof(user));
        json_str(body, "pass", pass, sizeof(pass));
        json_str(body, "label", label, sizeof(label));
        int id = 0;
        if (ok && smb_probe(url, user, pass, err, sizeof(err)))
            id = settings_smb_add(url, user, pass, label, err, sizeof(err));
        memset(pass, 0, sizeof(pass));
        if (id > 0) {
            jb_t b;
            jb_init(&b);
            jb_printf(&b, "{\"ok\":true,\"id\":%d}", id);
            respond_json(fd, 200, &b);
            jb_free(&b);
        } else {
            respond_result(fd, 0, err[0] ? err : "url is required");
        }
    } else if (rest[0] == '/' && !strcmp(method, "DELETE")) {
        respond_result(fd, settings_smb_remove(atoi(rest + 1)), "no such SMB share");
    } else {
        respond(fd, 404, "text/plain", NULL, "not found", 9);
    }
}

static void stream_smb_pkg(int fd, const char *method, const char *head, const char *target)
{
    struct sockaddr_in peer;
    socklen_t plen = sizeof(peer);
    if (getpeername(fd, (struct sockaddr *)&peer, &plen) != 0 || peer.sin_family != AF_INET ||
        ntohl(peer.sin_addr.s_addr) != INADDR_LOOPBACK) {
        respond(fd, 403, "text/plain", NULL, "loopback only", 13);
        return;
    }
    if (strcmp(method, "GET") != 0 && strcmp(method, "HEAD") != 0) {
        respond(fd, 405, "text/plain", NULL, "method not allowed", 18);
        return;
    }
    int id = 0;
    char tok[48] = "", path[FS_PATH_MAX];
    if (sscanf(target, "/internal/pkg/%d/%47[^.].pkg", &id, tok) != 2 || !pkg_stream_path(id, tok, path, sizeof(path))) {
        respond(fd, 404, "text/plain", NULL, "not found", 9);
        return;
    }
    smb_stat_t st;
    if (!smb_stat(path, &st) || st.dir || st.size <= 0) {
        respond(fd, 404, "text/plain", NULL, "file gone", 9);
        return;
    }
    long long start = 0, end = st.size - 1;
    int partial = 0;
    char rng[128];
    if (http_header(head, strlen(head), "Range", rng, sizeof(rng)) && !strncasecmp(rng, "bytes=", 6)) {
        char *dash = NULL;
        start = strtoll(rng + 6, &dash, 10);
        if (dash && *dash == '-' && dash[1] >= '0' && dash[1] <= '9') end = strtoll(dash + 1, NULL, 10);
        if (start < 0 || start >= st.size || end < start) {
            respond(fd, 416, "text/plain", NULL, "range not satisfiable", 21);
            return;
        }
        if (end >= st.size) end = st.size - 1;
        partial = 1;
    }
    long long clen = end - start + 1;
    char hdr[512];
    int hn = snprintf(hdr, sizeof(hdr),
                      "HTTP/1.1 %s\r\nContent-Type: application/octet-stream\r\nAccept-Ranges: bytes\r\n"
                      "%s%sContent-Length: %lld\r\nConnection: close\r\n\r\n",
                      partial ? "206 Partial Content" : "200 OK",
                      partial ? "Content-Range: bytes " : "",
                      partial ? (snprintf(rng, sizeof(rng), "%lld-%lld/%lld\r\n", start, end, st.size), rng) : "",
                      clen);
    if (hn <= 0 || !write_all(fd, hdr, (size_t)hn) || !strcmp(method, "HEAD")) return;
    smb_file_t *sf = smb_open_read(path, NULL, 0);
    char *buf = sf ? malloc(FILE_CHUNK) : NULL;
    if (sf && buf) {
        long long pos = start;
        while (pos <= end) {
            size_t want = (size_t)(end - pos + 1);
            if (want > FILE_CHUNK) want = FILE_CHUNK;
            long long r = smb_pread(sf, buf, want, pos);
            if (r <= 0 || !write_all(fd, buf, (size_t)r)) break;
            pos += r;
        }
    }
    free(buf);
    if (sf) smb_close(sf);
}

static void handle(int fd)
{
    char *head = malloc(HEAD_MAX), *body = NULL;
    if (!head || !read_request(fd, head, &body)) {
        free(head);
        free(body);
        return;
    }
    char method[8], target[2048];
    if (sscanf(head, "%7s %2047s", method, target) != 2) {
        respond(fd, 400, "text/plain", NULL, "bad request", 11);
        free(head);
        free(body);
        return;
    }
    char none[1] = "";
    char *query = strchr(target, '?');
    if (query) *query++ = 0;
    else query = none;
    if (strcmp(method, "GET") != 0) log_line("web: %s %s", method, target);

    if (!strncmp(target, "/internal/pkg/", 14)) {
        stream_smb_pkg(fd, method, head, target);
    } else if (!strncmp(target, "/api/", 5) && !from_our_page(head)) {
        log_line("web: %s %s refused: not from our page", method, target);
        respond(fd, 403, "text/plain", NULL, "only the page itself may use the API", 36);
    } else if (!strcmp(target, "/") || !strcmp(target, "/index.html")) {
        respond(fd, 200, "text/html; charset=utf-8", NULL, HTML_INDEX, HTML_INDEX_LEN);
    } else if (!strcmp(target, "/ping")) {
        respond(fd, 200, "text/plain", "Access-Control-Allow-Origin: *\r\n", "ps5dm-ok", 8);
    } else if (!strcmp(target, "/api/state")) {
        send_state(fd, head);
    } else if (!strcmp(target, "/api/log")) {
        send_log(fd, query);
    } else if (!strncmp(target, "/api/downloads", 14) && (target[14] == 0 || target[14] == '/')) {
        api_downloads(fd, method, target[14] ? target + 15 : "", body);
    } else if (!strcmp(target, "/api/history") && !strcmp(method, "DELETE")) {
        char mode[16] = "";
        query_get(query, "mode", mode, sizeof(mode));
        history_clear(!strcmp(mode, "missing"));
        respond_result(fd, 1, NULL);
    } else if (!strcmp(target, "/api/history") && !strcmp(method, "GET")) {
        jb_t b;
        jb_init(&b);
        history_json(&b);
        respond_json(fd, 200, &b);
        jb_free(&b);
    } else if (!strncmp(target, "/api/history/", 13) && !strcmp(method, "DELETE")) {
        respond_result(fd, history_remove(atoi(target + 13)), "no such record");
    } else if (!strcmp(target, "/api/extractions") && !strcmp(method, "DELETE")) {
        char mode[16] = "";
        query_get(query, "mode", mode, sizeof(mode));
        exhist_clear(!strcmp(mode, "missing"));
        respond_result(fd, 1, NULL);
    } else if (!strcmp(target, "/api/extractions") && !strcmp(method, "GET")) {
        jb_t b;
        jb_init(&b);
        exhist_json(&b);
        respond_json(fd, 200, &b);
        jb_free(&b);
    } else if (!strncmp(target, "/api/extractions/", 17) && !strcmp(method, "DELETE")) {
        respond_result(fd, exhist_remove(atoi(target + 17)), "no such record");
    } else if (!strncmp(target, "/api/pkg", 8) && (target[8] == 0 || target[8] == '/')) {
        api_pkg(fd, method, target[8] ? target + 9 : "", body);
    } else if (!strncmp(target, "/api/catch", 10) && !strcmp(method, "POST")) {
        api_catch(fd, target + 10, body);
    } else if (!strncmp(target, "/api/torbox", 11) && (target[11] == 0 || target[11] == '/')) {
        api_torbox(fd, method, target + 11, body);
    } else if (!strncmp(target, "/api/fs/", 8)) {
        api_fs(fd, method, target + 8, query, body);
    } else if (!strncmp(target, "/api/smb", 8) && (target[8] == 0 || target[8] == '/')) {
        api_smb(fd, method, target[8] ? target + 9 : "", body);
    } else if (!strcmp(target, "/api/settings") && !strcmp(method, "POST")) {
        int has_limit = json_get(body, "limit") != NULL;
        int has_conc = json_get(body, "concurrent") != NULL;
        if (has_limit) settings_set_limit(json_num(body, "limit", 0));
        if (has_conc) settings_set_concurrent((int)json_num(body, "concurrent", 1));
        respond_result(fd, has_limit || has_conc, "limit or concurrent is required");
    } else if (!strcmp(target, "/api/favorites") && !strcmp(method, "POST")) {
        char path[FS_PATH_MAX], err[192] = "";
        int ok = json_str(body, "path", path, sizeof(path)) && settings_favorite(path, json_bool(body, "on", 1), err, sizeof(err));
        respond_result(fd, ok, err[0] ? err : "path is required");
    } else if (!strcmp(target, "/api/exit") && !strcmp(method, "POST")) {
        __atomic_store_n(&g_web.exit_asked, 1, __ATOMIC_RELAXED);
        respond_result(fd, 1, NULL);
    } else {
        respond(fd, 404, "text/plain", NULL, "not found", 9);
    }
    free(head);
    free(body);
}

static int open_listener(int quiet)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)g_web.port);
    sin.sin_addr.s_addr = htonl(INADDR_ANY);
    int bound = 0;
    for (int tries = 0; tries < 20 && !bound; tries++) {
        bound = bind(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0;
        if (!bound) usleep(250000);  /* a copy being replaced still holds the port */
    }
    if (!bound || listen(fd, 16) != 0) {
        if (!quiet) log_line("web: cannot listen on port %d (%s)", g_web.port, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static void *worker_main(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_web.q_lock);
        while (g_web.running && g_web.q_count == 0) pthread_cond_wait(&g_web.q_cond, &g_web.q_lock);
        if (!g_web.running && g_web.q_count == 0) {
            pthread_mutex_unlock(&g_web.q_lock);
            break;
        }
        int c = g_web.q[g_web.q_head];
        g_web.q_head = (g_web.q_head + 1) % WEB_QUEUE;
        g_web.q_count--;
        pthread_mutex_unlock(&g_web.q_lock);
        handle(c);
        close(c);
    }
    return NULL;
}

static void enqueue_client(int c)
{
    pthread_mutex_lock(&g_web.q_lock);
    if (g_web.q_count < WEB_QUEUE) {
        g_web.q[g_web.q_tail] = c;
        g_web.q_tail = (g_web.q_tail + 1) % WEB_QUEUE;
        g_web.q_count++;
        pthread_cond_signal(&g_web.q_cond);
        pthread_mutex_unlock(&g_web.q_lock);
    } else {
        pthread_mutex_unlock(&g_web.q_lock);
        close(c);
    }
}

static void *server(void *arg)
{
    (void)arg;
    while (g_web.running) {
        struct pollfd p = { g_web.fd, POLLIN, 0 };
        int r = poll(&p, 1, 500);
        if (r == 0) continue;
        int c = r > 0 ? accept(g_web.fd, NULL, NULL) : -1;
        if (c < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            /* Rest mode closes the payload's sockets: OmniPad's dashboard stayed refused after the
             * console woke until the socket was opened again (PS5, 27 Oct) */
            log_line("web: listening socket lost (%s), reopening", strerror(errno));
            close(g_web.fd);
            g_web.fd = -1;
            while (g_web.running && g_web.fd < 0) {
                sleep_ms(1000);
                g_web.fd = open_listener(1);
            }
            if (g_web.fd >= 0) log_line("web: listening again on port %d", g_web.port);
            continue;
        }
        if (g_web.nworkers > 0) {
            enqueue_client(c);
        } else {
            handle(c);
            close(c);
        }
    }
    return NULL;
}

int web_init(int port, const char *log_path)
{
    g_web.port = port;
    snprintf(g_web.log_path, sizeof(g_web.log_path), "%s", log_path);
    g_web.fd = open_listener(0);
    if (g_web.fd < 0) return 0;
    g_web.started = now_ms();
    g_web.running = 1;
    static const char *const k_worker_names[WEB_WORKERS] = { "web1", "web2", "web3", "web4", "web5", "web6" };
    g_web.nworkers = 0;
    for (int i = 0; i < WEB_WORKERS; i++) {
        if (thread_start(&g_web.workers[g_web.nworkers], worker_main, NULL, k_worker_names[i])) g_web.nworkers++;
    }
    if (!thread_start(&g_web.thread, server, NULL, "web")) {
        g_web.running = 0;
        pthread_mutex_lock(&g_web.q_lock);
        pthread_cond_broadcast(&g_web.q_cond);
        pthread_mutex_unlock(&g_web.q_lock);
        for (int i = 0; i < g_web.nworkers; i++) pthread_join(g_web.workers[i], NULL);
        g_web.nworkers = 0;
        close(g_web.fd);
        return 0;
    }
    log_line("web: page on port %d (%d worker(s))", port, g_web.nworkers);
    return 1;
}

int web_exit_requested(void)
{
    return __atomic_load_n(&g_web.exit_asked, __ATOMIC_RELAXED);
}

void web_cleanup(void)
{
    if (!g_web.running) return;
    pthread_mutex_lock(&g_web.q_lock);
    g_web.running = 0;
    pthread_cond_broadcast(&g_web.q_cond);
    pthread_mutex_unlock(&g_web.q_lock);
    pthread_join(g_web.thread, NULL);
    for (int i = 0; i < g_web.nworkers; i++) pthread_join(g_web.workers[i], NULL);
    g_web.nworkers = 0;
    while (g_web.q_count > 0) {
        close(g_web.q[g_web.q_head]);
        g_web.q_head = (g_web.q_head + 1) % WEB_QUEUE;
        g_web.q_count--;
    }
    if (g_web.fd >= 0) close(g_web.fd);
    g_web.fd = -1;
}
