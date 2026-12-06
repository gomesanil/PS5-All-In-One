#ifndef SMB_H
#define SMB_H

#include <stddef.h>

typedef struct smb_file smb_file_t;

typedef struct {
    int dir;
    long long size;
    long long mtime;
} smb_stat_t;

typedef struct {
    char name[256];
    int dir;
    long long size;
    long long mtime;
} smb_entry_t;

/* 1 if path starts with smb://. */
int smb_is_path(const char *path);

/* Parses smb://host/share[/rel] into normalized parts, rejecting traversal. Returns 1 on success. */
int smb_parse_url(const char *url, char *host, size_t hn, char *share, size_t sn, char *rel, size_t rn);

/* Resolves and checks an smb:// path against configured SMB roots. Returns 1 on success. */
int smb_resolve_path(const char *path, char *out, size_t n);

/* Tests connecting to an SMB share with optional credentials. Returns 1 on success. */
int smb_probe(const char *url, const char *user, const char *pass, char *err, size_t errn);

/* Drops cached SMB sessions (e.g. when share credentials change or on shutdown). */
void smb_reset_sessions(void);

/* Gets file/dir metadata for an smb:// path. Returns 1 on success. */
int smb_stat(const char *path, smb_stat_t *st);

/* Gets free and total bytes for an smb:// share. Returns 1 on success. */
int smb_statvfs(const char *path, long long *free_b, long long *total_b);

/* Lists directory entries (up to max). Returns entry count, or -1 on error. */
int smb_list(const char *path, smb_entry_t *out, int max, char *err, size_t errn);

/* Creates a directory on SMB. Returns 1 on success. */
int smb_mkdir(const char *path, char *err, size_t errn);

/* Removes an empty directory on SMB. Returns 1 on success. */
int smb_rmdir(const char *path, char *err, size_t errn);

/* Deletes a file on SMB. Returns 1 on success. */
int smb_unlink(const char *path, char *err, size_t errn);

/* Renames/moves within the same SMB share. Returns 1 on success. */
int smb_rename(const char *from, const char *to, char *err, size_t errn);

/* Opens an SMB file for reading (dedicated session, thread-safe). */
smb_file_t *smb_open_read(const char *path, char *err, size_t errn);

/* Opens/creates an SMB file for writing (create/truncate if trunc!=0, or existing for resume). */
smb_file_t *smb_open_write(const char *path, int create, int trunc, char *err, size_t errn);

/* Reads up to len bytes at offset. Returns bytes read, 0 on EOF, -1 on error. */
long long smb_pread(smb_file_t *f, void *buf, size_t len, long long off);

/* Writes up to len bytes at offset. Returns bytes written, or -1 on error. */
long long smb_pwrite(smb_file_t *f, const void *buf, size_t len, long long off);

/* Sequential read from current position. Returns bytes read, 0 on EOF, -1 on error. */
long long smb_read(smb_file_t *f, void *buf, size_t len);

/* Sequential write at current position. Returns bytes written, or -1 on error. */
long long smb_write(smb_file_t *f, const void *buf, size_t len);

/* Truncates/extends an open SMB write handle. Returns 1 on success. */
int smb_ftruncate(smb_file_t *f, long long size);

/* Closes an open SMB file handle and its dedicated session. */
void smb_close(smb_file_t *f);

#endif /* SMB_H */
