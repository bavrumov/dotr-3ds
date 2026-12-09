/* Memory card port 0 as a directory of host files (the libmc commands platform/wasm/system.c
 * forwards through the host_mc import). Card paths ("/BASLUS-.../x", or relative to the directory
 * set by chdir) map to files under the card directory: sdmc:/3ds/dotr/mc0 on the 3DS, --mc DIR on
 * macOS (no card without it, so the scripted test runs stay as they were). */
#include "memcard.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#define MC_NOENTRY (-4)
#define MC_DENIED (-5)
#define MC_FILES 8

const char *dotr_mc_dir;
static char cwd[256] = "/";
static FILE *files[MC_FILES];

/* Resolve a card path against the current directory into "<card dir>/<path>"; 0 on a bad path. */
static int resolve(const char *name, char *out, size_t size)
{
    char path[256];
    if (name[0] == '/')
        snprintf(path, sizeof path, "%s", name);
    else
        snprintf(path, sizeof path, "%s/%s", cwd, name);
    /* normalize: drop empty and "." components, apply "..", refuse to climb above the root */
    char norm[256] = "";
    size_t n = 0;
    for (char *c = strtok(path, "/"); c; c = strtok(NULL, "/")) {
        if (!strcmp(c, "."))
            continue;
        if (!strcmp(c, "..")) {
            char *slash = strrchr(norm, '/');
            if (!slash)
                return 0;
            *slash = 0;
            n = strlen(norm);
            continue;
        }
        n += (size_t)snprintf(norm + n, sizeof norm - n, "/%s", c);
        if (n >= sizeof norm)
            return 0;
    }
    return snprintf(out, size, "%s%s", dotr_mc_dir, norm) < (int)size;
}

static int is_dir(const char *host)
{
    struct stat st;
    return stat(host, &st) == 0 && S_ISDIR(st.st_mode);
}

/* '*' and '?' wildcards, as libmc's getdir accepts in the last path component */
static int match(const char *pat, const char *s)
{
    if (*pat == 0)
        return *s == 0;
    if (*pat == '*')
        return match(pat + 1, s) || (*s && match(pat, s + 1));
    return *s && (*pat == '?' || *pat == *s) && match(pat + 1, s + 1);
}

/* One sceMcTblGetDir entry (64 bytes): create and modify times (8 each), size, attributes,
 * reserved words, then the name. */
static void dir_entry(uint8_t *e, const char *name, const char *host)
{
    struct stat st;
    memset(e, 0, 64);
    if (stat(host, &st) != 0)
        return;
    uint32_t size = S_ISDIR(st.st_mode) ? 0 : (uint32_t)st.st_size;
    uint16_t attr = S_ISDIR(st.st_mode) ? 0x8427 : 0x8497; /* exists, closed, rwx, dir / file */
    memcpy(e + 16, &size, 4);
    memcpy(e + 20, &attr, 2);
    snprintf((char *)e + 32, 32, "%s", name);
}

int dotr_mc_present(int port) { return port == 0 && dotr_mc_dir != NULL; }

int dotr_mc_open(int port, const char *name, int mode)
{
    char host[512];
    if (!dotr_mc_present(port) || !resolve(name, host, sizeof host))
        return MC_NOENTRY;
    int fd = 0;
    while (fd < MC_FILES && files[fd])
        fd++;
    if (fd == MC_FILES)
        return -7; /* too many open files */
    int access = mode & 3, create = (mode & 0x200) != 0;
    FILE *f = fopen(host, access == 1 ? "rb" : "r+b");
    if (!f && create)
        f = fopen(host, "w+b");
    if (!f)
        return is_dir(host) ? MC_DENIED : MC_NOENTRY;
    files[fd] = f;
    return fd;
}

int dotr_mc_close(int fd)
{
    if (fd < 0 || fd >= MC_FILES || !files[fd])
        return MC_NOENTRY;
    fclose(files[fd]);
    files[fd] = NULL;
    return 0;
}

int dotr_mc_seek(int fd, int offset, int origin)
{
    if (fd < 0 || fd >= MC_FILES || !files[fd])
        return MC_NOENTRY;
    fseek(files[fd], offset, origin == 1 ? SEEK_CUR : origin == 2 ? SEEK_END : SEEK_SET);
    return (int)ftell(files[fd]);
}

int dotr_mc_read(int fd, void *buffer, int size)
{
    if (fd < 0 || fd >= MC_FILES || !files[fd] || size < 0)
        return MC_NOENTRY;
    return (int)fread(buffer, 1, (size_t)size, files[fd]);
}

int dotr_mc_write(int fd, const void *buffer, int size)
{
    if (fd < 0 || fd >= MC_FILES || !files[fd] || size < 0)
        return MC_NOENTRY;
    return (int)fwrite(buffer, 1, (size_t)size, files[fd]);
}

int dotr_mc_flush(int fd)
{
    if (fd < 0 || fd >= MC_FILES || !files[fd])
        return MC_NOENTRY;
    fflush(files[fd]);
    return 0;
}

int dotr_mc_mkdir(int port, const char *name)
{
    char host[512];
    if (!dotr_mc_present(port) || !resolve(name, host, sizeof host))
        return MC_NOENTRY;
    if (is_dir(host))
        return MC_NOENTRY; /* libmc: the directory exists */
    mkdir(dotr_mc_dir, 0777); /* the card itself, on first use */
    return mkdir(host, 0777) == 0 ? 0 : MC_NOENTRY;
}

int dotr_mc_chdir(int port, const char *name)
{
    char host[512];
    if (!dotr_mc_present(port) || !resolve(name, host, sizeof host) || !is_dir(host))
        return MC_NOENTRY;
    snprintf(cwd, sizeof cwd, "%s", host + strlen(dotr_mc_dir));
    if (!cwd[0])
        snprintf(cwd, sizeof cwd, "/");
    return 0;
}

int dotr_mc_getdir(int port, const char *name, int maxent, uint8_t *table)
{
    char host[512];
    if (!dotr_mc_present(port) || !resolve(name, host, sizeof host))
        return MC_NOENTRY;
    char *slash = strrchr(host, '/');
    if (!slash)
        return MC_NOENTRY;
    char pattern[64];
    snprintf(pattern, sizeof pattern, "%s", slash + 1);
    *slash = 0;
    DIR *d = opendir(host);
    if (!d)
        return MC_NOENTRY;
    int count = 0;
    struct dirent *de;
    while ((de = readdir(d)) && count < maxent) {
        if (de->d_name[0] == '.' || !match(pattern, de->d_name))
            continue;
        char full[768];
        snprintf(full, sizeof full, "%s/%s", host, de->d_name);
        if (table)
            dir_entry(table + 64 * count, de->d_name, full);
        count++;
    }
    closedir(d);
    return count;
}
