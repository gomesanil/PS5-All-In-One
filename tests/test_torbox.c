/* TorBox's answers and magnet links, read without the network */
#include "torbox.h"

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

static void test_tb_parse_created_cached_and_queued_give_id_or_hash(void)
{
    /* arrange */
    const char *added = "{\"success\":true,\"error\":null,\"detail\":\"Found Cached Torrent. Using Cached Torrent.\","
                        "\"data\":{\"hash\":\"abc123\",\"torrent_id\":42,\"auth_id\":\"x\"}}";
    const char *queued = "{\"success\":true,\"error\":null,\"detail\":\"Torrent queued successfully.\","
                         "\"data\":{\"hash\":\"def456\",\"name\":\"Game\",\"queued_id\":7}}";
    char hash[64], err[192];
    int id = -1, qid = -1;
    /* act */
    int ok = tb_parse_created(added, 200, &id, hash, sizeof(hash), err, sizeof(err));
    int ok_hash = ok && !strcmp(hash, "abc123");
    int q = tb_parse_created(queued, 200, &qid, hash, sizeof(hash), err, sizeof(err));
    /* assert */
    check(ok && id == 42 && ok_hash, "a torrent TorBox took gives its id and hash");
    check(q && qid == 0 && !strcmp(hash, "def456"), "a queued torrent has no id yet, only its hash");
}

static void test_tb_parse_answer_error_says_what_torbox_said(void)
{
    /* arrange */
    const char *bad = "{\"success\":false,\"error\":\"BAD_TOKEN\",\"detail\":\"Your token is invalid or has expired.\",\"data\":null}";
    const char *fastapi = "{\"detail\":[{\"loc\":[\"query\",\"id\"],\"msg\":\"bad\"}]}";
    const char *data;
    char err[192];
    int id;
    char hash[64];
    /* act */
    int ok = tb_parse_answer(bad, 401, &data, err, sizeof(err));
    int said = strstr(err, "invalid") && strstr(err, "BAD_TOKEN");
    int ok2 = tb_parse_created(fastapi, 422, &id, hash, sizeof(hash), err, sizeof(err));
    /* assert */
    check(!ok && said, "an error carries TorBox's words and code");
    check(!ok2 && strstr(err, "422"), "a validation error without the envelope says its status");
    check(!tb_parse_answer("{\"success\":true,\"data\":1}", 500, &data, err, sizeof(err)), "success with an error status is no success");
    check(!tb_parse_answer("", 0, &data, err, sizeof(err)) && !tb_parse_answer(NULL, 0, &data, err, sizeof(err)), "nothing is no answer");
}

static void test_tb_parse_torrent_ready_lists_files_by_short_name(void)
{
    /* arrange */
    const char *obj = "{\"id\":42,\"hash\":\"abc\",\"name\":\"My Game\",\"size\":3000000000,\"download_state\":\"cached\",\"progress\":1,"
                      "\"download_speed\":0,\"download_finished\":true,\"download_present\":true,\"files\":["
                      "{\"id\":0,\"md5\":null,\"name\":\"My Game/part1.rar\",\"size\":2000000000,\"short_name\":\"part1.rar\"},"
                      "{\"id\":1,\"md5\":null,\"name\":\"My Game/sub/part2.rar\",\"size\":1000000000,\"short_name\":\"\"}],\"tags\":[]}";
    static tb_torrent_t t;
    /* act */
    int ok = tb_parse_torrent(obj, &t);
    /* assert */
    check(ok && t.id == 42 && !strcmp(t.name, "My Game") && t.size == 3000000000LL, "id, name and size");
    check(t.finished && t.present && t.progress > 0.99, "ready");
    check(t.nfile == 2 && t.file[0].id == 0 && !strcmp(t.file[0].name, "part1.rar") && t.file[0].size == 2000000000LL,
          "a file by its short name");
    check(!strcmp(t.file[1].name, "part2.rar") && t.file[1].id == 1, "no short name: the last part of its name");
}

static void test_tb_parse_torrent_downloading_has_progress_and_no_files(void)
{
    /* arrange */
    const char *obj = "{\"id\":7,\"name\":\"x\",\"download_state\":\"downloading\",\"progress\":0.375,\"download_speed\":5242880,"
                      "\"download_finished\":false,\"download_present\":false,\"files\":null}";
    static tb_torrent_t t;
    /* act */
    int ok = tb_parse_torrent(obj, &t);
    /* assert */
    check(ok && !t.finished && t.nfile == 0, "not ready, no files yet");
    check(t.progress > 0.37 && t.progress < 0.38 && t.speed == 5242880, "its progress and speed");
    check(!strcmp(t.state, "downloading"), "its state");
    check(!tb_parse_torrent("null", &t) && !tb_parse_torrent(NULL, &t), "null is no torrent");
}

static void test_tb_parse_link_takes_only_a_web_link(void)
{
    /* arrange */
    const char *ok_ans = "{\"success\":true,\"error\":null,\"detail\":\"Torrent download requested successfully.\","
                         "\"data\":\"https:\\/\\/store-1.tb-cdn.st\\/zip\\/abc?token=x\"}";
    char out[512], err[192];
    /* act */
    int ok = tb_parse_link(ok_ans, 200, out, sizeof(out), err, sizeof(err)) && !strcmp(out, "https://store-1.tb-cdn.st/zip/abc?token=x");
    int bad = tb_parse_link("{\"success\":true,\"data\":\"file:///etc\"}", 200, out, sizeof(out), err, sizeof(err));
    /* assert */
    check(ok, "the CDN link, unescaped");
    check(!bad && out[0] == 0, "anything but http(s) is refused");
}

static void test_tb_magnet_checks_and_names(void)
{
    /* arrange */
    const char *m = "magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567&dn=My+Game%20%5BPS5%5D&tr=udp%3A%2F%2Ft.example%3A80";
    char name[256];
    /* act */
    int ok = tb_magnet_ok(m);
    int named = tb_magnet_name(m, name, sizeof(name));
    /* assert */
    check(ok, "a magnet link with a btih");
    check(named && !strcmp(name, "My Game [PS5]"), "its dn, decoded");
    check(!tb_magnet_ok("https://example.com/a.torrent") && !tb_magnet_ok("magnet:?dn=only-a-name-here-nothing") &&
          !tb_magnet_ok("magnet:?xt=urn:btih:abc def0123456789"),
          "no link, no hash, or a space is refused");
    check(!tb_magnet_name("magnet:?xt=urn:btih:0123456789abcdef", name, sizeof(name)), "no dn, no name");
}

static void test_tb_parse_created_web_download_gives_its_id(void)
{
    /* arrange */
    const char *added = "{\"success\":true,\"error\":null,\"detail\":\"download started.\","
                        "\"data\":{\"hash\":\"w1\",\"webdownload_id\":77,\"auth_id\":\"x\",\"jdownloader_id\":null,\"link_list\":[\"a\"]}}";
    char hash[64], err[192];
    int id = -1;
    /* act */
    int ok = tb_parse_created(added, 200, &id, hash, sizeof(hash), err, sizeof(err));
    /* assert */
    check(ok && id == 77 && !strcmp(hash, "w1"), "a web download gives its webdownload_id");
}

static void test_tb_web_link_ok_takes_only_whole_web_links(void)
{
    check(tb_web_link_ok("https://mega.nz/file/abc#key") && tb_web_link_ok("http://example.com/a.zip"), "http and https links");
    check(!tb_web_link_ok("magnet:?xt=urn:btih:0123456789abcdef") && !tb_web_link_ok("ftp://example.com/a") &&
          !tb_web_link_ok("https://example.com/a b"),
          "a magnet link, another scheme, or a space is no web link");
}

int main(void)
{
    test_tb_parse_created_cached_and_queued_give_id_or_hash();
    test_tb_parse_answer_error_says_what_torbox_said();
    test_tb_parse_torrent_ready_lists_files_by_short_name();
    test_tb_parse_torrent_downloading_has_progress_and_no_files();
    test_tb_parse_link_takes_only_a_web_link();
    test_tb_magnet_checks_and_names();
    test_tb_parse_created_web_download_gives_its_id();
    test_tb_web_link_ok_takes_only_whole_web_links();
    printf("test_torbox: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
