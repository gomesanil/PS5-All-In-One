#include "resolve.h"
#include "http.h"
#include "log.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* MediaFire's page is 317 KB and the button is near its end (2 Dec) */
#define PAGE_MAX_BYTES (2 * 1024 * 1024)

/* Splits url: its host in lower case without "www.", and where its path starts. Returns 0 for a
 * URL of another kind. */
static int split(const char *url, char *host, size_t n, const char **path)
{
    const char *s = !strncasecmp(url, "https://", 8) ? url + 8 : !strncasecmp(url, "http://", 7) ? url + 7 : NULL;
    if (!s) return 0;
    if (!strncasecmp(s, "www.", 4)) s += 4;
    size_t len = strcspn(s, "/?#");
    if (len == 0 || len >= n) return 0;
    for (size_t i = 0; i < len; i++) host[i] = (char)tolower((unsigned char)s[i]);
    host[len] = 0;
    *path = s + len;
    return 1;
}

static int ends_with(const char *s, const char *end)
{
    size_t a = strlen(s), b = strlen(end);
    return a >= b && !strcmp(s + a - b, end);
}

/* The id at p: letters, digits, '-' and '_' */
static int take_id(const char *p, char *out, size_t n)
{
    size_t k = 0;
    while (isalnum((unsigned char)p[k]) || p[k] == '-' || p[k] == '_') k++;
    if (k == 0 || k >= n) return 0;
    snprintf(out, n, "%.*s", (int)k, p);
    return 1;
}

/* The value of key in the query of path */
static int query_id(const char *path, const char *key, char *out, size_t n)
{
    size_t klen = strlen(key);
    const char *p = strchr(path, '?');
    while (p) {
        p++;
        if (!strncmp(p, key, klen) && p[klen] == '=') return take_id(p + klen + 1, out, n);
        p = strchr(p, '&');
    }
    return 0;
}

static int fits(int k, size_t n)
{
    return k > 0 && (size_t)k < n;
}

static int drive(const char *path, char *out, size_t n)
{
    char id[128], key[128] = "";
    const char *p;
    int found = 0;
    if (!strncmp(path, "/file/", 6) && (p = strstr(path, "/d/")) != NULL) found = take_id(p + 3, id, sizeof(id));
    else if (!strncmp(path, "/open", 5) || !strncmp(path, "/uc", 3)) found = query_id(path, "id", id, sizeof(id));
    if (!found) return 0;
    query_id(path, "resourcekey", key, sizeof(key));
    return fits(snprintf(out, n, "https://drive.usercontent.google.com/download?id=%s&export=download&confirm=t%s%s", id,
                         key[0] ? "&resourcekey=" : "", key), n);
}

/* The same link with dl=1, which sends the file and not the page */
static int dropbox(const char *url, const char *path, char *out, size_t n)
{
    if (strncmp(path, "/s/", 3) && strncmp(path, "/scl/", 5) && strncmp(path, "/sh/", 4)) return 0;
    size_t len = strcspn(url, "#"), base = strcspn(url, "?#"), o;
    if (base >= n) return 0;
    memcpy(out, url, base);
    o = base;
    char sep = '?';
    for (size_t i = base; i < len;) {
        const char *arg = url + i + 1;
        size_t k = strcspn(arg, "&#");
        if (k > 0 && strncmp(arg, "dl=", 3) && strncmp(arg, "raw=", 4)) {
            if (o + k + 1 >= n) return 0;
            out[o++] = sep;
            memcpy(out + o, arg, k);
            o += k;
            sep = '&';
        }
        i += k + 1;
    }
    return fits(snprintf(out + o, n - o, "%cdl=1", sep), n - o);
}

/* /owner/repo/blob/branch/file: /raw/ is GitHub's own link to the file, also for LFS */
static int github(const char *path, char *out, size_t n)
{
    const char *p = path[0] == '/' ? strchr(path + 1, '/') : NULL;
    if (p) p = strchr(p + 1, '/');
    if (!p || strncmp(p, "/blob/", 6)) return 0;
    return fits(snprintf(out, n, "https://github.com%.*s/raw/%.*s", (int)(p - path), path, (int)strcspn(p + 6, "?#"), p + 6), n);
}

static int gitlab(const char *path, char *out, size_t n)
{
    const char *p = strstr(path, "/-/blob/");
    if (!p || p == path) return 0;
    return fits(snprintf(out, n, "https://gitlab.com%.*s/-/raw/%.*s", (int)(p - path), path,
                         (int)strcspn(p + 8, "?#"), p + 8), n);
}

static int huggingface(const char *path, char *out, size_t n)
{
    const char *s = path;
    int need = !strncmp(s, "/datasets/", 10) || !strncmp(s, "/spaces/", 8) ? 3 : 2;
    for (int i = 0; i < need; i++) {
        if (*s != '/') return 0;
        s = strchr(s + 1, '/');
        if (!s) return 0;
    }
    if (strncmp(s, "/blob/", 6)) return 0;
    return fits(snprintf(out, n, "https://huggingface.co%.*s/resolve/%.*s", (int)(s - path), path,
                         (int)strcspn(s + 6, "?#"), s + 6), n);
}

int resolve_rewrite(const char *url, char *out, size_t n)
{
    char host[128], id[128];
    const char *path;
    if (!split(url, host, sizeof(host), &path)) return 0;
    if (!strcmp(host, "pixeldrain.com") && !strncmp(path, "/u/", 3) && take_id(path + 3, id, sizeof(id)))
        return fits(snprintf(out, n, "https://pixeldrain.com/api/file/%s?download", id), n);
    if (!strcmp(host, "drive.google.com") || !strcmp(host, "docs.google.com")) return drive(path, out, n);
    if (!strcmp(host, "dropbox.com")) return dropbox(url, path, out, n);
    if (!strcmp(host, "github.com")) return github(path, out, n);
    if (!strcmp(host, "gitlab.com")) return gitlab(path, out, n);
    if (!strcmp(host, "huggingface.co")) return huggingface(path, out, n);
    return 0;
}

/* Copies an attribute's value (s is after its opening quote), with &amp; as &. */
static int attr_value(const char *s, char *out, size_t n)
{
    size_t o = 0;
    for (; *s && *s != '"' && o + 1 < n; s++) {
        out[o++] = *s;
        if (!strncmp(s, "&amp;", 5)) s += 4;
    }
    out[o] = 0;
    return *s == '"' && o > 0;
}

static int b64_decode(const char *in, char *out, size_t n)
{
    static const char abc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    unsigned acc = 0, bits = 0;
    size_t o = 0;
    for (; *in && *in != '='; in++) {
        const char *c = strchr(abc, *in);
        if (!c || o + 1 >= n) return 0;
        acc = (acc << 6) | (unsigned)(c - abc);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[o++] = (char)((acc >> bits) & 0xFF);
        }
    }
    out[o] = 0;
    return o > 0;
}

/* Only a link to MediaFire itself is taken from its page */
static int mediafire_file(const char *link)
{
    char host[128];
    const char *path;
    for (const char *c = link; *c; c++)
        if ((unsigned char)*c <= ' ' || *c == 127) return 0;
    return split(link, host, sizeof(host), &path) && ends_with(host, ".mediafire.com") && path[0] == '/';
}

static int drive_host(const char *link)
{
    char host[128];
    const char *path;
    for (const char *c = link; *c; c++)
        if ((unsigned char)*c <= ' ' || *c == 127) return 0;
    if (!split(link, host, sizeof(host), &path) || path[0] != '/') return 0;
    return !strcmp(host, "drive.usercontent.google.com") || !strcmp(host, "drive.google.com") || !strcmp(host, "docs.google.com");
}

static int tag_attr(const char *tag, const char *end, const char *attr, char *out, size_t n)
{
    size_t alen = strlen(attr);
    for (const char *a = tag; a < end; a++) {
        if ((a == tag || isspace((unsigned char)a[-1])) && !strncasecmp(a, attr, alen) && a[alen] == '=' && a[alen + 1] == '"')
            return attr_value(a + alen + 2, out, n);
    }
    return 0;
}

int resolve_drive_page(const char *html, char *out, size_t n)
{
    const char *form = strstr(html, "id=\"download-form\"");
    if (form) {
        const char *tag = form, *end = strchr(form, '>');
        while (tag > html && *tag != '<') tag--;
        if (end && tag_attr(tag, end, "action", out, n) && drive_host(out)) {
            const char *fend = strstr(end, "</form>");
            size_t len = strlen(out);
            char sep = strchr(out, '?') ? '&' : '?';
            if (!fend) fend = html + strlen(html);
            int params = 0;
            for (const char *in = end + 1; in < fend && (in = strstr(in, "<input")) != NULL && in < fend; in += 6) {
                const char *iend = strchr(in, '>');
                char nm[64], val[256];
                if (!iend || iend > fend) break;
                if (tag_attr(in, iend, "name", nm, sizeof(nm)) && tag_attr(in, iend, "value", val, sizeof(val))) {
                    int k = snprintf(out + len, n - len, "%c%s=%s", sep, nm, val);
                    if (!fits(k, n - len)) return 0;
                    len += (size_t)k;
                    sep = '&';
                    params++;
                }
            }
            if (params > 0) return 1;
        }
    }
    const char *uc = strstr(html, "id=\"uc-download-link\"");
    if (uc) {
        const char *tag = uc, *end = strchr(uc, '>');
        char href[2048];
        while (tag > html && *tag != '<') tag--;
        if (end && tag_attr(tag, end, "href", href, sizeof(href))) {
            if (!strncmp(href, "/uc?", 4)) {
                return fits(snprintf(out, n, "https://drive.google.com%s", href), n);
            }
            if (drive_host(href) && (size_t)snprintf(out, n, "%s", href) < n) return 1;
        }
    }
    return 0;
}

int resolve_mediafire_page(const char *html, char *out, size_t n)
{
    for (const char *id = html; (id = strstr(id, "id=\"downloadButton\"")) != NULL; id++) {
        /* The tag it is in, as the attributes come in any order */
        const char *tag = id, *end = strchr(id, '>');
        while (tag > html && *tag != '<') tag--;
        if (!end) return 0;
        for (const char *a = tag; a < end; a++) {
            char code[4096];
            if (!strncmp(a, "href=\"", 6) && attr_value(a + 6, out, n) && mediafire_file(out)) return 1;
            if (!strncmp(a, "data-scrambled-url=\"", 20) && attr_value(a + 20, code, sizeof(code)) &&
                b64_decode(code, out, n) && mediafire_file(out))
                return 1;
        }
    }
    return 0;
}

static int fetch_page(const char *url, int insecure, const http_opts_t *opts, int (*parse)(const char *, char *, size_t),
                      const char *site, char *out, size_t n)
{
    http_info_t info;
    char *html = malloc(PAGE_MAX_BYTES + 1);
    http_conn_t *c = html ? http_get(url, -1, -1, insecure, opts, url, &info, NULL, 0) : NULL;
    size_t got = 0;
    int k, ok = 0;
    if (!c) {
        log_line("resolve: %s page did not come: %s", site, html ? info.error : "out of memory");
    } else if (info.page) {
        while (got < PAGE_MAX_BYTES && (k = http_read(c, html + got, PAGE_MAX_BYTES - got)) > 0) got += (size_t)k;
        html[got] = 0;
        ok = parse(html, out, n);
        if (!ok) log_line("resolve: no download link in %s page (%zu bytes)", site, got);
    }
    if (c) http_close(c);
    free(html);
    return ok;
}

int resolve_link(const char *url, int insecure, const http_opts_t *opts, char *out, size_t n)
{
    char host[128], to[128];
    const char *path, *rest;
    int ok;
    if (!split(url, host, sizeof(host), &path)) return 0;
    if (!strcmp(host, "mediafire.com") && (!strncmp(path, "/file/", 6) || !strncmp(path, "/file_premium/", 14) ||
                                           !strncmp(path, "/download/", 10) || !strncmp(path, "/?", 2)))
        ok = fetch_page(url, insecure, opts, resolve_mediafire_page, "MediaFire", out, n);
    else if (!strcmp(host, "drive.usercontent.google.com") && !strncmp(path, "/download", 9))
        ok = fetch_page(url, insecure, opts, resolve_drive_page, "Google Drive", out, n);
    else {
        ok = resolve_rewrite(url, out, n);
        if (ok && (!strcmp(host, "drive.google.com") || !strcmp(host, "docs.google.com"))) {
            char *confirmed = malloc(n);
            if (confirmed && fetch_page(out, insecure, opts, resolve_drive_page, "Google Drive", confirmed, n))
                snprintf(out, n, "%s", confirmed);
            free(confirmed);
        }
    }
    if (ok && split(out, to, sizeof(to), &rest)) log_line("resolve: a page of %s, the file is at %s", host, to);
    return ok;
}
