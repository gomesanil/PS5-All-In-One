/* Extracts every archive listed in <folder>/list.txt. Each line:
 * <file> <password or -> <expected: ok, or an error code> <max free-space check ignored>
 * A good one must give the same files as <folder>/plain. */

#include "extract.h"
#include "fs.h"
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

/* Runs one extraction and returns "ok" or its error code; *err gets the message */
static void extract(const char *path, const char *to, const char *pw, int sub, int del, char *code, char *err)
{
    char state[16] = "";
    err[0] = 0;
    strcpy(code, "start");
    if (!extract_start(path, to, pw, sub, del, err, 190)) return;
    for (int i = 0; i < 6000; i++) {
        jb_t b;
        jb_init(&b);
        jb_printf(&b, "{");
        fs_job_json(&b);
        jb_printf(&b, "}");
        const char *j = json_get(b.buf, "job");
        json_str(j, "state", state, sizeof(state));
        json_str(j, "code", code, 24);
        json_str(j, "error", err, 190);
        jb_free(&b);
        if (strcmp(state, "running")) break;
        sleep_ms(10);
    }
    if (!strcmp(state, "done")) strcpy(code, "ok");
}

static int run(const char *cmd)
{
    return system(cmd) == 0;
}

static void test_extract_list_each_archive_gives_expected(const char *dir, const char *tmp)
{
    char list[600], line[600], cmd[2000], path[700], out[700], code[32], err[200], what[900];
    snprintf(list, sizeof(list), "%s/list.txt", dir);
    FILE *f = fopen(list, "r");
    check(f != NULL, "the list of test archives is there");
    while (f && fgets(line, sizeof(line), f)) {
        char file[300], pw[200], want[40], inner[100] = "";
        if (line[0] == '#' || sscanf(line, "%299s %199s %39s %99s", file, pw, want, inner) < 3) continue;
        /* arrange */
        snprintf(path, sizeof(path), "%s/%s", dir, file);
        snprintf(out, sizeof(out), "%s/out", tmp);
        snprintf(cmd, sizeof(cmd), "rm -rf '%s' && mkdir '%s'", out, out);
        run(cmd);
        /* act */
        extract(path, out, strcmp(pw, "-") ? pw : "", 1, 0, code, err);
        /* assert */
        snprintf(what, sizeof(what), "%s password=%s: wanted %s, got %s (%s)", file, pw, want, code, err);
        check(!strcmp(code, want), what);
        if (!strcmp(code, "ok") && strcmp(inner, "-")) {
            snprintf(cmd, sizeof(cmd), "diff -rq '%s/plain' \"$(dirname \"$(find '%s' -name big.bin | head -1)\")\" > /dev/null", dir, out);
            snprintf(what, sizeof(what), "%s: files are the same", file);
            check(run(cmd), what);
        }
        snprintf(cmd, sizeof(cmd), "test -z \"$(find '%s' -name '*.extracting')\"", out);
        snprintf(what, sizeof(what), "%s: nothing half done is left", file);
        check(run(cmd), what);
        if (strcmp(code, "ok")) {
            snprintf(cmd, sizeof(cmd), "test -z \"$(ls -A '%s')\"", out);
            check(run(cmd), "a failed extraction leaves nothing");
        }
    }
    if (f) fclose(f);
}

static void test_extract_without_subfolder_fills_the_folder(const char *dir, const char *tmp)
{
    /* arrange */
    char cmd[2600], path[700], out[700], code[32], err[200], what[300];
    static const char *const files[] = { "r5-vol-p.part01.rar", "z.7z", "k.zip", "t.tar.gz" };
    snprintf(out, sizeof(out), "%s/out", tmp);
    for (int i = 0; i < 4; i++) {
        snprintf(path, sizeof(path), "%s/%s", dir, files[i]);
        snprintf(cmd, sizeof(cmd), "rm -rf '%s' && mkdir '%s' && echo mine > '%s/mine.txt'", out, out, out);
        run(cmd);
        /* act */
        extract(path, out, i == 0 ? "Senha123" : "", 0, 0, code, err);
        /* assert */
        snprintf(cmd, sizeof(cmd), "grep -q mine '%s/mine.txt' && rm '%s/mine.txt' && diff -rq '%s/plain' '%s' > /dev/null", out, out, dir, out);
        snprintf(what, sizeof(what), "%s without a new folder: %s (%s)", files[i], code, err);
        check(!strcmp(code, "ok") && run(cmd), what);
    }
    /* what exists is never replaced: the second time, every name is taken */
    snprintf(cmd, sizeof(cmd), "rm -rf '%s' && mkdir -p '%s/sub' && echo mine > '%s/text.txt'", out, out, out);
    run(cmd);
    for (int i = 0; i < 4; i++) {
        snprintf(path, sizeof(path), "%s/%s", dir, files[i]);
        extract(path, out, i == 0 ? "Senha123" : "", 0, 0, code, err);
        snprintf(cmd, sizeof(cmd), "grep -q mine '%s/text.txt' && test \"$(ls -A '%s' | wc -l)\" = 2 && test -z \"$(ls -A '%s/sub')\"", out, out, out);
        snprintf(what, sizeof(what), "%s over existing files is refused: %s (%s)", files[i], code, err);
        check(!strcmp(code, "exists") && run(cmd), what);
    }
}

static void test_extract_delete_after_only_when_complete(const char *dir, const char *tmp)
{
    /* arrange */
    char cmd[2600], path[700], out[700], code[32], err[200];
    snprintf(out, sizeof(out), "%s/out", tmp);
    snprintf(cmd, sizeof(cmd), "rm -rf '%s' && mkdir '%s' && cp '%s'/r5-vol.part*.rar '%s'/bad-t.tar.gz '%s'", out, out, dir, dir, out);
    run(cmd);
    /* act + assert: all parts go when it worked */
    snprintf(path, sizeof(path), "%s/r5-vol.part01.rar", out);
    extract(path, out, "", 1, 1, code, err);
    snprintf(cmd, sizeof(cmd), "test -z \"$(find '%s' -name '*.rar')\" && diff -rq '%s/plain' '%s/r5-vol' > /dev/null", out, dir, out);
    check(!strcmp(code, "ok") && run(cmd), "the parts are deleted after a complete extraction");
    /* a damaged one stays */
    snprintf(path, sizeof(path), "%s/bad-t.tar.gz", out);
    extract(path, out, "", 1, 1, code, err);
    check(!strcmp(code, "damaged") && access(path, F_OK) == 0, "a damaged archive is not deleted");
}

static void test_extract_cancel_leaves_nothing(const char *dir, const char *tmp)
{
    /* arrange */
    char cmd[2600], path[700], out[700], err[200] = "", state[16] = "";
    static const char *const files[] = { "r5.rar", "t.tar.xz" };
    snprintf(out, sizeof(out), "%s/out", tmp);
    for (int i = 0; i < 2; i++) {
        snprintf(cmd, sizeof(cmd), "rm -rf '%s' && mkdir '%s'", out, out);
        run(cmd);
        snprintf(path, sizeof(path), "%s/%s", dir, files[i]);
        /* act */
        check(extract_start(path, out, "", 1, 1, err, sizeof(err)), "extraction to cancel starts");
        fs_job_cancel();
        for (int k = 0; k < 1000; k++) {
            jb_t b;
            jb_init(&b);
            jb_printf(&b, "{");
            fs_job_json(&b);
            jb_printf(&b, "}");
            json_str(json_get(b.buf, "job"), "state", state, sizeof(state));
            jb_free(&b);
            if (strcmp(state, "running")) break;
            sleep_ms(10);
        }
        /* assert */
        snprintf(cmd, sizeof(cmd), "test -z \"$(ls -A '%s')\"", out);
        check(!strcmp(state, "cancelled") && run(cmd) && access(path, F_OK) == 0, "a cancelled extraction leaves nothing and keeps the archive");
    }
}

static void test_extract_list_and_selective_extract(const char *dir, const char *tmp)
{
    /* arrange */
    char path[700], out[700], cmd[2000], err[200] = "", code[32] = "";
    jb_t b;
    snprintf(path, sizeof(path), "%s/r5.rar", dir);
    snprintf(out, sizeof(out), "%s/sel", tmp);
    snprintf(cmd, sizeof(cmd), "rm -rf '%s' && mkdir -p '%s'", out, out);
    run(cmd);

    /* act */
    jb_init(&b);
    int listed = extract_list(path, "", &b, code, sizeof(code), err, sizeof(err));
    const char *first_sep = listed ? strstr(b.buf, "\"name\":\"") : NULL;
    char picked[256] = "";
    if (first_sep) {
        first_sep += 8;
        const char *q = strchr(first_sep, '"');
        if (q && (size_t)(q - first_sep) < sizeof(picked)) {
            memcpy(picked, first_sep, (size_t)(q - first_sep));
            picked[q - first_sep] = 0;
        }
    }
    const char *only[1] = { picked };
    int started = picked[0] && extract_start_only(path, out, "", 0, 0, only, 1, err, sizeof(err));
    char state[16] = "";
    for (int i = 0; started && i < 2000; i++) {
        jb_t jb;
        jb_init(&jb);
        jb_printf(&jb, "{");
        fs_job_json(&jb);
        jb_printf(&jb, "}");
        json_str(json_get(jb.buf, "job"), "state", state, sizeof(state));
        jb_free(&jb);
        if (strcmp(state, "running")) break;
        sleep_ms(10);
    }
    char target[1024];
    snprintf(target, sizeof(target), "%s/%s", out, picked);

    /* assert */
    check(listed && picked[0] && strstr(b.buf, "\"entries\":[") != NULL, "extract_list returns archive entries");
    check(started && !strcmp(state, "done") && access(target, F_OK) == 0, "selective extract extracts chosen entry");
    jb_free(&b);
}

int main(int argc, char **argv)
{
    char tmp[] = "/tmp/ps5dm_ex_XXXXXX", dir[600];
    if (argc < 2 || !mkdtemp(tmp) || !realpath(argv[1], dir)) return 1;
    const char *roots[] = { dir, tmp };
    fs_set_roots(roots, 2);
    test_extract_list_each_archive_gives_expected(dir, tmp);
    test_extract_without_subfolder_fills_the_folder(dir, tmp);
    test_extract_delete_after_only_when_complete(dir, tmp);
    test_extract_cancel_leaves_nothing(dir, tmp);
    test_extract_list_and_selective_extract(dir, tmp);
    fs_stop();
    printf("test_extract: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
