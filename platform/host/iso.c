/* Minimal ISO9660 reader for the game's disc image: path lookup and byte reads.
 * Paths are accepted as the game writes them: an optional "cdrom0:" device, '\' or '/'
 * separators, "." components and a ";1" version, in any letter case. */
#include "iso.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static FILE *iso_file;
static uint32_t root_sector, root_size;

static int read_at(uint64_t pos, void *dst, size_t len)
{
    /* stdio rather than pread: the same code runs on newlib (3DS), where the SD card is a FILE */
    if (fseeko(iso_file, (off_t)pos, SEEK_SET) != 0)
        return 0;
    return (int)fread(dst, 1, len, iso_file);
}

int iso_open(const char *path)
{
    unsigned char pvd[2048];
    iso_file = fopen(path, "rb");
    if (!iso_file)
        return 0;
    if (read_at(16 * 2048, pvd, sizeof pvd) != (int)sizeof pvd || pvd[0] != 1 ||
        memcmp(pvd + 1, "CD001", 5) != 0) {
        fclose(iso_file);
        iso_file = NULL;
        return 0;
    }
    /* root directory record at offset 156 of the primary volume descriptor */
    memcpy(&root_sector, pvd + 156 + 2, 4);
    memcpy(&root_size, pvd + 156 + 10, 4);
    return 1;
}

/* Compare one path component with a directory record name ("NAME.EXT;1"). */
static int name_eq(const char *comp, size_t len, const unsigned char *name, size_t nlen)
{
    const unsigned char *semi = memchr(name, ';', nlen);
    if (semi)
        nlen = (size_t)(semi - name);
    if (nlen && name[nlen - 1] == '.')
        nlen--;
    if (len != nlen)
        return 0;
    for (size_t i = 0; i < len; i++)
        if (toupper((unsigned char)comp[i]) != toupper(name[i]))
            return 0;
    return 1;
}

static int find_in(uint32_t dir_sector, uint32_t dir_size, const char *comp, size_t len,
                   uint32_t *sector, uint32_t *size, int *is_dir)
{
    unsigned char *buf = malloc(dir_size);
    if (!buf || read_at((uint64_t)dir_sector * 2048, buf, dir_size) != (int)dir_size) {
        free(buf);
        return 0;
    }
    for (uint32_t off = 0; off < dir_size;) {
        unsigned rlen = buf[off];
        if (rlen == 0) { /* records do not cross sectors */
            off = (off / 2048 + 1) * 2048;
            continue;
        }
        unsigned nlen = buf[off + 32];
        if (name_eq(comp, len, buf + off + 33, nlen)) {
            memcpy(sector, buf + off + 2, 4);
            memcpy(size, buf + off + 10, 4);
            *is_dir = (buf[off + 25] & 2) != 0;
            free(buf);
            return 1;
        }
        off += rlen;
    }
    free(buf);
    return 0;
}

static int iso_find_exact(const char *path, uint32_t *sector, uint32_t *size);

/* The game's development-tree names (used when CDVD is unset; see platform/wasm/libc.c getenv)
 * map onto the disc as its own CDVD file table does: <HOME>/Merge/X.Mrg is \DATA\X.MRG and
 * <SDDIR>/{BGM,CARD,MONSTER,SYSTEM}/... is \SOUND\.... */
int iso_find(const char *path, uint32_t *sector, uint32_t *size)
{
    char alt[300];
    if (iso_find_exact(path, sector, size))
        return 1;
    const char *colon = strchr(path, ':');
    const char *p = colon ? colon + 1 : path;
    while (*p == '.' || *p == '/' || *p == '\\')
        p++;
    if (!strncasecmp(p, "MERGE", 5) && (p[5] == '/' || p[5] == '\\')) {
        snprintf(alt, sizeof alt, "DATA/%s", p + 6);
        if (iso_find_exact(alt, sector, size))
            return 1;
    }
    snprintf(alt, sizeof alt, "SOUND/%s", p);
    return iso_find_exact(alt, sector, size);
}

static int iso_find_exact(const char *path, uint32_t *sector, uint32_t *size)
{
    char tmp[256];
    if (!iso_file)
        return 0;
    const char *colon = strchr(path, ':');
    if (colon)
        path = colon + 1;
    snprintf(tmp, sizeof tmp, "%s", path);
    char *semi = strchr(tmp, ';');
    if (semi)
        *semi = 0;
    uint32_t cur = root_sector, cur_size = root_size;
    int is_dir = 1;
    char *p = tmp;
    while (*p) {
        while (*p == '/' || *p == '\\')
            p++;
        char *end = p;
        while (*end && *end != '/' && *end != '\\')
            end++;
        size_t len = (size_t)(end - p);
        if (len == 0)
            break;
        if (!(len == 1 && p[0] == '.')) {
            if (!is_dir || !find_in(cur, cur_size, p, len, &cur, &cur_size, &is_dir))
                return 0;
        }
        p = end;
    }
    if (is_dir)
        return 0;
    *sector = cur;
    *size = cur_size;
    return 1;
}

int iso_read(uint32_t sector, uint32_t offset, void *dst, uint32_t length)
{
    return read_at((uint64_t)sector * 2048 + offset, dst, length);
}
