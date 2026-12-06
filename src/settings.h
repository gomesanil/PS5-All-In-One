#ifndef SETTINGS_H
#define SETTINGS_H

#include "json.h"

#include <stddef.h>

#define SETTINGS_KEY_MAX 128
#define SETTINGS_SMB_MAX 8

typedef struct {
    int id;
    char url[512];
    char user[128];
    char pass[128];
    char label[64];
} smb_share_t;

/* Loads state_dir/settings.json. */
void settings_init(const char *state_dir);

/* The speed limit of all downloads together, in bytes a second; 0 for none. */
long long settings_limit(void);

/* Changes and saves it. */
void settings_set_limit(long long bytes);

/* Maximum concurrent downloads (1 to 3). */
int settings_concurrent(void);

/* Changes and saves maximum concurrent downloads. */
void settings_set_concurrent(int n);

/* Adds a folder to the favourites, or takes it out. Returns 0 with err set. */
int settings_favorite(const char *path, int on, char *err, size_t errn);

/* A folder was moved to `to`, or deleted when to is NULL: the favourites inside it follow. */
void settings_path_changed(const char *from, const char *to);

/* "settings":{"limit","favorites":[...]} for /api/state. */
void settings_json(jb_t *b);

/* Copies the TorBox key ("" for none). Returns 1 when there is one. */
int settings_torbox_key(char *out, size_t n);

/* Saves the TorBox key; "" removes it. */
void settings_set_torbox_key(const char *key);

/* Copies configured SMB shares into out (up to max). Returns count. */
int settings_smb_list(smb_share_t *out, int max);

/* Adds or updates an SMB share. Returns its id (>0), or 0 with err set. */
int settings_smb_add(const char *url, const char *user, const char *pass, const char *label, char *err, size_t errn);

/* Removes an SMB share by id. Returns 1 if found. */
int settings_smb_remove(int id);

/* Looks up credentials for host/share. Returns 1 if configured. */
int settings_smb_creds(const char *host, const char *share, char *user, size_t un, char *pass, size_t pn);

#endif /* SETTINGS_H */
