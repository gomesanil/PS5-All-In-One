#include "resolve.h"

#include <stdio.h>
#include <string.h>

static int g_checks, g_failures;

static void check(int ok, const char *what)
{
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("FAIL: %s\n", what);
    }
}

#define DRIVE "https://drive.usercontent.google.com/download?id=1a_B-c&export=download&confirm=t"

static void test_resolve_rewrite_known_sites_give_file_link(void)
{
    /* arrange */
    static const char *const cases[][2] = {
        { "https://pixeldrain.com/u/2XdabBq3", "https://pixeldrain.com/api/file/2XdabBq3?download" },
        { "https://www.pixeldrain.com/u/2XdabBq3?embed", "https://pixeldrain.com/api/file/2XdabBq3?download" },
        { "https://drive.google.com/file/d/1a_B-c/view?usp=sharing", DRIVE },
        { "https://drive.google.com/file/u/0/d/1a_B-c/view", DRIVE },
        { "https://drive.google.com/open?id=1a_B-c", DRIVE },
        { "https://docs.google.com/uc?export=download&id=1a_B-c", DRIVE },
        { "https://drive.google.com/file/d/1a_B-c/view?usp=sharing&resourcekey=0-x_y", DRIVE "&resourcekey=0-x_y" },
        { "https://www.dropbox.com/s/abc/game.zip?dl=0", "https://www.dropbox.com/s/abc/game.zip?dl=1" },
        { "https://www.dropbox.com/scl/fi/abc/game.zip?rlkey=k1&st=z&dl=0", "https://www.dropbox.com/scl/fi/abc/game.zip?rlkey=k1&st=z&dl=1" },
        { "https://www.dropbox.com/s/abc/game.zip", "https://www.dropbox.com/s/abc/game.zip?dl=1" },
        { "https://dropbox.com/scl/fi/abc/game.zip?dl=0&rlkey=k1#top", "https://dropbox.com/scl/fi/abc/game.zip?rlkey=k1&dl=1" },
        { "https://github.com/o/r/blob/main/dir/file.bin?raw=true", "https://github.com/o/r/raw/main/dir/file.bin" },
        { "https://gitlab.com/group/sub/proj/-/blob/main/a/b.zip?ref_type=heads", "https://gitlab.com/group/sub/proj/-/raw/main/a/b.zip" },
        { "https://huggingface.co/owner/model/blob/main/weights.bin?download=true", "https://huggingface.co/owner/model/resolve/main/weights.bin" },
        { "https://huggingface.co/datasets/owner/data/blob/main/archive.tar.gz", "https://huggingface.co/datasets/owner/data/resolve/main/archive.tar.gz" },
    };
    char out[4096];
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        /* act */
        int ok = resolve_rewrite(cases[i][0], out, sizeof(out));
        /* assert */
        check(cases[i][1][0] ? ok && !strcmp(out, cases[i][1]) : !ok, cases[i][0]);
    }
}

static void test_resolve_rewrite_other_links_are_left_alone(void)
{
    /* arrange */
    static const char *const urls[] = {
        "https://pixeldrain.com/api/file/2XdabBq3", "https://pixeldrain.com.evil.example/u/2XdabBq3",
        "https://evil.example/https://pixeldrain.com/u/x", "https://pixeldrain.com/u/", "https://drive.google.com/drive/folders/1a",
        "https://drive.usercontent.google.com/download?id=1a", "https://www.dropbox.com/home",
        "https://github.com/o/r/releases/download/v1/blob/f.bin", "https://github.com/o/r", "https://github.com/",
        "ftp://pixeldrain.com/u/x", "https://www.mediafire.com/file/k/f.zip/file", "https://example.org/f.bin",
    };
    char out[4096];
    /* act + assert */
    for (size_t i = 0; i < sizeof(urls) / sizeof(urls[0]); i++) check(!resolve_rewrite(urls[i], out, sizeof(out)), urls[i]);
    check(!resolve_rewrite("https://pixeldrain.com/u/2XdabBq3", out, 20), "a link that does not fit is refused");
}

static void test_resolve_mediafire_page_button_gives_link(void)
{
    /* arrange */
    char out[4096];
    const char *page = "<html><a href=\"https://www.mediafire.com/x\">no</a><a class=\"input popsok\" aria-label=\"Download file\"\n"
                       " href=\"https://download123.mediafire.com/tok/k4/F%20ile.zip?a=1&amp;b=2\" id=\"downloadButton\" rel=\"nofollow\">";
    /* the code is https://download1.mediafire.com/t/k/f.7z */
    const char *scrambled = "<a class=\"popsok\" href=\"javascript:void(0)\" id=\"downloadButton\" "
                            "data-scrambled-url=\"aHR0cHM6Ly9kb3dubG9hZDEubWVkaWFmaXJlLmNvbS90L2svZi43eg==\">";
    /* act + assert */
    check(resolve_mediafire_page(page, out, sizeof(out)) && !strcmp(out, "https://download123.mediafire.com/tok/k4/F%20ile.zip?a=1&b=2"),
          "the button's link is found and unescaped");
    check(resolve_mediafire_page(scrambled, out, sizeof(out)) && !strcmp(out, "https://download1.mediafire.com/t/k/f.7z"),
          "a scrambled link is found");
    check(!resolve_mediafire_page("<a href=\"https://evil.example/f\" id=\"downloadButton\">", out, sizeof(out)), "another site's link is refused");
    check(!resolve_mediafire_page("<a href=\"https://mediafire.com.evil.example/f\" id=\"downloadButton\">", out, sizeof(out)),
          "a lookalike is refused");
    check(!resolve_mediafire_page("<html>File removed</html>", out, sizeof(out)), "a page without the button gives nothing");
    check(!resolve_mediafire_page("<a id=\"downloadButton\" href=\"https://downl", out, sizeof(out)), "a cut page gives nothing");
}

static void test_resolve_drive_page_form_gives_confirmed_link(void)
{
    /* arrange */
    char out[4096];
    const char *page =
        "<html><body><form id=\"download-form\" action=\"https://drive.usercontent.google.com/download\" method=\"get\">"
        "<input type=\"hidden\" name=\"id\" value=\"1a_B-c\">"
        "<input type=\"hidden\" name=\"export\" value=\"download\">"
        "<input type=\"hidden\" name=\"confirm\" value=\"t\">"
        "<input type=\"hidden\" name=\"uuid\" value=\"u-123-456\">"
        "</form></body></html>";
    const char *uc =
        "<html><a id=\"uc-download-link\" href=\"/uc?export=download&amp;confirm=t&amp;id=1a_B-c&amp;uuid=x\">Go</a></html>";
    const char *evil =
        "<form id=\"download-form\" action=\"https://evil.example/download\"><input name=\"id\" value=\"1\"></form>";
    /* act + assert */
    check(resolve_drive_page(page, out, sizeof(out)) &&
          !strcmp(out, "https://drive.usercontent.google.com/download?id=1a_B-c&export=download&confirm=t&uuid=u-123-456"),
          "Drive confirmation form extracts uuid");
    check(resolve_drive_page(uc, out, sizeof(out)) &&
          !strcmp(out, "https://drive.google.com/uc?export=download&confirm=t&id=1a_B-c&uuid=x"),
          "Drive uc-download-link fallback works");
    check(!resolve_drive_page(evil, out, sizeof(out)), "Drive form pointing to another host is refused");
}

int main(void)
{
    test_resolve_rewrite_known_sites_give_file_link();
    test_resolve_rewrite_other_links_are_left_alone();
    test_resolve_mediafire_page_button_gives_link();
    test_resolve_drive_page_form_gives_confirmed_link();
    printf("test_resolve: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
