#include "fs.h"
#include "json.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_checks, g_failures;
static char g_root[256], g_out[256];

static void check(int ok, const char *what)
{
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("FAIL: %s\n", what);
    }
}

static void put(const char *rel, const char *text)
{
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", g_root, rel);
    FILE *f = fopen(p, "w");
    if (f) {
        fputs(text, f);
        fclose(f);
    }
}

static int there(const char *rel)
{
    char p[512];
    struct stat st;
    snprintf(p, sizeof(p), "%s/%s", g_root, rel);
    return stat(p, &st) == 0;
}

static const char *at(const char *rel)
{
    static char p[4][512];
    static int k;
    k = (k + 1) % 4;
    snprintf(p[k], sizeof(p[k]), "%s/%s", g_root, rel);
    return p[k];
}

/* Waits for the running job to end; returns its final state text */
static void wait_job(char *state, size_t n)
{
    for (int i = 0; i < 200; i++) {
        jb_t b;
        jb_init(&b);
        jb_printf(&b, "{");
        fs_job_json(&b);
        jb_printf(&b, "}");
        const char *job = json_get(b.buf, "job");
        json_str(job, "state", state, n);
        jb_free(&b);
        if (strcmp(state, "running") != 0) return;
        sleep_ms(20);
    }
}

static void test_fs_resolve_escapes_are_refused(void)
{
    /* arrange */
    char out[FS_PATH_MAX];
    mkdir(at("a"), 0777);
    symlink("/", at("a/escape"));
    /* act + assert */
    check(fs_resolve(at("a"), out, sizeof(out)), "folder inside the root accepted");
    check(!fs_resolve(at("a/../.."), out, sizeof(out)), ".. out of the root refused");
    check(!fs_resolve(at("a/escape"), out, sizeof(out)), "symlink out of the root refused");
    check(!fs_resolve(g_out, out, sizeof(out)), "folder outside every root refused");
    check(!fs_resolve_new(at("a/bad:name"), out, sizeof(out)), "exFAT-invalid name refused");
}

static void test_fs_mkdir_rename_create_and_rename(void)
{
    /* arrange */
    char err[192];
    /* act */
    int made = fs_mkdir(at("new"), err, sizeof(err));
    int again = fs_mkdir(at("new"), err, sizeof(err));
    int renamed = fs_rename(at("new"), "renamed", err, sizeof(err));
    int root_renamed = fs_rename(g_root, "x", err, sizeof(err));
    /* assert */
    check(made && !again, "mkdir once");
    check(renamed && there("renamed") && !there("new"), "renamed");
    check(!root_renamed, "the root cannot be renamed");
}

static void test_fs_paste_copy_and_move_keep_content(void)
{
    /* arrange */
    char err[192], state[16];
    mkdir(at("src"), 0777);
    mkdir(at("src/sub"), 0777);
    put("src/sub/f.txt", "hello");
    mkdir(at("dst"), 0777);
    const char *one[] = { at("src") };
    /* act */
    int copied = fs_paste(0, one, 1, at("dst"), err, sizeof(err));
    wait_job(state, sizeof(state));
    int copied_again = fs_paste(0, one, 1, at("dst"), err, sizeof(err));
    wait_job(state, sizeof(state));
    const char *moving[] = { at("dst/src (1)") };
    int moved = fs_paste(1, moving, 1, at("renamed"), err, sizeof(err));
    wait_job(state, sizeof(state));
    const char *into_itself[] = { at("dst") };
    int looped = fs_paste(1, into_itself, 1, at("dst/src"), err, sizeof(err));
    /* assert */
    check(copied && copied_again && there("dst/src/sub/f.txt"), "copied with content");
    check(moved && !strcmp(state, "done") && there("renamed/src (1)/sub/f.txt") && !there("dst/src (1)"),
          "second copy got a free name and was moved");
    check(there("src/sub/f.txt"), "source of the copy kept");
    check(!looped, "a folder cannot go inside itself");
}

static int g_busy_answer;
static int busy_check(const char *path)
{
    (void)path;
    return g_busy_answer;
}

static void test_fs_delete_busy_and_root_refused_else_removed(void)
{
    /* arrange */
    char err[192], state[16];
    const char *victim[] = { at("dst") };
    const char *root[] = { g_root };
    fs_set_busy_check(busy_check);
    g_busy_answer = 1;
    /* act */
    int busy_deleted = fs_delete(victim, 1, err, sizeof(err));
    int kept = there("dst");
    g_busy_answer = 0;
    int root_deleted = fs_delete(root, 1, err, sizeof(err));
    int deleted = fs_delete(victim, 1, err, sizeof(err));
    wait_job(state, sizeof(state));
    /* assert */
    check(!busy_deleted && kept, "a folder a download writes in is not deleted");
    check(!root_deleted, "the root is not deleted");
    check(deleted && !strcmp(state, "done") && !there("dst"), "folder deleted with what is inside");
}

static void test_fs_queue_runs_multiple_jobs_serially(void)
{
    /* arrange */
    char err[192], state[16];
    mkdir(at("qsrc"), 0777);
    mkdir(at("qdst"), 0777);
    put("qsrc/a.txt", "alpha");
    put("qsrc/b.txt", "beta");
    const char *pa[] = { at("qsrc/a.txt") }, *pb[] = { at("qsrc/b.txt") };
    /* act */
    int q1 = fs_paste(0, pa, 1, at("qdst"), err, sizeof(err));
    int q2 = fs_paste(0, pb, 1, at("qdst"), err, sizeof(err));
    wait_job(state, sizeof(state));
    /* assert */
    check(q1 && q2 && !strcmp(state, "done") && there("qdst/a.txt") && there("qdst/b.txt"),
          "queued copy jobs execute serially and complete");
}

int main(void)
{
    char tmpl[] = "/tmp/ps5dm_fs_XXXXXX", tmpl2[] = "/tmp/ps5dm_out_XXXXXX";
    if (!mkdtemp(tmpl) || !mkdtemp(tmpl2)) return 1;
    snprintf(g_root, sizeof(g_root), "%s", tmpl);
    snprintf(g_out, sizeof(g_out), "%s", tmpl2);
    const char *roots[] = { g_root };
    fs_set_roots(roots, 1);

    test_fs_resolve_escapes_are_refused();
    test_fs_mkdir_rename_create_and_rename();
    test_fs_paste_copy_and_move_keep_content();
    test_fs_delete_busy_and_root_refused_else_removed();
    test_fs_queue_runs_multiple_jobs_serially();
    fs_stop();

    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s' '%s'", g_root, g_out);
    if (system(cmd) != 0) printf("cleanup failed\n");
    printf("test_fs: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
