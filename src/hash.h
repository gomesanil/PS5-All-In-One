#ifndef HASH_H
#define HASH_H

#include <stddef.h>

/* Starts a job that reads a file for its MD5 and SHA-256, the job's result as "<md5> <sha256>" in hex.
 * Returns 0 with err set. */
int hash_start(const char *path, char *err, size_t errn);

#endif /* HASH_H */
