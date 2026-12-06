#ifndef DL_H
#define DL_H

#include "http.h"
#include "json.h"

#include <stddef.h>

#define DL_MAX_CONNS 64

/* Loads the queue from state_dir/queue.json and starts the scheduler. Returns 1 on success. */
int dl_init(const char *state_dir);

/* Stops the downloads and the scheduler, saving where each one is so the next start resumes it. */
void dl_stop(void);

/* Queues a download into folder dir (name may be "" to take the server's), with what the
 * browser sends with it (opts, NULL for nothing). Returns its id, or 0 with err set. */
int dl_add(const char *url, const char *dir, const char *name, int conns, int insecure, const http_opts_t *opts, char *err,
           size_t errn);

/* Same as dl_add, optionally asking the done hook to extract the archive when complete. */
int dl_add_opts(const char *url, const char *dir, const char *name, int conns, int insecure, int auto_extract,
                const http_opts_t *opts, char *err, size_t errn);

/* Pauses a running or queued download. Returns 1 on success. */
int dl_pause(int id);

/* Queues a paused download again. Returns 1 on success. */
int dl_resume(int id);

/* Queues a failed (or paused) download again; insecure 0/1 changes its certificate check, -1 keeps it. */
int dl_retry(int id, int insecure);

/* A new link for a paused or failed download, which is then queued. Without opts it keeps the ones it has only
 * if the link is on the same host. open is whether to open it if it is a page. Returns 1, or 0 with err set. */
int dl_set_url(int id, const char *url, const http_opts_t *opts, int open, char *err, size_t errn);

/* Called when a link the user just gave is a page: the download then is in the failed state, and the failure is
 * only announced when open returns 0. */
void dl_set_page_opener(int (*open)(int id));

/* Called after a download with auto_extract finishes cleanly. */
void dl_set_done_hook(void (*hook)(const char *path, const char *dir));

/* The link of a paused or failed download, and whether it takes any certificate. Returns 1 if there is one. */
int dl_get_url(int id, char *url, size_t n, int *insecure);

/* Cancels a download and deletes its temporary files; a finished one only leaves the list. */
int dl_remove(int id);

/* Reorders a queued download ("top", "up", or "down"). Returns 1 on success. */
int dl_move(int id, const char *dir);

/* "downloads":[...] for /api/state. */
void dl_state_json(jb_t *b);

/* 1 while a download runs or waits in the queue. */
int dl_is_active(void);

/* 1 when a queued or running download writes inside path (or at it). */
int dl_busy_path(const char *path);

/* 1 when a download other than except has a file with this name and size. */
int dl_has_file(const char *name, long long size, int except);

#endif /* DL_H */
