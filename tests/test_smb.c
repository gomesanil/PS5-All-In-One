#include "fs.h"
#include "json.h"
#include "log.h"
#include "settings.h"
#include "smb.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static int g_checks, g_failures;

static void check(int ok, const char *what)
{
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("FAIL: %s\n", what);
    }
}

static void test_smb_parse_url_normalizes_and_rejects_traversal(void)
{
    /* arrange */
    char host[128], share[128], rel[512];

    /* act + assert */
    check(smb_parse_url("smb://192.168.18.157/GAMES/", host, sizeof(host), share, sizeof(share), rel, sizeof(rel)) &&
          !strcmp(host, "192.168.18.157") && !strcmp(share, "GAMES") && !rel[0],
          "share root parses cleanly");
    check(smb_parse_url("smb://NAS.LOCAL/GAMES//PS5/sub/", host, sizeof(host), share, sizeof(share), rel, sizeof(rel)) &&
          !strcmp(host, "nas.local") && !strcmp(share, "GAMES") && !strcmp(rel, "PS5/sub"),
          "subpath normalizes host case and slashes");
    check(!smb_parse_url("smb://192.168.18.157/GAMES/../secret", host, sizeof(host), share, sizeof(share), rel, sizeof(rel)),
          "dotdot traversal is rejected");
    check(!smb_parse_url("smb://user:pass@192.168.18.157/GAMES", host, sizeof(host), share, sizeof(share), rel, sizeof(rel)),
          "embedded credentials in URL are rejected");
    check(!smb_parse_url("smb://192.168.18.157/", host, sizeof(host), share, sizeof(share), rel, sizeof(rel)),
          "missing share name is rejected");
    check(!smb_parse_url("/data/games", host, sizeof(host), share, sizeof(share), rel, sizeof(rel)),
          "local path is not an SMB URL");
}

static void test_smb_settings_and_resolve_enforces_allowed_shares(const char *dir)
{
    /* arrange */
    char err[192] = "", out[512], user[128], pass[128];
    settings_init(dir);

    /* act */
    int id = settings_smb_add("smb://192.168.18.157/GAMES/PS5/", "nilson", "s3cr3t", "NAS", err, sizeof(err));
    jb_t b;
    jb_init(&b);
    jb_printf(&b, "{");
    settings_json(&b);
    jb_printf(&b, "}");

    /* assert */
    check(id > 0, "settings_smb_add saves valid share");
    check(strstr(b.buf, "smb://192.168.18.157/GAMES/PS5") && strstr(b.buf, "\"has_pass\":true") && !strstr(b.buf, "s3cr3t"),
          "settings_json exposes share without leaking password");
    check(smb_resolve_path("smb://192.168.18.157/GAMES/PS5/game.pkg", out, sizeof(out)) &&
          !strcmp(out, "smb://192.168.18.157/GAMES/PS5/game.pkg"),
          "path inside configured share resolves");
    check(!smb_resolve_path("smb://192.168.18.157/GAMES/other.pkg", out, sizeof(out)),
          "path outside configured subfolder is refused");
    check(!smb_resolve_path("smb://192.168.18.99/GAMES/game.pkg", out, sizeof(out)),
          "unconfigured SMB host is refused");
    check(settings_smb_creds("192.168.18.157", "GAMES", user, sizeof(user), pass, sizeof(pass)) &&
          !strcmp(user, "nilson") && !strcmp(pass, "s3cr3t"),
          "settings_smb_creds returns saved credentials");
    check(fs_is_root("smb://192.168.18.157/GAMES/PS5"), "configured share is recognized as a root");
    check(settings_smb_remove(id) && !smb_resolve_path("smb://192.168.18.157/GAMES/PS5/game.pkg", out, sizeof(out)),
          "removed share is no longer allowed");

    jb_free(&b);
}

int main(void)
{
    char tmpl[] = "/tmp/ps5dm_smb_XXXXXX";
    if (!mkdtemp(tmpl)) return 1;

    test_smb_parse_url_normalizes_and_rejects_traversal();
    test_smb_settings_and_resolve_enforces_allowed_shares(tmpl);

    char cmd[300];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmpl);
    if (system(cmd) != 0) printf("cleanup failed\n");
    printf("test_smb: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
