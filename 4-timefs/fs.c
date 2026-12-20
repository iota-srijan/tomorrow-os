/* fs.c - the file system itself. It knows nothing about FUSE or mounting.
 *
 * Reading order: parts 1 to 9 below, top to bottom. If you read only one
 * part, read part 4 (commit).
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include "fs.h"

#define MAGIC 0x454d4954u            /* "TIME" */
#define KEEP_SNAPSHOTS 2             /* never drop below this many */
#define RESERVE 64                   /* blocks only deletes may use: a full disk must still allow rm */
#define MAX_FRESH 4096               /* commit by itself after 16 MB of changes */

superblock fs_super;
inode fs_now;
sabotage fs_sabotage;

_Static_assert(sizeof(inode) == 128 && sizeof(dirent_) == 128 && sizeof(superblock) <= BLOCK, "disk layout");

/* ---------- part 1: checksums (OSTEP ch 44.3) ---------------------------- */

/* CRC32C, 8 bytes at a time. The CPU has an instruction for it. `n` must be a
 * multiple of 8, and it always is: we only check whole blocks. */
__attribute__((target("sse4.2")))
static uint32_t crc(const void *data, size_t n) {
    uint64_t c = ~0u, word;
    for (size_t i = 0; i < n; i += 8) {
        memcpy(&word, (const char *)data + i, 8);       /* not *(uint64_t *): the compiler may reorder that */
        c = __builtin_ia32_crc32di(c, word);
    }
    return ~(uint32_t)c;
}

/* ---------- part 2: blocks: free, in use, or fresh ------------------------ */

/* `fresh` blocks were allocated since the last commit. They exist only in
 * memory, nobody on the disk points to them, so they may still be changed.
 * Every other block in use belongs to a committed version and is read-only. */
static uint8_t **fresh;              /* fresh[b] = its contents, or NULL */
static uint8_t *in_use;
static uint32_t nblocks, nfree, nfresh, cursor;

uint32_t fs_free_blocks(void) { return nfree; }
int fs_dirty(void) { return nfresh > 0; }

/* Take the next free block after the previous one. Writes that happen
 * together therefore land together, which is the point of a log (ch 43.2). */
static uint32_t alloc_block(void) {
    if (!nfree) { fprintf(stderr, "bug: room() was not asked\n"); abort(); }
    do cursor = cursor + 1 < nblocks ? cursor + 1 : 2; while (in_use[cursor]);
    in_use[cursor] = 1; nfree--; nfresh++;
    fresh[cursor] = calloc(1, BLOCK);
    if (!fresh[cursor]) { perror("memory"); exit(1); }
    return cursor;
}
static void free_fresh(uint32_t b) {
    free(fresh[b]); fresh[b] = NULL; in_use[b] = 0; nfree++; nfresh--;
}

/* A small cache of verified blocks, so pointer blocks are not read again and
 * again. Each block has exactly one slot it can go to: no policy at all.
 * The checksum is part of the key, because block numbers are used again. */
#define CACHE 1024
typedef struct { ptr key; uint8_t data[BLOCK]; } cached;
static cached *cache;

/* The contents of a block, or NULL if the disk gave us something else than
 * we wrote. The result is valid until the next call. */
static const uint8_t *read_block(ptr p) {
    if (p.block >= nblocks || p.block < 2) return NULL;
    if (fresh[p.block]) return fresh[p.block];
    cached *c = &cache[p.block % CACHE];
    if (c->key.block != p.block || c->key.crc != p.crc) {
        c->key = (ptr){ 0, 0 };
        disk_read(p.block, c->data);
        if (crc(c->data, BLOCK) != p.crc) return NULL;
        c->key = p;
    }
    return c->data;
}

/* Copy-on-write. Make the block behind *p changeable and return its contents.
 * If it belongs to an old version, *p moves to a fresh copy and the old block
 * stays as it was. `*p` itself must be in changeable memory. */
static uint8_t *own(ptr *p, int need_old) {
    if (p->block && fresh[p->block]) return fresh[p->block];
    const uint8_t *old = NULL;
    if (p->block && need_old && !(old = read_block(*p))) return NULL;
    uint32_t b = alloc_block();
    if (old) memcpy(fresh[b], old, BLOCK);
    *p = (ptr){ b, 0 };                                 /* the checksum comes at commit time */
    return fresh[b];
}

/* ---------- part 3: from (file, block number) to a block (ch 40.3) -------- */

static int table_entry(ptr t, uint64_t i, ptr *out) {
    if (!t.block) { *out = (ptr){ 0, 0 }; return 0; }
    const uint8_t *b = read_block(t);
    if (!b) return -EIO;
    *out = ((const ptr *)b)[i];
    return 0;
}

static int find_block(const inode *f, uint64_t n, ptr *out) {
    if (n < DIRECT) { *out = f->direct[n]; return 0; }
    n -= DIRECT;
    if (n < PTRS) return table_entry(f->single, n, out);
    n -= PTRS;
    ptr middle;
    int r = table_entry(f->dbl, n / PTRS, &middle);
    return r ? r : table_entry(middle, n % PTRS, out);
}

/* The same walk, but every block on the way becomes ours to change. */
static uint8_t *own_file_block(inode *f, uint64_t n, int need_old) {
    if (n < DIRECT) return own(&f->direct[n], need_old);
    n -= DIRECT;
    ptr *t;
    if (n < PTRS) t = (ptr *)own(&f->single, 1);
    else {
        n -= PTRS;
        t = (ptr *)own(&f->dbl, 1);
        if (t) t = (ptr *)own(&t[n / PTRS], 1);
        n %= PTRS;
    }
    return t ? own(&t[n], need_old) : NULL;
}

/* Inodes live in a file of their own, the inode table. Nice consequence: it
 * grows by itself, and changing an inode is copy-on-write like everything. */
int fs_inode(const inode *table, uint32_t ino, inode *out) {
    ptr p;
    if (!ino || (uint64_t)ino * sizeof(inode) >= table->size) return -ENOENT;
    int r = find_block(table, ino / INODES, &p);
    if (r) return r;
    if (!p.block) return -ENOENT;
    const uint8_t *b = read_block(p);
    if (!b) return -EIO;
    *out = ((const inode *)b)[ino % INODES];
    return out->mode ? 0 : -ENOENT;
}
static inode *own_inode(uint32_t ino) {
    uint8_t *b = own_file_block(&fs_now, ino / INODES, 1);
    return b ? &((inode *)b)[ino % INODES] : NULL;
}

/* ---------- part 4: commit (OSTEP ch 42 and 43) --------------------------- */

int64_t fs_time(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

/* Write the fresh blocks below *p, children first, because a parent holds
 * the checksums of its children. An old block cannot have fresh children,
 * so we never visit anything that did not change. */
enum { DATA, INODE_BLOCK };          /* what the blocks of a file contain */
static void seal_file(inode *f, int holds);
static void seal(ptr *p, int level, int holds) {
    if (!p->block || !fresh[p->block]) return;
    uint8_t *b = fresh[p->block];
    if (level > 0)
        for (size_t i = 0; i < PTRS; i++) seal(&((ptr *)b)[i], level - 1, holds);
    else if (holds == INODE_BLOCK)
        for (size_t i = 0; i < INODES; i++) seal_file(&((inode *)b)[i], DATA);
    p->crc = crc(b, BLOCK);
    disk_write(p->block, b);
}
static void seal_file(inode *f, int holds) {
    for (int i = 0; i < DIRECT; i++) seal(&f->direct[i], 0, holds);
    seal(&f->single, 1, holds);
    seal(&f->dbl, 2, holds);
}

static void write_super(void) {
    uint8_t b[BLOCK] = { 0 };
    fs_super.seq++;
    fs_super.crc = 0;
    memcpy(b, &fs_super, sizeof fs_super);
    ((superblock *)b)->crc = crc(b, BLOCK);
    disk_write(fs_super.seq % 2, b);                    /* the other slot still holds the previous truth */
    disk_flush();
}

/* Too many snapshots: give up the one we will miss least. That is the one with
 * close neighbours, judged relative to its age. The result: one per second for
 * the last minutes, one per hour for last week. */
static void thin_out(void) {
    int64_t now = fs_time();
    uint32_t victim = 1; double best = 1e300;
    for (uint32_t i = 1; i + KEEP_SNAPSHOTS < fs_super.nsnaps; i++) {
        snapshot *s = &fs_super.snaps[i];
        double gap = (double)(s[1].time - s[-1].time) / (double)(now - s->time + 1);
        if (gap < best) { best = gap; victim = i; }
    }
    fs_super.nsnaps--;
    memmove(&fs_super.snaps[victim], &fs_super.snaps[victim + 1], (fs_super.nsnaps - victim) * sizeof(snapshot));
}

/* The moment of truth.
 *   1. write all fresh blocks to places nobody uses       (a crash here: nothing happened)
 *   2. flush                                              (now they are really there)
 *   3. write one superblock that points to the new tree   (a crash here: old or new, both fine)
 *   4. flush
 * There is no state in which half of the changes are visible. */
int fs_commit(int even_if_unchanged) {
    if (!nfresh && !even_if_unchanged) return 0;
    seal_file(&fs_now, INODE_BLOCK);

    ptr root = { alloc_block(), 0 };
    rootblock *r = (rootblock *)fresh[root.block];
    r->magic = MAGIC; r->txn = ++fs_super.txn; r->table = fs_now;
    root.crc = crc(r, BLOCK);
    disk_write(root.block, r);
    if (!fs_sabotage.no_flush_before_super) disk_flush();

    if (fs_super.nsnaps == SNAPSHOTS) thin_out();
    int64_t t = fs_time();
    if (fs_super.nsnaps && t <= fs_super.snaps[fs_super.nsnaps - 1].time) t = fs_super.snaps[fs_super.nsnaps - 1].time + 1;
    fs_super.snaps[fs_super.nsnaps++] = (snapshot){ fs_super.txn, t, root };
    write_super();

    for (uint32_t b = 2; b < nblocks && nfresh; b++)    /* from now on these are read-only too */
        if (fresh[b]) { free(fresh[b]); fresh[b] = NULL; nfresh--; }
    return 0;
}

/* ---------- part 5: the cleaner (OSTEP ch 43.9 to 43.11) ------------------ */

/* Which blocks are garbage? The ones no version can reach. So: start at every
 * snapshot, mark what is reachable, and the rest is free. It is exactly the
 * mark-and-sweep that a Java garbage collector does with objects. */
static long damaged;
static void mark_file(const inode *f, int holds);
static void mark(ptr p, int level, int holds) {
    if (!p.block || p.block >= nblocks || in_use[p.block]) return;  /* seen already: shared between versions */
    in_use[p.block] = 1; nfree--;
    if (level == 0 && holds == DATA) return;
    const uint8_t *b = read_block(p);
    if (!b) { damaged++; return; }
    _Alignas(8) uint8_t copy[BLOCK];                    /* the cache slot may be reused below us */
    memcpy(copy, b, BLOCK);
    if (level > 0) for (size_t i = 0; i < PTRS; i++) mark(((ptr *)copy)[i], level - 1, holds);
    else           for (size_t i = 0; i < INODES; i++) mark_file(&((inode *)copy)[i], DATA);
}
static void mark_file(const inode *f, int holds) {
    for (int i = 0; i < DIRECT; i++) mark(f->direct[i], 0, holds);
    mark(f->single, 1, holds);
    mark(f->dbl, 2, holds);
}
static void sweep(void) {
    nfree = nblocks - 2;
    for (uint32_t b = 0; b < nblocks; b++) {
        in_use[b] = b < 2 || fresh[b];
        if (b >= 2 && fresh[b]) nfree--;
    }
    for (uint32_t i = fs_super.nsnaps; i-- > 0; ) {
        ptr root = fs_super.snaps[i].root;
        if (root.block < 2 || root.block >= nblocks || in_use[root.block]) continue;
        in_use[root.block] = 1; nfree--;
        const uint8_t *b = read_block(root);
        if (!b) { damaged++; continue; }
        inode table = ((const rootblock *)b)->table;
        mark_file(&table, INODE_BLOCK);
    }
}

/* Forget the older half of history and collect its blocks. The order matters:
 * the disk must stop promising the old versions BEFORE their blocks are used
 * for something else. */
static int make_room(void) {
    uint32_t before = nfree;
    for (int round = 0; round < 3; round++) {
        fs_commit(1);
        uint32_t keep = fs_super.nsnaps - fs_super.nsnaps / 2;
        if (keep < KEEP_SNAPSHOTS) keep = KEEP_SNAPSHOTS;
        if (keep < fs_super.nsnaps) {
            memmove(fs_super.snaps, fs_super.snaps + fs_super.nsnaps - keep, keep * sizeof(snapshot));
            fs_super.nsnaps = keep;
            if (!fs_sabotage.reuse_too_early) write_super();
        }
        sweep();
        if (nfree > before) return 1;
    }
    return 0;
}

/* Every change asks for room first, so it can never fail halfway. */
static int room(uint64_t blocks, int deleting) {
    if (nfresh > MAX_FRESH) fs_commit(0);
    while (nfree < blocks + 16 + (deleting ? 0 : RESERVE))
        if (!make_room()) return -ENOSPC;
    return 0;
}

/* ---------- part 6: starting up ------------------------------------------- */

void fs_close(void) {
    if (fresh) for (uint32_t b = 0; b < nblocks; b++) free(fresh[b]);
    free(fresh); free(in_use); free(cache);
    fresh = NULL; in_use = NULL; cache = NULL;
}
static void start(void) {
    fs_close();
    nblocks = disk_blocks();
    fresh = calloc(nblocks, sizeof *fresh);
    in_use = calloc(nblocks, 1);
    cache = calloc(CACHE, sizeof *cache);
    if (!fresh || !in_use || !cache) { perror("memory"); exit(1); }
    nfresh = 0; cursor = 1; damaged = 0;
}

int fs_format(void) {
    if (disk_blocks() < 256) return -EINVAL;
    start();
    memset(&fs_super, 0, sizeof fs_super);
    fs_super.magic = MAGIC; fs_super.blocks = nblocks;
    fs_now = (inode){ .size = BLOCK };
    sweep();
    inode *root = own_inode(ROOT_INO);
    *root = (inode){ .mode = S_IFDIR | 0755, .links = 2, .mtime = fs_time(), .ctime = fs_time() };
    return fs_commit(1);
}

static int super_ok(const uint8_t *b) {
    _Alignas(8) uint8_t copy[BLOCK];
    memcpy(copy, b, BLOCK);
    superblock *s = (superblock *)copy;
    uint32_t stored = s->crc;
    s->crc = 0;
    return s->magic == MAGIC && s->blocks == nblocks && s->nsnaps >= 1 && s->nsnaps <= SNAPSHOTS
        && (fs_sabotage.trust_super || stored == crc(copy, BLOCK));
}

/* After a crash there is nothing to repair and no journal to replay. Take the
 * newest superblock that is complete, and everything below it is complete too. */
int fs_open(void) {
    _Alignas(8) uint8_t b[2][BLOCK];
    start();
    disk_read(0, b[0]); disk_read(1, b[1]);
    int ok0 = super_ok(b[0]), ok1 = super_ok(b[1]);
    if (!ok0 && !ok1) return -EINVAL;
    int newest = !ok0 || (ok1 && ((superblock *)b[1])->seq > ((superblock *)b[0])->seq);
    memcpy(&fs_super, b[newest], sizeof fs_super);
    int r = fs_snapshot_table(fs_super.txn, &fs_now);
    if (r) return r;
    sweep();
    if (damaged) fprintf(stderr, "timefs: %ld damaged blocks found while mounting, run 'check'\n", damaged);
    /* Files that were deleted while still open when the power went out. */
    for (uint32_t i = 1; (uint64_t)i * sizeof(inode) < fs_now.size; i++) fs_drop_if_unused(i);
    return 0;
}

int fs_snapshot_table(uint64_t txn, inode *table) {
    for (uint32_t i = fs_super.nsnaps; i-- > 0; )
        if (fs_super.snaps[i].txn == txn) {
            const rootblock *r = (const rootblock *)read_block(fs_super.snaps[i].root);
            if (!r || r->magic != MAGIC || r->txn != txn) return -EIO;
            *table = r->table;
            return 0;
        }
    return -ENOENT;
}

/* ---------- part 7: files -------------------------------------------------- */

ssize_t fs_read(const inode *f, uint64_t off, void *buf, size_t len) {
    if (off >= f->size) return 0;
    if (len > f->size - off) len = f->size - off;
    for (size_t done = 0; done < len; ) {
        uint64_t n = (off + done) / BLOCK;
        size_t at = (off + done) % BLOCK, part = BLOCK - at;
        if (part > len - done) part = len - done;
        ptr p;
        int r = find_block(f, n, &p);
        if (r) return r;
        if (!p.block) memset((char *)buf + done, 0, part);      /* a hole reads as zeros */
        else {
            const uint8_t *b = read_block(p);
            if (!b) return -EIO;                        /* better no answer than a wrong one */
            memcpy((char *)buf + done, b + at, part);
        }
        done += part;
    }
    return (ssize_t)len;
}

static void touch(inode *f) { f->mtime = f->ctime = fs_time(); }

static ssize_t write_bytes(inode *f, uint64_t off, const void *buf, size_t len) {
    for (size_t done = 0; done < len; ) {
        uint64_t n = (off + done) / BLOCK;
        size_t at = (off + done) % BLOCK, part = BLOCK - at;
        if (part > len - done) part = len - done;
        uint8_t *b = own_file_block(f, n, part < BLOCK);
        if (!b) return -EIO;
        memcpy(b + at, (const char *)buf + done, part);
        done += part;
        if (off + done > f->size) f->size = off + done;
    }
    return (ssize_t)len;
}

ssize_t fs_write(uint32_t ino, uint64_t off, const void *buf, size_t len) {
    if (off + len > MAX_FILE) return -EFBIG;
    int r = room(len / BLOCK + 2, 0);
    if (r) return r;
    inode *f = own_inode(ino);
    if (!f) return -EIO;
    ssize_t n = write_bytes(f, off, buf, len);
    touch(f);
    return n;
}

/* Let go of a subtree. Fresh blocks become free at once. Older ones are still
 * part of a snapshot, so the cleaner decides about them later. */
static void let_go(ptr *p, int level) {
    if (p->block && fresh[p->block]) {
        if (level > 0) for (size_t i = 0; i < PTRS; i++) let_go(&((ptr *)fresh[p->block])[i], level - 1);
        free_fresh(p->block);
    }
    *p = (ptr){ 0, 0 };
}
/* Keep only the first `keep` data blocks below *p. */
static int cut(ptr *p, int level, uint64_t keep) {
    static const uint64_t below[] = { 1, 1, PTRS };     /* data blocks under one entry, per level */
    if (!p->block) return 0;
    if (keep == 0) { let_go(p, level); return 0; }
    if (level == 0) return 0;
    ptr *t = (ptr *)own(p, 1);
    if (!t) return -EIO;
    for (uint64_t i = 0; i < PTRS; i++) {
        uint64_t first = i * below[level], k = keep > first ? keep - first : 0;
        if (k >= below[level]) continue;                /* this child stays complete */
        int r = cut(&t[i], level - 1, k);
        if (r) return r;
    }
    return 0;
}
static int shrink(inode *f, uint64_t size) {
    uint64_t keep = (size + BLOCK - 1) / BLOCK;
    for (uint64_t i = keep; i < DIRECT; i++) let_go(&f->direct[i], 0);
    uint64_t s = keep > DIRECT ? keep - DIRECT : 0, d = s > PTRS ? s - PTRS : 0;
    int r = s < PTRS ? cut(&f->single, 1, s) : 0;
    if (!r) r = cut(&f->dbl, 2, d);
    if (!r && size % BLOCK) {                           /* old bytes must not come back if the file grows again */
        ptr p;
        r = find_block(f, size / BLOCK, &p);
        if (!r && p.block) {
            uint8_t *b = own_file_block(f, size / BLOCK, 1);
            if (b) memset(b + size % BLOCK, 0, BLOCK - size % BLOCK); else r = -EIO;
        }
    }
    return r;
}

int fs_truncate(uint32_t ino, uint64_t size) {
    if (size > MAX_FILE) return -EFBIG;
    inode old;
    int r = fs_inode(&fs_now, ino, &old);
    if (!r) r = room(8, size < old.size);
    if (r) return r;
    inode *f = own_inode(ino);
    if (!f) return -EIO;
    if (size < f->size) r = shrink(f, size);
    f->size = size;
    touch(f);
    return r;
}
int fs_set_mode(uint32_t ino, uint32_t mode) {
    int r = room(4, 1);
    if (r) return r;
    inode *f = own_inode(ino);
    if (!f) return -EIO;
    f->mode = (f->mode & S_IFMT) | (mode & 07777); f->ctime = fs_time();
    return 0;
}
int fs_set_mtime(uint32_t ino, int64_t t) {
    int r = room(4, 1);
    if (r) return r;
    inode *f = own_inode(ino);
    if (!f) return -EIO;
    f->mtime = t; f->ctime = fs_time();
    return 0;
}

/* ---------- part 8: directories (OSTEP ch 39 and 40.4) -------------------- */

/* A directory is a file full of (name, inode number) pairs. */
int fs_dir_entry(const inode *dir, uint64_t i, dirent_ *out) {
    ssize_t n = fs_read(dir, i * sizeof(dirent_), out, sizeof *out);
    if (n < 0) return (int)n;
    if (n == 0) return -ENOENT;
    return out->ino != 0;
}
/* Returns the slot number, or -ENOENT. *empty becomes the first unused slot. */
static int64_t search(const inode *dir, const char *name, dirent_ *out, uint64_t *empty) {
    size_t len = strlen(name);
    uint64_t i;
    int r, seen_empty = 0;
    for (i = 0; (r = fs_dir_entry(dir, i, out)) != -ENOENT; i++) {
        if (r < 0) return r;
        if (r && out->len == len && !memcmp(out->name, name, len)) return (int64_t)i;
        if (!r && empty && !seen_empty) { *empty = i; seen_empty = 1; }
    }
    if (empty && !seen_empty) *empty = i;
    return -ENOENT;
}
int fs_lookup(const inode *dir, const char *name, dirent_ *out) {
    int64_t r = search(dir, name, out, NULL);
    return r < 0 ? (int)r : 0;
}

static int put_entry(uint32_t dir, uint64_t slot, const char *name, uint32_t ino, uint32_t mode) {
    dirent_ e = { 0 };                                  /* ino 0 leaves the slot empty */
    if (ino) {
        e.ino = ino; e.type = (uint8_t)(mode >> 12); e.len = (uint8_t)strlen(name);
        memcpy(e.name, name, e.len);
    }
    inode *d = own_inode(dir);
    if (!d) return -EIO;
    ssize_t n = write_bytes(d, slot * sizeof e, &e, sizeof e);
    touch(d);
    return n < 0 ? (int)n : 0;
}
static int bad_name(const char *name) { return strlen(name) > NAME_MAX_ ? -ENAMETOOLONG : 0; }

static int64_t free_ino(void) {
    static uint32_t hint = ROOT_INO;
    uint32_t total = (uint32_t)(fs_now.size / sizeof(inode));
    for (uint32_t k = 1; k <= total; k++) {
        uint32_t i = (hint + k) % total;
        inode f;
        int r = i ? fs_inode(&fs_now, i, &f) : 0;
        if (r == -ENOENT) return hint = i;
        if (r) return r;
    }
    fs_now.size += BLOCK;                               /* the table is a file, so it can just grow */
    return hint = total;
}

int fs_create(uint32_t dir, const char *name, uint32_t mode, uint32_t *ino) {
    inode d; dirent_ e; uint64_t slot;
    int r = bad_name(name);
    if (!r) r = room(16, 0);
    if (!r) r = fs_inode(&fs_now, dir, &d);
    if (r) return r;
    if (!d.links) return -ENOENT;                       /* the directory was removed meanwhile */
    int64_t s = search(&d, name, &e, &slot);
    if (s != -ENOENT) return s < 0 ? (int)s : -EEXIST;
    int64_t i = free_ino();
    if (i < 0) return (int)i;
    inode *f = own_inode((uint32_t)i);
    if (!f) return -EIO;
    *f = (inode){ .mode = mode, .links = S_ISDIR(mode) ? 2 : 1 };
    touch(f);
    if (S_ISDIR(mode)) {                                /* the ".." of the child is a link to the parent */
        inode *p = own_inode(dir);
        if (!p) return -EIO;
        p->links++;
    }
    *ino = (uint32_t)i;
    return put_entry(dir, slot, name, *ino, mode);
}

int fs_link(uint32_t dir, const char *name, uint32_t ino) {
    inode d, f; dirent_ e; uint64_t slot;
    int r = bad_name(name);
    if (!r) r = room(16, 0);
    if (!r) r = fs_inode(&fs_now, dir, &d);
    if (!r) r = fs_inode(&fs_now, ino, &f);
    if (r) return r;
    if (S_ISDIR(f.mode)) return -EPERM;                 /* a loop in the tree would never be freed */
    int64_t s = search(&d, name, &e, &slot);
    if (s != -ENOENT) return s < 0 ? (int)s : -EEXIST;
    inode *w = own_inode(ino);
    if (!w) return -EIO;
    w->links++; w->ctime = fs_time();
    return put_entry(dir, slot, name, ino, f.mode);
}

static int dir_is_empty(const inode *d) {
    dirent_ e; int r;
    for (uint64_t i = 0; (r = fs_dir_entry(d, i, &e)) != -ENOENT; i++) if (r) return r < 0 ? r : 0;
    return 1;
}

static int remove_link(uint32_t dir, uint32_t ino) {    /* the entry is gone; adjust the counts */
    inode *f = own_inode(ino);
    if (!f) return -EIO;
    f->ctime = fs_time();
    if (!S_ISDIR(f->mode)) { f->links--; return 0; }
    f->links = 0;
    inode *p = own_inode(dir);
    if (!p) return -EIO;
    p->links--;
    return 0;
}

int fs_unlink(uint32_t dir, const char *name, int want_dir, uint32_t *ino) {
    inode d, f; dirent_ e;
    int r = room(12, 1);
    if (!r) r = fs_inode(&fs_now, dir, &d);
    if (r) return r;
    int64_t slot = search(&d, name, &e, NULL);
    if (slot < 0) return (int)slot;
    r = fs_inode(&fs_now, e.ino, &f);
    if (r) return r;
    if (want_dir && !S_ISDIR(f.mode)) return -ENOTDIR;
    if (!want_dir && S_ISDIR(f.mode)) return -EISDIR;
    if (want_dir) { r = dir_is_empty(&f); if (r <= 0) return r ? r : -ENOTEMPTY; }
    *ino = e.ino;
    r = put_entry(dir, (uint64_t)slot, "", 0, 0);
    return r ? r : remove_link(dir, e.ino);
}

/* The data goes away only when the last name AND the last user are gone.
 * The FUSE side calls this when the kernel has forgotten the file. */
int fs_drop_if_unused(uint32_t ino) {
    inode f;
    if (fs_inode(&fs_now, ino, &f) || f.links) return 0;
    int r = room(8, 1);
    if (r) return r;
    inode *w = own_inode(ino);
    if (!w) return -EIO;
    r = shrink(w, 0);
    *w = (inode){ 0 };
    return r;
}

/* Both directory changes are in the same commit, so after a crash the file has
 * its old name or its new name. Never both, never none. */
int fs_rename(uint32_t dir1, const char *name1, uint32_t dir2, const char *name2, int no_replace, uint32_t *replaced) {
    inode d1, d2, f, t; dirent_ e1, e2; uint64_t slot2;
    *replaced = 0;
    int r = bad_name(name2);
    if (!r) r = room(24, 0);
    if (!r) r = fs_inode(&fs_now, dir1, &d1);
    if (!r) r = fs_inode(&fs_now, dir2, &d2);
    if (r) return r;
    int64_t s1 = search(&d1, name1, &e1, NULL), s2 = search(&d2, name2, &e2, &slot2);
    if (s1 < 0) return (int)s1;
    if (s2 < 0 && s2 != -ENOENT) return (int)s2;
    if ((r = fs_inode(&fs_now, e1.ino, &f))) return r;
    uint32_t old = 0;
    if (s2 >= 0) {
        if (no_replace) return -EEXIST;
        if (e1.ino == e2.ino) return 0;                 /* two names of one file: POSIX says do nothing */
        if ((r = fs_inode(&fs_now, e2.ino, &t))) return r;
        if (S_ISDIR(t.mode) && !S_ISDIR(f.mode)) return -EISDIR;
        if (!S_ISDIR(t.mode) && S_ISDIR(f.mode)) return -ENOTDIR;
        if (S_ISDIR(t.mode)) { r = dir_is_empty(&t); if (r <= 0) return r ? r : -ENOTEMPTY; }
        slot2 = (uint64_t)s2;
        old = e2.ino;
    }
    if ((r = put_entry(dir2, slot2, name2, e1.ino, f.mode))) return r;
    if (old && (r = remove_link(dir2, old))) return r;
    *replaced = old;
    if ((r = put_entry(dir1, (uint64_t)s1, "", 0, 0))) return r;
    if (S_ISDIR(f.mode) && dir1 != dir2) {
        inode *a = own_inode(dir1);
        if (!a) return -EIO;
        a->links--;
        inode *b = own_inode(dir2);
        if (!b) return -EIO;
        b->links++;
    }
    return 0;
}

/* ---------- part 9: comparing versions, checking for damage --------------- */

/* Two versions share every block that did not change. So if two pointers are
 * equal, everything below them is equal, and we skip it without reading it.
 * (git compares commits the same way.) */
int fs_diff(const inode *a, const inode *b, void (*changed)(uint32_t, const inode *, const inode *)) {
    static const inode none[INODES];
    uint64_t blocks = (a->size > b->size ? a->size : b->size) / BLOCK;
    for (uint64_t n = 0; n < blocks; n++) {
        ptr p = { 0, 0 }, q = { 0, 0 };
        int r = n * BLOCK < a->size ? find_block(a, n, &p) : 0;
        if (!r && n * BLOCK < b->size) r = find_block(b, n, &q);
        if (r) return r;
        if (p.block == q.block && p.crc == q.crc) continue;
        inode was[INODES], is[INODES];
        const void *x = p.block ? (const void *)read_block(p) : none;
        if (!x) return -EIO;
        memcpy(was, x, BLOCK);
        x = q.block ? (const void *)read_block(q) : none;
        if (!x) return -EIO;
        memcpy(is, x, BLOCK);
        for (size_t i = 0; i < INODES; i++)
            if (memcmp(&was[i], &is[i], sizeof(inode))) changed((uint32_t)(n * INODES + i), &was[i], &is[i]);
    }
    return 0;
}

/* Disks lose bits silently, and nobody notices until the file is needed. So
 * read everything once in a while (OSTEP ch 44.7, "scrubbing"). */
static uint8_t *scrubbed;
static void (*scrub_report)(uint64_t, uint32_t, uint32_t);
static long scrub_checked, scrub_bad;
static void scrub_file(const inode *f, int holds, uint64_t txn, uint32_t ino);
static void scrub(ptr p, int level, int holds, uint64_t txn, uint32_t ino, uint64_t index) {
    static const uint64_t below[] = { 0, 1, PTRS };
    if (!p.block || (p.block < nblocks && scrubbed[p.block])) return;
    _Alignas(8) uint8_t copy[BLOCK];
    if (p.block < nblocks) scrubbed[p.block] = 1;
    disk_read(p.block, copy);
    scrub_checked++;
    if (crc(copy, BLOCK) != p.crc) {
        scrub_bad++;
        if (scrub_report) scrub_report(txn, ino, p.block);
        return;
    }
    if (level > 0)
        for (size_t i = 0; i < PTRS; i++) scrub(((ptr *)copy)[i], level - 1, holds, txn, ino, index + i * below[level]);
    else if (holds == INODE_BLOCK)
        for (size_t i = 0; i < INODES; i++) scrub_file(&((inode *)copy)[i], DATA, txn, (uint32_t)(index * INODES + i));
}
static void scrub_file(const inode *f, int holds, uint64_t txn, uint32_t ino) {
    for (int i = 0; i < DIRECT; i++) scrub(f->direct[i], 0, holds, txn, ino, (uint64_t)i);
    scrub(f->single, 1, holds, txn, ino, DIRECT);
    scrub(f->dbl, 2, holds, txn, ino, DIRECT + PTRS);
}
long fs_scrub(long *checked, void (*report)(uint64_t, uint32_t, uint32_t)) {
    scrubbed = calloc(nblocks, 1);
    scrub_report = report; scrub_checked = scrub_bad = 0;
    for (uint32_t i = fs_super.nsnaps; i-- > 0; ) {     /* newest first, so damage is reported for "now" */
        snapshot *s = &fs_super.snaps[i];
        _Alignas(8) uint8_t b[BLOCK];
        scrub_checked++;
        disk_read(s->root.block, b);
        if (crc(b, BLOCK) != s->root.crc) { scrub_bad++; if (report) report(s->txn, 0, s->root.block); continue; }
        inode table = ((rootblock *)b)->table;
        scrub_file(&table, INODE_BLOCK, s->txn, 0);
    }
    free(scrubbed);
    if (checked) *checked = scrub_checked;
    return scrub_bad;
}
