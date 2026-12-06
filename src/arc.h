#ifndef ARC_H
#define ARC_H

#include "smb.h"

#include <stddef.h>
#include <stdint.h>

#define ARC_PATH 1400

/* Why an archive did not open */
enum { ARC_OK, ARC_BAD, ARC_MISSING, ARC_NEED_PASSWORD, ARC_WRONG_PASSWORD, ARC_IO };

/* The files of one archive, in order */
typedef struct {
    char (*path)[ARC_PATH];
    int *fd;
    smb_file_t **sf;
    long long *size;
    int n;
} arc_parts_t;

/* A checksum only a password can check (RAR5), for the file with this index */
typedef struct {
    int kind;               /* 0 none, 1 CRC32, 2 BLAKE2sp */
    uint8_t want[32];
    uint8_t key[32];
} arc_mac_t;

/* What the plain file is: a zip, rar or 7z, or a tar, packed or not */
enum { ARC_FILES, ARC_TAR, ARC_TAR_GZ, ARC_TAR_XZ };

/* An archive as one plain, readable file: parts joined, encryption removed */
typedef struct arc arc_t;

/* Opens the archive path belongs to (any of its parts). Returns NULL with code and err set. */
arc_t *arc_open(const char *path, const char *password, int *code, char *err, size_t errn);

/* Reads up to n bytes of the plain file at off. Returns how many, 0 at the end, -1 on an error. */
long long arc_read(arc_t *a, void *buf, long long n, long long off);

/* Size of the plain file. */
long long arc_size(const arc_t *a);

/* Sum of the unpacked sizes; *known is 0 when a file does not tell its size. */
long long arc_unpacked(const arc_t *a, int *known);

/* One of ARC_FILES, ARC_TAR, ARC_TAR_GZ and ARC_TAR_XZ. A tar tells no sizes before it is read. */
int arc_pack(const arc_t *a);

/* The largest file in it. */
long long arc_largest(const arc_t *a);

/* The checksum of the index-th file, or NULL. */
const arc_mac_t *arc_mac(const arc_t *a, int index);

/* Its files on disk. */
const arc_parts_t *arc_parts(const arc_t *a);

/* Closes it. */
void arc_close(arc_t *a);

/* ---- for the format readers ---- */

typedef struct arc_cipher arc_cipher_t;

/* A read of joined parts: offsets run over all of them */
long long arc_raw_read(arc_t *a, void *buf, long long n, long long off);
/* Where a part starts in the joined parts */
long long arc_part_start(const arc_t *a, int part);
/* Appends memory (copied), joined-part bytes or decrypted bytes to the plain file. 0 when out of memory. */
int arc_put_mem(arc_t *a, const void *p, size_t n);
int arc_put_raw(arc_t *a, long long off, long long n);
int arc_put_cipher(arc_t *a, arc_cipher_t *c, long long n);
/* A new AES-CBC stream; extents of joined-part bytes are added to it in order */
arc_cipher_t *arc_cipher_new(arc_t *a, const uint8_t *key, int bits, const uint8_t *iv);
int arc_cipher_add(arc_cipher_t *c, long long off, long long n);
/* Counts one file: its unpacked size (-1 unknown) and its checksum (or NULL) */
int arc_count(arc_t *a, long long size, const arc_mac_t *mac);

int arc_rar4(arc_t *a, const char *pw, char *err, size_t errn);
int arc_rar5(arc_t *a, const char *pw, char *err, size_t errn);
int arc_7z(arc_t *a, const char *pw, char *err, size_t errn);
int arc_zip(arc_t *a, char *err, size_t errn);

/* UTF-8 to UTF-16LE bytes. Returns how many bytes. */
size_t arc_utf16(const char *s, uint8_t *out, size_t n);

#endif /* ARC_H */
