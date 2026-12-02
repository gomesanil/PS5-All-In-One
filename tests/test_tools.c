/* Settings and the checksum job, on a temporary folder */
#include "fs.h"
#include "hash.h"
#include "json.h"
#include "log.h"
#include "settings.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static int g_checks, g_failures;
static char g_root[256];

static void check(int ok, const char *what)
{
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("FAIL: %s\n", what);
    }
}

static int settings_say(const char *text)
{
    jb_t b;
    jb_init(&b);
    settings_json(&b);
    int found = strstr(b.buf, text) != NULL;
    jb_free(&b);
    return found;
}

static void test_settings_survive_a_restart_and_follow_folders(void)
{
    /* arrange */
    char a[400], sub[500], moved[500], err[200], want[600];
    snprintf(a, sizeof(a), "%s/games", g_root);
    snprintf(sub, sizeof(sub), "%s/in", a);
    mkdir(a, 0777);
    mkdir(sub, 0777);
    settings_init(g_root);
    /* act */
    settings_set_limit(5 * 1024 * 1024);
    int ok = settings_favorite(a, 1, err, sizeof(err)) && settings_favorite(sub, 1, err, sizeof(err)) && settings_favorite(a, 1, err, sizeof(err));
    settings_init(g_root);
    /* assert */
    check(ok && settings_limit() == 5 * 1024 * 1024, "the limit survives a restart");
    snprintf(want, sizeof(want), "[\"%s\",\"%s\"]", a, sub);
    check(settings_say(want), "favourites survive a restart, each once");
    check(!settings_favorite("/etc", 1, err, sizeof(err)), "a folder outside the drives is refused");
    snprintf(moved, sizeof(moved), "%s/moved", g_root);
    settings_path_changed(a, moved);
    snprintf(want, sizeof(want), "[\"%s\",\"%s/in\"]", moved, moved);
    check(settings_say(want), "favourites follow a move");
    char near[500];
    snprintf(near, sizeof(near), "%s/mov", g_root);
    settings_path_changed(near, NULL);
    check(settings_say(want), "another folder whose name starts the same changes nothing");
    settings_path_changed(moved, NULL);
    check(settings_say("\"favorites\":[]"), "favourites of a deleted folder go");
    settings_set_limit(0);
    check(settings_limit() == 0, "the limit is taken off");
}

static void test_hash_known_file_gives_known_sums(void)
{
    /* arrange */
    char path[400], err[200] = "", state[16] = "", result[128] = "";
    snprintf(path, sizeof(path), "%s/abc.txt", g_root);
    FILE *f = fopen(path, "wb");
    fputs("abc", f);
    fclose(f);
    /* act */
    int ok = hash_start(path, err, sizeof(err));
    for (int i = 0; i < 500; i++) {
        jb_t b;
        jb_init(&b);
        jb_printf(&b, "{");
        fs_job_json(&b);
        jb_printf(&b, "}");
        json_str(json_get(b.buf, "job"), "state", state, sizeof(state));
        json_str(json_get(b.buf, "job"), "result", result, sizeof(result));
        jb_free(&b);
        if (strcmp(state, "running")) break;
        sleep_ms(10);
    }
    /* assert */
    check(ok && !strcmp(state, "done"), "the checksum job ends");
    check(!strcmp(result, "900150983cd24fb0d6963f7d28e17f72 ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"),
          "MD5 and SHA-256 of abc");
    check(!hash_start("/etc/passwd", err, sizeof(err)) && !hash_start(g_root, err, sizeof(err)), "files outside and folders are refused");
}

int main(void)
{
    char tmpl[] = "/tmp/ps5dm_tools_XXXXXX", logp[300], cmd[300];
    if (!mkdtemp(tmpl)) return 1;
    snprintf(g_root, sizeof(g_root), "%s", tmpl);
    snprintf(logp, sizeof(logp), "%s/log.txt", g_root);
    log_init(logp);
    const char *roots[] = { g_root };
    fs_set_roots(roots, 1);
    test_settings_survive_a_restart_and_follow_folders();
    test_hash_known_file_gives_known_sums();
    fs_stop();
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_root);
    if (system(cmd) != 0) printf("cleanup failed\n");
    printf("test_tools: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
