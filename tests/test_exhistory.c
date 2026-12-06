#include "exhistory.h"
#include "json.h"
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
    exhist_json(&b);
    jb_printf(&b, "}");
    int ok = strstr(b.buf, needle) != NULL;
    jb_free(&b);
    return ok;
}

static void test_exhist_add_rev_and_persist(const char *dir, const char *files)
{
    /* arrange */
    char out1[400], out2[400], f1[450], f2[450], f3[450];
    static char pkgs1[2][EXHIST_NAME], pkgs2[1][EXHIST_NAME];
    snprintf(out1, sizeof(out1), "%s/out1", files);
    snprintf(out2, sizeof(out2), "%s/out2", files);
    mkdir(out1, 0777);
    mkdir(out2, 0777);
    snprintf(f1, sizeof(f1), "%s/a.pkg", out1);
    snprintf(f2, sizeof(f2), "%s/b.pkg", out1);
    snprintf(f3, sizeof(f3), "%s/c.pkg", out2);
    put(f1, "a");
    put(f2, "b");
    put(f3, "c");
    snprintf(pkgs1[0], sizeof(pkgs1[0]), "a.pkg");
    snprintf(pkgs1[1], sizeof(pkgs1[1]), "b.pkg");
    snprintf(pkgs2[0], sizeof(pkgs2[0]), "c.pkg");
    exhist_init(dir);
    unsigned long long r0 = exhist_rev();

    /* act */
    exhist_t e1 = { .archive = "arc1.rar", .out = out1, .state = "done", .code = "", .error = "", .pkg = pkgs1, .npkg = 2 };
    exhist_t e2 = { .archive = "arc2.zip", .out = out2, .state = "done", .code = "", .error = "", .pkg = pkgs2, .npkg = 1 };
    exhist_add(&e1);
    unsigned long long r1 = exhist_rev();
    exhist_add(&e2);
    unsigned long long r2 = exhist_rev();
    exhist_init(dir);

    /* assert */
    check(r1 > r0 && r2 > r1, "exhist_rev advances per extraction");
    check(json_has("arc1.rar") && json_has("a.pkg") && json_has("arc2.zip"), "extractions and pkg paths persist");
    exhist_clear(0);
}

static void test_exhist_clear_missing_and_path_changed(const char *dir, const char *files)
{
    /* arrange */
    char keep[400], gone[400], moved[400], fk[450], fg[450], pnew[450], cmd[500];
    static char pkeep[1][EXHIST_NAME], pgone[1][EXHIST_NAME];
    snprintf(keep, sizeof(keep), "%s/keep_out", files);
    snprintf(gone, sizeof(gone), "%s/gone_out", files);
    snprintf(moved, sizeof(moved), "%s/moved_out", files);
    mkdir(keep, 0777);
    mkdir(gone, 0777);
    snprintf(fk, sizeof(fk), "%s/game.pkg", keep);
    snprintf(fg, sizeof(fg), "%s/old.pkg", gone);
    put(fk, "g");
    put(fg, "o");
    snprintf(pkeep[0], sizeof(pkeep[0]), "game.pkg");
    snprintf(pgone[0], sizeof(pgone[0]), "old.pkg");
    exhist_init(dir);
    exhist_clear(0);
    exhist_t e1 = { .archive = "keep.7z", .out = keep, .state = "done", .code = "", .error = "", .pkg = pkeep, .npkg = 1 };
    exhist_t e2 = { .archive = "gone.7z", .out = gone, .state = "done", .code = "", .error = "", .pkg = pgone, .npkg = 1 };
    exhist_add(&e1);
    exhist_add(&e2);

    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", gone);
    if (system(cmd) != 0) printf("rmdir failed\n");
    unsigned long long r0 = exhist_rev();

    /* act */
    exhist_clear(1);
    unsigned long long r1 = exhist_rev();
    int kept = r1 > r0 && json_has("keep.7z") && !json_has("gone.7z");

    if (rename(keep, moved) != 0) printf("rename failed\n");
    exhist_path_changed(keep, moved);
    snprintf(pnew, sizeof(pnew), "%s/game.pkg", moved);
    int moved_ok = json_has(pnew) && json_has(moved);

    unlink(pnew);
    exhist_path_changed(pnew, NULL);
    int pkg_removed = !json_has(pnew);

    exhist_clear(0);
    int emptied = exhist_rev() > r1 && !json_has("keep.7z");

    /* assert */
    check(kept, "clear(1) removes only extractions whose folder disappeared");
    check(moved_ok && pkg_removed, "path_changed updates folder and removes deleted pkg");
    check(emptied, "clear(0) removes all extractions");
}

int main(void)
{
    char tmpl[] = "/tmp/ps5dm_exh_XXXXXX", dir[400], files[400];
    if (!mkdtemp(tmpl)) return 1;
    snprintf(dir, sizeof(dir), "%s/state", tmpl);
    snprintf(files, sizeof(files), "%s/files", tmpl);
    mkdir(dir, 0777);
    mkdir(files, 0777);

    test_exhist_add_rev_and_persist(dir, files);
    test_exhist_clear_missing_and_path_changed(dir, files);

    char cmd[500];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmpl);
    if (system(cmd) != 0) printf("cleanup failed\n");
    printf("test_exhistory: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
