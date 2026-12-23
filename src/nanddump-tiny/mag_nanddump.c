/*
 * Compact bad-block-aware NAND MTD dumper for MAG254 (Linux 2.6.32 SH4).
 * Compatible with tools/mag_backup.py: supports -q (quiet), -o (omit OOB), -f <out>.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <mtd/mtd-user.h>

static void usage(const char *prog) {
    fprintf(stderr, "Usage: %s [-q] [-o] [-f FILE] /dev/mtdX\n", prog);
}

int main(int argc, char **argv) {
    int quiet = 0;
    const char *out_path = NULL;
    const char *dev_path = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-q") == 0) {
            quiet = 1;
        } else if (strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "--omitoob") == 0) {
            /* Default behavior omits OOB */
        } else if (strcmp(argv[i], "-f") == 0 && i + 1 < argc) {
            out_path = argv[++i];
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else if (argv[i][0] != '-') {
            dev_path = argv[i];
        }
    }

    if (!dev_path) {
        usage(argv[0]);
        return 1;
    }

    int fd = open(dev_path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "nanddump: cannot open %s: %s\n", dev_path, strerror(errno));
        return 1;
    }

    struct mtd_info_user mi;
    memset(&mi, 0, sizeof(mi));
    if (ioctl(fd, MEMGETINFO, &mi) != 0) {
        fprintf(stderr, "nanddump: MEMGETINFO failed on %s: %s\n", dev_path, strerror(errno));
        close(fd);
        return 1;
    }

    int out_fd = STDOUT_FILENO;
    if (out_path && strcmp(out_path, "-") != 0) {
        out_fd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (out_fd < 0) {
            fprintf(stderr, "nanddump: cannot open output %s: %s\n", out_path, strerror(errno));
            close(fd);
            return 1;
        }
    }

    uint32_t bs = mi.writesize ? mi.writesize : 2048;
    uint32_t eb = mi.erasesize ? mi.erasesize : 131072;
    uint8_t *buf = malloc(bs);
    if (!buf) {
        fprintf(stderr, "nanddump: OOM\n");
        close(fd);
        return 1;
    }

    if (!quiet) {
        fprintf(stderr, "nanddump: %s size=0x%x erasesize=0x%x writesize=0x%x type=%u\n",
                dev_path, mi.size, eb, bs, mi.type);
    }

    uint64_t ofs = 0;
    while (ofs < (uint64_t)mi.size) {
        if ((ofs % eb) == 0 && mi.type == MTD_NANDFLASH) {
            long long bad_ofs = (long long)ofs;
            int bad = ioctl(fd, MEMGETBADBLOCK, &bad_ofs);
            if (bad > 0) {
                if (!quiet) {
                    fprintf(stderr, "nanddump: skipping bad block at 0x%llx\n",
                            (unsigned long long)ofs);
                }
                ofs += eb;
                continue;
            }
        }
        if (lseek(fd, (off_t)ofs, SEEK_SET) == (off_t)-1) {
            fprintf(stderr, "nanddump: lseek failed at 0x%llx: %s\n",
                    (unsigned long long)ofs, strerror(errno));
            free(buf);
            close(fd);
            return 1;
        }
        uint32_t to_read = bs;
        if (ofs + to_read > (uint64_t)mi.size) {
            to_read = (uint32_t)((uint64_t)mi.size - ofs);
        }
        ssize_t n = read(fd, buf, to_read);
        if (n <= 0) {
            fprintf(stderr, "nanddump: read error at 0x%llx: %s\n",
                    (unsigned long long)ofs, strerror(errno));
            free(buf);
            close(fd);
            return 1;
        }
        ssize_t written = 0;
        while (written < n) {
            ssize_t w = write(out_fd, buf + written, (size_t)(n - written));
            if (w <= 0) {
                fprintf(stderr, "nanddump: write error: %s\n", strerror(errno));
                free(buf);
                close(fd);
                return 1;
            }
            written += w;
        }
        ofs += (uint64_t)n;
    }

    free(buf);
    if (out_fd != STDOUT_FILENO) close(out_fd);
    close(fd);
    return 0;
}
