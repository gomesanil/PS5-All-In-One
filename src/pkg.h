#ifndef PKG_H
#define PKG_H

#include "json.h"

#include <stddef.h>

typedef struct {
    char content_id[49];
    char title_id[16];
    char name[128];      /* the game's own name, "" when the package does not say */
    char version[16];
    char kind[8];        /* "game", "update" or "dlc" */
    long long size;
} pkg_info_t;

/* Reads what a package says about itself. Returns 0 with err set when it is not a package. */
int pkg_read(const char *path, pkg_info_t *info, char *err, size_t errn);

/* Loads state_dir/pkg.json and starts the thread that hands packages to the PS5. Returns 1 on success. */
int pkg_init(const char *state_dir);

/* Stops that thread. */
void pkg_stop(void);

/* Writes what the package at path is and the free space for it, for the page to confirm. Returns 0 with err set. */
int pkg_check(const char *path, jb_t *b, char *err, size_t errn);

/* Queues a package for the PS5's own installer. Returns 0 with err set. */
int pkg_install(const char *path, char *err, size_t errn);

/* Same as pkg_install, optionally deleting the PKG file once the PS5 confirms completion. */
int pkg_install_opts(const char *path, int delete_after, char *err, size_t errn);

/* Looks for packages on the drives, in the background. */
void pkg_scan(void);

/* Looks for packages in folder path (or all drives when NULL/empty), in the background. */
void pkg_scan_dir(const char *path);

/* Drops a record that is not being installed; the file stays. Returns 1 if it did. */
int pkg_remove(int id);

/* {"installs":[...],"found":[...],"scanning":...}, newest installs first. */
void pkg_json(jb_t *b);

/* 1 while a package waits or is being installed. */
int pkg_is_active(void);

/* 1 when the PS5 is reading, or will read, a package at or inside path. */
int pkg_busy_path(const char *path);

/* A file or folder was moved to `to`, or deleted when to is NULL. */
void pkg_path_changed(const char *from, const char *to);

/* Resolves an active SMB PKG install stream token to its smb:// path. Returns 1 if valid. */
int pkg_stream_path(int id, const char *token, char *out, size_t n);

/* Writes the cached PNG icon path for title_id into out. Returns 1 if the cached icon exists. */
int pkg_icon_file(const char *title_id, char *out, size_t n);

#endif /* PKG_H */
