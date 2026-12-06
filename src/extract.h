#ifndef EXTRACT_H
#define EXTRACT_H

#include "json.h"

#include <stddef.h>

/* Starts a file job that extracts the archive path belongs to: into a new folder inside `to`, or straight
 * into `to` without subfolder, where nothing that exists is replaced. With delete_after, its parts are
 * deleted once everything was extracted and checked. Returns 0 with err set. */
int extract_start(const char *path, const char *to, const char *password, int subfolder, int delete_after,
                  char *err, size_t errn);

/* Same as extract_start, optionally extracting only the archive paths listed in only[0..nonly). */
int extract_start_only(const char *path, const char *to, const char *password, int subfolder, int delete_after,
                       const char *const *only, int nonly, char *err, size_t errn);

/* Lists entries of an archive into b as {"entries":[{name,dir,size}],"truncated":bool}. Returns 0 with code/err set. */
int extract_list(const char *path, const char *password, jb_t *b, char *code_out, size_t cn, char *err, size_t errn);

#endif /* EXTRACT_H */
