#ifndef EXTRACT_H
#define EXTRACT_H

#include <stddef.h>

/* Starts a file job that extracts the archive path belongs to: into a new folder inside `to`, or straight
 * into `to` without subfolder, where nothing that exists is replaced. With delete_after, its parts are
 * deleted once everything was extracted and checked. Returns 0 with err set. */
int extract_start(const char *path, const char *to, const char *password, int subfolder, int delete_after,
                  char *err, size_t errn);

#endif /* EXTRACT_H */
