/* disk.h - a pretend disk: numbered blocks of 4096 bytes (OSTEP ch 36, 37).
 *
 * Two promises a disk makes, and one it does not:
 *   - a block you read back is what was written there (usually, see ch 44)
 *   - after disk_flush() returns, earlier writes survive a power cut
 *   - between two flushes, writes may reach the disk in ANY order
 */
#ifndef DISK_H
#define DISK_H
#include <stdint.h>

#define BLOCK 4096

int  disk_create(const char *path, uint32_t blocks);    /* 0 or -errno */
int  disk_open(const char *path);
void disk_use_memory(uint8_t *bytes, uint32_t blocks);  /* for the crash tests */
void disk_close(void);
uint32_t disk_blocks(void);

void disk_read(uint32_t block, void *buf);
void disk_write(uint32_t block, const void *buf);
void disk_flush(void);

/* The crash tester listens here. block = UINT32_MAX means "flush". */
extern void (*disk_spy)(uint32_t block, const void *buf);
extern unsigned long disk_written, disk_flushes;        /* for the measurements */
#endif
