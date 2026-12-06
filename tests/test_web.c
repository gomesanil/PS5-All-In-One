#include "catch.h"
#include "dl.h"
#include "exhistory.h"
#include "fs.h"
#include "history.h"
#include "http.h"
#include "log.h"
#include "pkg.h"
#include "settings.h"
#include "web.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_checks, g_failures;

static void check(int ok, const char *what)
{
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("FAIL: %s\n", what);
    }
}

static int talk(int port, const char *req, char *out, size_t n)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { 0 };
    if (fd < 0) return -1;
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        close(fd);
        return -1;
    }
    size_t slen = strlen(req), sent = 0;
    while (sent < slen) {
        ssize_t w = send(fd, req + sent, slen - sent, 0);
        if (w <= 0) break;
        sent += (size_t)w;
    }
    size_t got = 0;
    while (got + 1 < n) {
        ssize_t r = recv(fd, out + got, n - 1 - got, 0);
        if (r <= 0) break;
        got += (size_t)r;
    }
    out[got] = 0;
    close(fd);
    return (int)got;
}

static int http_req(int port, const char *method, const char *path, const char *host, const char *origin,
                    const char *body, char *out, size_t n)
{
    char *req = malloc(4096);
    if (!req) return -1;
    size_t blen = body ? strlen(body) : 0;
    int k = snprintf(req, 4096,
                     "%s %s HTTP/1.1\r\n"
                     "Host: %s\r\n"
                     "%s%s%s"
                     "Content-Type: application/json\r\n"
                     "Content-Length: %zu\r\n"
                     "Connection: close\r\n\r\n%s",
                     method, path, host,
                     origin ? "Origin: " : "", origin ? origin : "", origin ? "\r\n" : "",
                     blen, body ? body : "");
    int r = (k > 0 && k < 4096) ? talk(port, req, out, n) : -1;
    free(req);
    return r;
}

static int status_of(const char *resp)
{
    int code = 0;
    sscanf(resp, "HTTP/%*d.%*d %d", &code);
    return code;
}

static const char *body_of(const char *resp)
{
    const char *p = strstr(resp, "\r\n\r\n");
    return p ? p + 4 : "";
}

static void test_web_index_state_and_security(int port, const char *root)
{
    /* arrange */
    char host[64], req[128], *resp = malloc(262144);
    snprintf(host, sizeof(host), "127.0.0.1:%d", port);

    /* act + assert */
    http_req(port, "GET", "/", host, NULL, NULL, resp, 262144);
    check(status_of(resp) == 200 && strstr(body_of(resp), "PS5 Download Manager"), "GET / returns dashboard");

    http_req(port, "GET", "/api/state", host, NULL, NULL, resp, 262144);
    const char *st = body_of(resp);
    check(status_of(resp) == 200 && strstr(st, "\"history_rev\":") && strstr(st, "\"exhist_rev\":"),
          "/api/state includes revision counters");

    http_req(port, "POST", "/api/settings", "evil.example", NULL, "{\"concurrent\":2}", resp, 262144);
    check(status_of(resp) == 403, "DNS rebinding Host mismatch is blocked");

    http_req(port, "POST", "/api/settings", host, "http://evil.example", "{\"concurrent\":2}", resp, 262144);
    check(status_of(resp) == 403, "cross-origin POST is blocked");

    http_req(port, "POST", "/api/settings", host, NULL, "{\"concurrent\":2}", resp, 262144);
    check(status_of(resp) == 200 && settings_concurrent() == 2, "valid POST /api/settings updates concurrent count");

    snprintf(req, sizeof(req), "/api/fs/list?path=%s", root);
    http_req(port, "GET", req, host, NULL, NULL, resp, 262144);
    check(status_of(resp) == 200 && strstr(body_of(resp), "\"entries\""), "GET /api/fs/list succeeds for allowed root");

    free(resp);
}

static void test_web_fs_download_and_routes(int port, const char *root)
{
    /* arrange */
    char host[64], fpath[400], qpath[500], body[128], *resp = malloc(65536);
    snprintf(host, sizeof(host), "127.0.0.1:%d", port);
    snprintf(fpath, sizeof(fpath), "%s/sample.txt", root);
    FILE *f = fopen(fpath, "wb");
    if (f) {
        fputs("hello-ps5-download", f);
        fclose(f);
    }

    /* act + assert */
    snprintf(qpath, sizeof(qpath), "/api/fs/download?path=%s", fpath);
    http_req(port, "GET", qpath, host, NULL, NULL, resp, 65536);
    check(status_of(resp) == 200 && strstr(resp, "filename=\"sample.txt\"") && !strcmp(body_of(resp), "hello-ps5-download"),
          "GET /api/fs/download streams allowed file");

    snprintf(qpath, sizeof(qpath), "/api/fs/download?path=%s/../etc/passwd", root);
    http_req(port, "GET", qpath, host, NULL, NULL, resp, 65536);
    check(status_of(resp) == 409, "GET /api/fs/download rejects path traversal");

    history_add(1, fpath, "sample.txt", 18, 1);
    http_req(port, "DELETE", "/api/history", host, NULL, NULL, resp, 65536);
    check(status_of(resp) == 200, "DELETE /api/history returns 200");

    http_req(port, "DELETE", "/api/extractions", host, NULL, NULL, resp, 65536);
    check(status_of(resp) == 200, "DELETE /api/extractions returns 200");

    snprintf(body, sizeof(body), "{\"path\":\"%s\"}", root);
    http_req(port, "POST", "/api/pkg/scan", host, NULL, body, resp, 65536);
    check(status_of(resp) == 200, "POST /api/pkg/scan accepts optional folder path");

    http_req(port, "GET", "/api/log", host, NULL, NULL, resp, 65536);
    check(status_of(resp) == 200 && strstr(resp, "X-Log-Offset:"), "GET /api/log returns X-Log-Offset");

    http_req(port, "POST", "/api/exit", host, NULL, "{}", resp, 65536);
    check(status_of(resp) == 200 && web_exit_requested(), "POST /api/exit sets web_exit_requested");

    free(resp);
}

int main(void)
{
    char tmpl[] = "/tmp/ps5dm_web_XXXXXX", state[400], dl_dir[400], logp[400];
    if (!mkdtemp(tmpl)) return 1;
    snprintf(state, sizeof(state), "%s/state", tmpl);
    snprintf(dl_dir, sizeof(dl_dir), "%s/files", tmpl);
    snprintf(logp, sizeof(logp), "%s/log.txt", state);
    mkdir(state, 0777);
    mkdir(dl_dir, 0777);

    log_init(logp);
    const char *roots[] = { dl_dir };
    fs_set_roots(roots, 1);
    history_init(state);
    exhist_init(state);
    settings_init(state);
    pkg_init(state);
    http_init();
    dl_init(state);

    int port = 18130;
    while (port < 18160 && !web_init(port, logp)) port++;
    check(port < 18160, "web_init started on test port");
    if (port < 18160) {
        test_web_index_state_and_security(port, dl_dir);
        test_web_fs_download_and_routes(port, dl_dir);
        web_cleanup();
    }

    catch_stop();
    dl_stop();
    pkg_stop();
    fs_stop();

    char cmd[500];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmpl);
    if (system(cmd) != 0) printf("cleanup failed\n");
    printf("test_web: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
