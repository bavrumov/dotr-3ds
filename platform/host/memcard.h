/* Memory card port 0 as a directory of host files (memcard.c). */
#ifndef DOTR_MEMCARD_H
#define DOTR_MEMCARD_H

#include <stdint.h>

extern const char *dotr_mc_dir; /* the card directory; NULL: no card inserted */

int dotr_mc_present(int port);
int dotr_mc_open(int port, const char *name, int mode);
int dotr_mc_close(int fd);
int dotr_mc_seek(int fd, int offset, int origin);
int dotr_mc_read(int fd, void *buffer, int size);
int dotr_mc_write(int fd, const void *buffer, int size);
int dotr_mc_flush(int fd);
int dotr_mc_mkdir(int port, const char *name);
int dotr_mc_chdir(int port, const char *name);
int dotr_mc_getdir(int port, const char *name, int maxent, uint8_t *table);

#endif
