#ifndef TOTK_PCACHE_FLUSH_H
#define TOTK_PCACHE_FLUSH_H

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* Crash-safe atomic write: write tmp -> fsync(tmp) -> rename -> fsync(dir). */
static inline int totk_pcache_atomic_write(const char *target_path,
                                           const char *dir_path,
                                           const void *data,
                                           size_t size) {
    if (!target_path || !dir_path || (!data && size > 0)) return -1;
    char tmp_path[512];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", target_path);
    if (n <= 0 || (size_t)n >= sizeof(tmp_path)) return -1;

    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;

    const unsigned char *p = (const unsigned char *)data;
    size_t written = 0;
    while (written < size) {
        ssize_t w = write(fd, p + written, size - written);
        if (w <= 0) { close(fd); unlink(tmp_path); return -1; }
        written += (size_t)w;
    }
    if (fsync(fd) != 0) { close(fd); unlink(tmp_path); return -1; }
    if (close(fd) != 0) { unlink(tmp_path); return -1; }

    if (rename(tmp_path, target_path) != 0) { unlink(tmp_path); return -1; }

    int dfd = open(dir_path, O_RDONLY | O_DIRECTORY);
    if (dfd >= 0) {
        (void)fsync(dfd);
        close(dfd);
    }
    return 0;
}

#endif /* TOTK_PCACHE_FLUSH_H */
