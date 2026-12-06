#ifndef EXHISTORY_H
#define EXHISTORY_H

#include "json.h"

#define EXHIST_PKGS 16
#define EXHIST_NAME 512

typedef struct {
    const char *archive;                /* its path */
    const char *out;                    /* the folder the files went to */
    const char *state;                  /* done, failed or cancelled */
    const char *code, *error;           /* why it failed, as the file job tells it */
    char (*pkg)[EXHIST_NAME];           /* packages that came out, inside out */
    int npkg;
} exhist_t;

/* Loads state_dir/extractions.json. */
void exhist_init(const char *state_dir);

/* Records an extraction that ended. */
void exhist_add(const exhist_t *e);

/* A file or folder was moved to `to`, or deleted when to is NULL: the records follow. */
void exhist_path_changed(const char *from, const char *to);

/* Drops a record; the files stay. Returns 1 if it existed. */
int exhist_remove(int id);

/* Drops all records, or only missing/failed/cancelled/deleted ones when only_missing is set. Returns how many left. */
int exhist_clear(int only_missing);

/* Monotonic revision bumped whenever records change. */
unsigned long long exhist_rev(void);

/* {"extractions":[{id,name,out,time,state,code,error,pkgs:[paths]}]}, newest first. A folder that is
 * no longer there is "missing", and only the packages still there are listed. */
void exhist_json(jb_t *b);

#endif /* EXHISTORY_H */
