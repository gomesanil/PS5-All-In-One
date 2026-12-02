#include "hash.h"
#include "fs.h"
#include "log.h"

#include <errno.h>
#include <fcntl.h>
#include <mbedtls/md5.h>
#include <mbedtls/sha256.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define BUF_SIZE (1024 * 1024)

static char g_path[FS_PATH_MAX];

static void hex(const unsigned char *in, int n, char *out)
{
    for (int i = 0; i < n; i++) snprintf(out + 2 * i, 3, "%02x", in[i]);
}

static int job(void)
{
    mbedtls_md5_context md5;
    mbedtls_sha256_context sha;
    unsigned char a[16], b[32], *buf = malloc(BUF_SIZE);
    char text[100], msg[160];
    int fd = open(g_path, O_RDONLY), ok = 0;
    struct stat st;
    ssize_t n = -1;
    mbedtls_md5_init(&md5);
    mbedtls_sha256_init(&sha);
    fs_job_current(g_path);
    if (buf && fd >= 0 && fstat(fd, &st) == 0) {
        fs_job_total(st.st_size);
        mbedtls_md5_starts(&md5);
        mbedtls_sha256_starts(&sha, 0);
        while (!fs_job_cancelled() && (n = read(fd, buf, BUF_SIZE)) > 0) {
            mbedtls_md5_update(&md5, buf, (size_t)n);
            mbedtls_sha256_update(&sha, buf, (size_t)n);
            fs_job_add(n);
        }
        ok = n == 0 && mbedtls_md5_finish(&md5, a) == 0 && mbedtls_sha256_finish(&sha, b) == 0;
    }
    if (ok) {
        hex(a, 16, text);
        text[32] = ' ';
        hex(b, 32, text + 33);
        fs_job_result(text);
    } else if (!fs_job_cancelled()) {
        snprintf(msg, sizeof(msg), "the file could not be read (%s)", strerror(errno));
        fs_job_error("read", msg);
    }
    if (fd >= 0) close(fd);
    mbedtls_md5_free(&md5);
    mbedtls_sha256_free(&sha);
    free(buf);
    return ok;
}

int hash_start(const char *path, char *err, size_t errn)
{
    char p[FS_PATH_MAX];
    struct stat st;
    if (!fs_resolve(path, p, sizeof(p)) || stat(p, &st) != 0 || !S_ISREG(st.st_mode)) {
        snprintf(err, errn, "the file was not found in the allowed drives");
        return 0;
    }
    if (!fs_job_begin("hash", p, "", err, errn)) return 0;
    snprintf(g_path, sizeof(g_path), "%s", p);
    return fs_job_launch(job, err, errn);
}
