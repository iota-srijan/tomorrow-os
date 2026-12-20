/* disk.c - see disk.h */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include "disk.h"

void (*disk_spy)(uint32_t block, const void *buf);
unsigned long disk_written, disk_flushes;

static int fd = -1;
static uint8_t *memory;
static uint32_t nblocks;

static void die(const char *what) { perror(what); exit(1); }

int disk_create(const char *path, uint32_t blocks) {
    int f = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);    /* never overwrite an existing image */
    if (f < 0) return -errno;
    if (ftruncate(f, (off_t)blocks * BLOCK)) { int e = errno; close(f); return -e; }
    close(f);
    return disk_open(path);
}

int disk_open(const char *path) {
    struct stat st;
    fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) return -errno;
    if (flock(fd, LOCK_EX | LOCK_NB)) { close(fd); fd = -1; return -EBUSY; }    /* mounted twice = destroyed */
    if (fstat(fd, &st)) return -errno;
    nblocks = (uint32_t)(st.st_size / BLOCK);
    memory = NULL;
    return 0;
}

void disk_use_memory(uint8_t *bytes, uint32_t blocks) { memory = bytes; nblocks = blocks; fd = -1; }
void disk_close(void) { if (fd >= 0) close(fd); fd = -1; memory = NULL; }
uint32_t disk_blocks(void) { return nblocks; }

void disk_read(uint32_t b, void *buf) {
    if (b >= nblocks) { memset(buf, 0, BLOCK); return; }    /* a damaged pointer; the checksum will object */
    if (memory) { memcpy(buf, memory + (size_t)b * BLOCK, BLOCK); return; }
    if (pread(fd, buf, BLOCK, (off_t)b * BLOCK) != BLOCK) die("disk read");
}

void disk_write(uint32_t b, const void *buf) {
    if (b >= nblocks) { fprintf(stderr, "write outside the disk\n"); abort(); }
    disk_written++;
    if (disk_spy) disk_spy(b, buf);
    if (memory) { memcpy(memory + (size_t)b * BLOCK, buf, BLOCK); return; }
    if (pwrite(fd, buf, BLOCK, (off_t)b * BLOCK) != BLOCK) die("disk write");
}

void disk_flush(void) {
    disk_flushes++;
    if (disk_spy) disk_spy(UINT32_MAX, NULL);
    if (!memory && fdatasync(fd)) die("disk flush");
}
