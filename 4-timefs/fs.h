/* fs.h - the shape of the file system on disk, and what it can do.
 *
 *   block 0, 1        superblocks, written in turns. The one with the higher
 *                     `seq` and a correct checksum is the truth.
 *   everything else   data, pointers, inodes, in no fixed place
 *
 *   superblock --> list of snapshots --> root block --> inode table --> inode --> data
 *
 * The one rule: a block that is in use is NEVER overwritten. Changing a file
 * writes the new version somewhere else, then new pointers to it, all the way
 * up, and last of all a new superblock. (OSTEP ch 43, "log-structured", and
 * the copy-on-write idea at the end of ch 42.) The old tree stays complete on
 * the disk. That is where both the crash safety and the time travel come from.
 */
#ifndef FS_H
#define FS_H
#include <stdint.h>
#include <sys/types.h>
#include "disk.h"

/* A pointer to a block also says what the block must look like. A checksum
 * stored next to the data would miss a write that never happened. This one
 * does not, because it lives in the parent (OSTEP ch 44.6). */
typedef struct { uint32_t block, crc; } ptr;            /* block 0 = a hole */

#define DIRECT 10
#define PTRS   (BLOCK / sizeof(ptr))                    /* 512 */
typedef struct {                                        /* 128 bytes (OSTEP ch 40.3) */
    uint32_t mode, links;                               /* mode 0 = this inode is free */
    uint64_t size;
    int64_t  mtime, ctime;                              /* nanoseconds */
    ptr direct[DIRECT], single, dbl;                    /* the multi-level index */
} inode;
#define INODES (BLOCK / sizeof(inode))                  /* 32 per block */
#define MAX_FILE ((uint64_t)(DIRECT + PTRS + PTRS * PTRS) * BLOCK)     /* about 1 GB */

#define NAME_MAX_ 122
typedef struct { uint32_t ino; uint8_t type, len; char name[NAME_MAX_]; } dirent_;     /* 128 bytes */

typedef struct { uint64_t txn; int64_t time; ptr root; } snapshot;
typedef struct { uint32_t magic, unused; uint64_t txn; inode table; } rootblock;

#define SNAPSHOTS 160
typedef struct {
    uint32_t magic, crc;
    uint64_t seq, txn;
    uint32_t blocks, nsnaps;
    snapshot snaps[SNAPSHOTS];                          /* oldest first; the last is the current state */
} superblock;

#define ROOT_INO 1

/* All functions return 0 (or a count) on success and -errno on failure. */
int  fs_format(void);                                   /* the disk must be open already */
int  fs_open(void);
int  fs_commit(int even_if_unchanged);                  /* make everything so far permanent */
void fs_close(void);

/* Reading works on any version: pass the inode table of that version. */
extern inode fs_now;                                    /* the inode table as it is now */
extern superblock fs_super;
int  fs_snapshot_table(uint64_t txn, inode *table);
int  fs_inode(const inode *table, uint32_t ino, inode *out);
ssize_t fs_read(const inode *file, uint64_t off, void *buf, size_t len);
int  fs_lookup(const inode *dir, const char *name, dirent_ *out);
int  fs_dir_entry(const inode *dir, uint64_t index, dirent_ *out);      /* 1 = entry, 0 = empty slot, -ENOENT = end */

/* Writing works on the current version only. */
ssize_t fs_write(uint32_t ino, uint64_t off, const void *buf, size_t len);
int  fs_truncate(uint32_t ino, uint64_t size);
int  fs_set_mode(uint32_t ino, uint32_t mode);
int  fs_set_mtime(uint32_t ino, int64_t t);
int  fs_create(uint32_t dir, const char *name, uint32_t mode, uint32_t *ino);
int  fs_link(uint32_t dir, const char *name, uint32_t ino);
int  fs_unlink(uint32_t dir, const char *name, int want_dir, uint32_t *ino);
int  fs_rename(uint32_t dir1, const char *name1, uint32_t dir2, const char *name2, int no_replace, uint32_t *replaced);
int  fs_drop_if_unused(uint32_t ino);                   /* free an inode nobody links to any more */

int64_t  fs_time(void);
uint32_t fs_free_blocks(void);
int  fs_dirty(void);                                    /* is there anything to commit? */

/* Call `changed` for every inode that differs between two versions. */
int  fs_diff(const inode *a, const inode *b, void (*changed)(uint32_t ino, const inode *was, const inode *is));
/* Read every block of every version and compare checksums. Returns how many are bad. */
long fs_scrub(long *checked, void (*report)(uint64_t txn, uint32_t ino, uint32_t block));

/* Switches that break the file system on purpose. The crash tester must notice
 * every one of them, otherwise the tester proves nothing. */
typedef struct { int no_flush_before_super, reuse_too_early, trust_super; } sabotage;
extern sabotage fs_sabotage;
#endif
