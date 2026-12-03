/* Links in bytes, and which of them look like the file a page leads to */
#include "catch.h"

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

static char g_out[4096];

static void note(void *ctx, const char *link)
{
    (void)ctx;
    strcat(g_out, link);
    strcat(g_out, "\n");
}

static void test_catch_links_every_form_is_found_whole(void)
{
    /* arrange */
    static const char plain[] = "\0https://a.example.com/one.zip\0 <a href=\"http://b.example.com/two?x=1&amp;y=2\"> "
                                "{\"u\":\"https:\\/\\/c.example.com\\/three.rar\"} xhttps://no.example.com/ https://cut.example.com/off";
    char wide[200];
    const char *w = "https://d.example.com/four.7z";
    size_t n = 0;
    for (const char *p = w; *p; p++) {
        wide[n++] = *p;
        wide[n++] = 0;
    }
    wide[n++] = 0;
    wide[n++] = 0;
    /* act */
    g_out[0] = 0;
    catch_links((const unsigned char *)plain, sizeof(plain) - 1, note, NULL);
    /* assert */
    check(!strcmp(g_out, "https://a.example.com/one.zip\nhttp://b.example.com/two?x=1&y=2\nhttps://c.example.com/three.rar\n"),
          "plain, in a page and in JSON; not a piece of a word nor one that is cut");
    g_out[0] = 0;
    catch_links((const unsigned char *)wide, n, note, NULL);
    check(!strcmp(g_out, "https://d.example.com/four.7z\n"), "UTF-16");
}

static void test_catch_links_long_and_odd_bytes_are_left_out(void)
{
    /* arrange */
    static char buf[8192];
    memset(buf, 'a', sizeof(buf));
    memcpy(buf + 10, " https://e.example.com/", 23);
    buf[8000] = ' ';
    /* act */
    g_out[0] = 0;
    catch_links((const unsigned char *)buf, sizeof(buf), note, NULL);
    catch_links((const unsigned char *)" https://e.example.com/\x01z.zip ", 31, note, NULL);
    catch_links((const unsigned char *)" http", 5, note, NULL);
    catch_links((const unsigned char *)"", 0, note, NULL);
    /* assert */
    check(g_out[0] == 0, "a link too long, with odd bytes, or cut is not one");
}

static void test_catch_score_tells_files_from_the_rest(void)
{
    const char *page = "https://vikingfile.com/f/abc123";
    check(catch_score(page, "https://cdn9.example.net/x/Game%20One.part1.rar?token=1") == 2, "a file's name in the path");
    check(catch_score(page, "https://b.s3.example.net/k/9f8e?response-content-disposition=attachment%3Bfilename%3D%22game.zip%22&e=1") == 2,
          "a file's name in the query of a signed link");
    check(catch_score(page, "https://vikingfile.com/d/Zx81") == 1, "the site's own download path");
    check(catch_score(page, "https://vik1ngf1le.online/d/Zx81") == 1, "the other name of the site");
    check(catch_score("https://1fichier.com/?abc", "https://a-12.1fichier.com/c1234567890123") == 1, "a file server of the site");
    check(catch_score(page, page) == 0 && catch_score(page, "https://vikingfile.com/f/abc123#x") == 0, "not the page itself");
    check(catch_score(page, "https://ads.example.net/d/click") == 0, "another site without a file's name");
    check(catch_score(page, "https://vikingfile.com/download/app.js") == 0, "a piece of the page");
    check(catch_score(page, "https://cdn.example.net/setup.exe") == 0, "what a PS5 has no use for");
    check(catch_score(page, "http://192.168.0.1/a.zip") == 0 && catch_score(page, "http://127.0.0.1:8130/a.zip") == 0 &&
          catch_score(page, "http://nas/a.zip") == 0 && catch_score(page, "http://[::1]/a.zip") == 0, "the home network is never asked");
    check(catch_score(page, "https://u:p@h.example.net/a.zip") == 0, "a link with a password in it");
    check(catch_score("https://a.com.br/f/1", "https://b.com.br/d/1") == 0 && catch_score("https://x.a.com.br/f/1", "https://a.com.br/d/1") == 1,
          "com.br is not a site");
}

int main(void)
{
    test_catch_links_every_form_is_found_whole();
    test_catch_links_long_and_odd_bytes_are_left_out();
    test_catch_score_tells_files_from_the_rest();
    printf("test_catch: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
