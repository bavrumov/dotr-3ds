#ifndef DOTR_HOST_ISO_H
#define DOTR_HOST_ISO_H
#include <stdint.h>
int iso_open(const char *path);
int iso_find(const char *path, uint32_t *sector, uint32_t *size);
int iso_read(uint32_t sector, uint32_t offset, void *dst, uint32_t length);
#endif
