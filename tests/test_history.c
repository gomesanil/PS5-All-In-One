#include "history.h"
#include "json.h"
#include "log.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

static void put(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    if (f) {
        fputs(text, f);
        fclose(f);
    }
}

static int json_has(const char *needle)
{
    jb_t b;
    jb_init(&b);
    jb_printf(&b, "{");
    history_json(&b);
    jb_printf(&b, "}");
    int ok = strstr(b.buf, needle) != NULL;
    jb_free(&b);
    return ok;
}

static void test_history_add_rev_and_persist(const char *dir, const char *files)
{
    /* arrange */
    char p1[400], p2[400];
    snprintf(p1, sizeof(p1), "%s/one.bin", files);
    snprintf(p2, sizeof(p2), "%s/two.bin", files);
    put(p1, "abc");
    put(p2, "def");
    history_init(dir);
    unsigned long long r0 = history_rev();

    /* act */
    history_add(1, "one.bin", p1, 3, 1);
    unsigned long long r1 = history_rev();
    history_add(2, "two.bin", p2, 3, 1);
    unsigned long long r2 = history_rev();
    history_init(dir);

    /* assert */
    check(r1 > r0 && r2 > r1, "history_rev advances after each entry");
    check(json_has("\"name\":\"one.bin\"") && json_has("\"name\":\"two.bin\""), "history persists across init");
    history_clear(0);
}

static void test_history_clear_missing_and_all(const char *dir, const char *files)
{
    /* arrange */
    char keep[400], gone[400];
    snprintf(keep, sizeof(keep), "%s/keep.bin", files);
    snprintf(gone, sizeof(gone), "%s/gone.bin", files);
    put(keep, "123");
    put(gone, "456");
    history_init(dir);
    history_clear(0);
    history_add(10, "keep.bin", keep, 3, 1);
    history_add(11, "gone.bin", gone, 3, 1);
    unlink(gone);
    unsigned long long before = history_rev();

    /* act */
    history_clear(1);
    unsigned long long after_missing = history_rev();

    /* assert */
    check(after_missing > before && json_has("keep.bin") && !json_has("gone.bin"),
          "clear(1) removes only entries whose files are gone");

    /* act */
    history_clear(0);

    /* assert */
    check(history_rev() > after_missing && !json_has("keep.bin"), "clear(0) empties all entries");
}

static void test_history_path_changed_and_cap(const char *dir, const char *files)
{
    /* arrange */
    char src[400], dst[400], old_p[450], new_p[450];
    snprintf(src, sizeof(src), "%s/src", files);
    snprintf(dst, sizeof(dst), "%s/dst", files);
    mkdir(src, 0777);
    snprintf(old_p, sizeof(old_p), "%s/game.pkg", src);
    snprintf(new_p, sizeof(new_p), "%s/game.pkg", dst);
    put(old_p, "pkg");
    history_init(dir);
    history_clear(0);
    history_add(20, "game.pkg", old_p, 3, 1);

    /* act */
    history_path_changed(src, dst);
    int moved_ok = json_has(new_p) && !json_has(old_p);
    history_path_changed(dst, NULL);
    int deleted_ok = json_has("\"state\":\"deleted\"");

    for (int i = 0; i < 105; i++) {
        char name[64], path[460];
        snprintf(name, sizeof(name), "cap_%03d.bin", i);
        snprintf(path, sizeof(path), "%s/%s", files, name);
        history_add(100 + i, name, path, 10, 1);
    }

    /* assert */
    check(moved_ok && deleted_ok, "path_changed updates moved path and marks deleted path");
    check(json_has("cap_104.bin") && !json_has("cap_000.bin"), "history caps at 100 newest records");
    history_clear(0);
}

int main(void)
{
    char tmpl[] = "/tmp/ps5dm_hist_XXXXXX", dir[400], files[400];
    if (!mkdtemp(tmpl)) return 1;
    snprintf(dir, sizeof(dir), "%s/state", tmpl);
    snprintf(files, sizeof(files), "%s/files", tmpl);
    mkdir(dir, 0777);
    mkdir(files, 0777);

    test_history_add_rev_and_persist(dir, files);
    test_history_clear_missing_and_all(dir, files);
    test_history_path_changed_and_cap(dir, files);

    char cmd[500];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmpl);
    if (system(cmd) != 0) printf("cleanup failed\n");
    printf("test_history: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
