#include "http.h"
#include "json.h"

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

static void test_http_header_mixed_case_returns_trimmed_value(void)
{
    /* arrange */
    const char *h = "HTTP/1.1 206 Partial Content\r\ncontent-range:  bytes 0-0/1234 \r\nServer: x\r\n\r\n";
    char v[64];
    /* act */
    int found = http_header(h, strlen(h), "Content-Range", v, sizeof(v));
    /* assert */
    check(found && strcmp(v, "bytes 0-0/1234") == 0, "header found and trimmed");
    check(!http_header(h, strlen(h), "ETag", v, sizeof(v)), "missing header not found");
}

static void test_http_content_range_forms_parse(void)
{
    /* arrange */
    long long s, e, t;
    /* act + assert */
    check(http_content_range("bytes 0-0/27584094208", &s, &e, &t) && s == 0 && e == 0 && t == 27584094208LL,
          "range above 4 GB parsed");
    check(http_content_range("bytes 0-0/*", &s, &e, &t) && t == -1, "unknown total is -1");
    check(http_content_range("bytes */100", &s, &e, &t) && s == -1 && t == 100, "unsatisfied range keeps the total");
    check(!http_content_range("items 0-1/2", &s, &e, &t), "other units refused");
}

static void test_http_url_resolve_forms_build_expected_urls(void)
{
    /* arrange */
    const char *base = "https://github.com/o/r/releases/download/v1/f.bin?x=1";
    char out[256];
    /* act + assert */
    check(http_url_resolve(base, "https://objects.example/f?sig=1", out, sizeof(out)) &&
              !strcmp(out, "https://objects.example/f?sig=1"), "absolute location");
    check(http_url_resolve(base, "//cdn.example/f", out, sizeof(out)) && !strcmp(out, "https://cdn.example/f"),
          "scheme-relative location");
    check(http_url_resolve(base, "/other/g", out, sizeof(out)) && !strcmp(out, "https://github.com/other/g"),
          "absolute path location");
    check(http_url_resolve(base, "g.bin", out, sizeof(out)) && !strcmp(out, "https://github.com/o/r/releases/download/v1/g.bin"),
          "relative location");
}

static void test_http_same_site_only_same_host_and_not_weaker(void)
{
    /* act + assert */
    check(http_same_site("https://a.example/x?y", "https://A.EXAMPLE/z"), "same host");
    check(http_same_site("http://a.example/", "https://a.example/z"), "HTTP to HTTPS");
    check(!http_same_site("https://a.example/", "http://a.example/"), "HTTPS to HTTP refused");
    check(!http_same_site("https://a.example/", "https://a.example:8443/"), "another port refused");
    check(!http_same_site("https://a.example/", "https://b.a.example/"), "a subdomain refused");
    check(!http_same_site("https://a.example/", "https://a.example.evil/"), "a lookalike refused");
    check(!http_same_site("https://a.example/", "https://a.example@evil/"), "a user name refused");
}

static void test_http_url_for_log_with_query_cuts_it(void)
{
    /* arrange */
    char out[128];
    /* act */
    http_url_for_log("https://h.example/a/b.bin?token=secret", out, sizeof(out));
    /* assert */
    check(!strcmp(out, "https://h.example/a/b.bin (+query)"), "query not logged");
}

static void test_http_disposition_name_forms_return_name(void)
{
    /* arrange */
    char out[128];
    /* act + assert */
    check(http_disposition_name("attachment; filename=\"big-file.bin\"", out, sizeof(out)) &&
              !strcmp(out, "big-file.bin"), "quoted name");
    check(http_disposition_name("attachment; filename=plain.bin; size=3", out, sizeof(out)) && !strcmp(out, "plain.bin"),
          "bare name");
    check(http_disposition_name("attachment; filename=\"a.bin\"; filename*=UTF-8''Jogo%20Novo.pkg", out, sizeof(out)) &&
              !strcmp(out, "Jogo Novo.pkg"), "filename* wins");
    check(!http_disposition_name("inline", out, sizeof(out)), "no name");
}

static void test_http_url_name_encoded_path_decodes(void)
{
    /* arrange */
    char out[128];
    /* act + assert */
    check(http_url_name("https://h/dl/My%20File.zip?t=1", out, sizeof(out)) && !strcmp(out, "My File.zip"), "decoded");
    check(!http_url_name("https://h/", out, sizeof(out)), "no name at a folder");
}

static void test_http_looks_like_page_html_only(void)
{
    /* arrange */
    const char *a = "\xef\xbb\xbf\n <!DOCTYPE HTML><html>", *b = "<html lang=pt>", *c = "Rar!\x1a\x07", *d = "<?xml version";
    /* act + assert */
    check(http_looks_like_page(a, strlen(a)) && http_looks_like_page(b, strlen(b)), "pages recognised");
    check(!http_looks_like_page(c, strlen(c)) && !http_looks_like_page(d, strlen(d)) && !http_looks_like_page("<", 1), "files are not pages");
}

static void test_json_reader_nested_object_reads_own_keys(void)
{
    /* arrange */
    const char *j = "{\"a\":{\"url\":\"inner\"},\"url\":\"http://x/\\u00e9\\\"q\",\"n\":42,\"b\":true,\"list\":[\"x\",\"y\"]}";
    char s[64];
    const char *item, *p;
    int count = 0;
    /* act */
    int got = json_str(j, "url", s, sizeof(s));
    for (p = json_get(j, "list"); (p = json_next(p, &item)) != NULL;) count++;
    /* assert */
    check(got && !strcmp(s, "http://x/\xc3\xa9\"q"), "own key read and unescaped, not the nested one");
    check(json_num(j, "n", 0) == 42 && json_bool(j, "b", 0) == 1 && json_num(j, "zz", -7) == -7, "numbers and bools");
    check(count == 2, "array walked");
}

static void test_jb_str_control_chars_escape(void)
{
    /* arrange */
    jb_t b;
    jb_init(&b);
    /* act */
    jb_str(&b, "a\"b\\c\n");
    /* assert */
    check(b.buf && !strcmp(b.buf, "\"a\\\"b\\\\c\\u000a\""), "escaped");
    jb_free(&b);
}

int main(void)
{
    test_http_header_mixed_case_returns_trimmed_value();
    test_http_content_range_forms_parse();
    test_http_url_resolve_forms_build_expected_urls();
    test_http_same_site_only_same_host_and_not_weaker();
    test_http_url_for_log_with_query_cuts_it();
    test_http_disposition_name_forms_return_name();
    test_http_url_name_encoded_path_decodes();
    test_http_looks_like_page_html_only();
    test_json_reader_nested_object_reads_own_keys();
    test_jb_str_control_chars_escape();
    printf("test_parse: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
