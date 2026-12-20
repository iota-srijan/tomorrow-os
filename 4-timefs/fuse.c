/* fuse.c - the conversation with the Linux kernel.
 *
 * When a program calls open() on a file in our directory, the kernel does not
 * know the answer. It writes a question into /dev/fuse ("LOOKUP notes.txt in
 * directory 1?") and puts the program to sleep. We read the question, answer
 * it, and the program wakes up. No library is used, only <linux/fuse.h>,
 * which describes the messages.
 *
 * The loop in serve() is an event loop (OSTEP ch 33): one thread, one
 * question at a time, no locks needed anywhere in this project.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/fuse.h>
#include <poll.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#include "fs.h"
#include "fuse.h"

#define MAX_WRITE (128 * 1024)
#define COMMIT_EVERY_MS 1000         /* at most one second of work can be lost (like ext4's 5 s) */

/* ---------- names for everything, past and present ------------------------ */

/* The kernel talks about files by a 64-bit "node id" that we choose:
 *     0         | inode       a file as it is now
 *     version   | inode       the same file in an old version (read-only)
 *     TIME_BIT                the directory /.time
 *     TIME_BIT  | version     a link such as /.time/5m -> 123
 */
#define TIME_BIT  (1ULL << 63)
#define VERSION(node) ((node) >> 32 & 0x7fffffff)
#define INO(node)     ((uint32_t)(node))

static int fd;
static int writing_allowed = 1;

/* The inode table of the version this node belongs to. */
static int table_of(uint64_t node, inode *table) {
    if (!VERSION(node)) { *table = fs_now; return 0; }
    int r = fs_snapshot_table(VERSION(node), table);
    return r == -ENOENT ? -ESTALE : r;                  /* the cleaner took that version away */
}
static int load(uint64_t node, inode *f) {
    inode table;
    int r = table_of(node, &table);
    return r ? r : fs_inode(&table, INO(node), f);
}

/* ---------- answers --------------------------------------------------------- */

static void reply(const struct fuse_in_header *q, int error, const void *data, size_t n) {
    struct fuse_out_header h = { .len = (uint32_t)(sizeof h + (error ? 0 : n)), .error = error, .unique = q->unique };
    struct iovec v[2] = { { &h, sizeof h }, { (void *)data, error ? 0 : n } };
    if (writev(fd, v, 2) < 0 && errno != ENOENT) perror("timefs: reply");   /* ENOENT: the asker was killed */
}

static void fill_attr(uint64_t node, const inode *f, struct fuse_attr *a) {
    memset(a, 0, sizeof *a);
    a->ino = node; a->size = f->size; a->blocks = (f->size + 511) / 512; a->blksize = BLOCK;
    a->mode = VERSION(node) ? f->mode & ~0222u : f->mode;
    a->nlink = f->links;
    a->uid = getuid(); a->gid = getgid();
    a->mtime = a->atime = (uint64_t)(f->mtime / 1000000000); a->mtimensec = a->atimensec = (uint32_t)(f->mtime % 1000000000);
    a->ctime = (uint64_t)(f->ctime / 1000000000); a->ctimensec = (uint32_t)(f->ctime % 1000000000);
}
/* The past cannot change, so the kernel may remember it for an hour. */
static uint64_t trust_seconds(uint64_t node) { return VERSION(node) && !(node & TIME_BIT) ? 3600 : 1; }

static void attr_time_dir(uint64_t node, struct fuse_attr *a) {
    inode f = { .mode = VERSION(node) ? S_IFLNK | 0777 : S_IFDIR | 0555, .links = 2, .mtime = fs_time(), .ctime = fs_time() };
    char digits[24];
    if (VERSION(node)) f.size = (uint64_t)sprintf(digits, "%llu", (unsigned long long)VERSION(node));
    fill_attr(node, &f, a);
    a->mode = f.mode;
}

static void reply_attr(const struct fuse_in_header *q, uint64_t node) {
    struct fuse_attr_out out = { .attr_valid = trust_seconds(node) };
    inode f;
    if (node & TIME_BIT) attr_time_dir(node, &out.attr);
    else {
        int r = load(node, &f);
        if (r) { reply(q, r, NULL, 0); return; }
        fill_attr(node, &f, &out.attr);
    }
    reply(q, 0, &out, sizeof out);
}

/* ---------- which inodes is the kernel still using? ------------------------- */

/* A program may delete a file it has open and keep using it. So after unlink
 * we keep the data until the kernel sends FORGET for that inode. */
static uint32_t *lookups; static uint32_t lookups_size;
static void remember(uint32_t ino) {
    if (ino >= lookups_size) {
        uint32_t n = ino * 2 + 64;
        lookups = realloc(lookups, n * sizeof *lookups);
        if (!lookups) { perror("memory"); exit(1); }
        memset(lookups + lookups_size, 0, (n - lookups_size) * sizeof *lookups);
        lookups_size = n;
    }
    lookups[ino]++;
}
static void forget(uint64_t node, uint64_t count) {
    uint32_t ino = INO(node);
    if (VERSION(node) || node & TIME_BIT || ino >= lookups_size) return;
    lookups[ino] = lookups[ino] > count ? lookups[ino] - (uint32_t)count : 0;
    if (!lookups[ino] && ino != ROOT_INO) fs_drop_if_unused(ino);
}

static int entry_for(uint64_t node, struct fuse_entry_out *out) {
    inode f;
    memset(out, 0, sizeof *out);
    out->nodeid = node;
    out->entry_valid = out->attr_valid = trust_seconds(node);
    if (node & TIME_BIT) { attr_time_dir(node, &out->attr); out->entry_valid = 0; return 0; }
    int r = load(node, &f);
    if (r) return r;
    fill_attr(node, &f, &out->attr);
    if (!VERSION(node)) remember(INO(node));
    return 0;
}
static void reply_entry(const struct fuse_in_header *q, uint64_t node) {
    struct fuse_entry_out out;
    int r = entry_for(node, &out);
    reply(q, r, &out, sizeof out);
}

/* ---------- /.time ------------------------------------------------------------ */

/* Names inside /.time:   123        version 123, as a directory
 *                        30s 5m 2h  a link to the version that was current then */
static int lookup_time(const char *name, uint64_t *node) {
    char *end;
    unsigned long long n = strtoull(name, &end, 10);
    if (end == name) return -ENOENT;
    if (!*end) {
        inode table;
        if (n == 0 || n >= 1ULL << 31) return -ENOENT;
        int r = fs_snapshot_table(n, &table);
        *node = n << 32 | ROOT_INO;
        return r;
    }
    int64_t unit = *end == 's' ? 1 : *end == 'm' ? 60 : *end == 'h' ? 3600 : *end == 'd' ? 86400 : 0;
    if (!unit || end[1]) return -ENOENT;
    int64_t when = fs_time() - (int64_t)n * unit * 1000000000LL;
    for (uint32_t i = fs_super.nsnaps; i-- > 0; )
        if (fs_super.snaps[i].time <= when) { *node = TIME_BIT | fs_super.snaps[i].txn << 32; return 0; }
    return -ENOENT;                                     /* the file system is younger than that */
}

/* ---------- the questions ------------------------------------------------------- */

static void do_lookup(const struct fuse_in_header *q, const char *name) {
    uint64_t dir = q->nodeid, node;
    if (dir == ROOT_INO && !strcmp(name, ".time")) { reply_entry(q, TIME_BIT); return; }
    if (dir == TIME_BIT) {
        int r = lookup_time(name, &node);
        if (r) reply(q, r, NULL, 0); else reply_entry(q, node);
        return;
    }
    inode d; dirent_ e;
    int r = load(dir, &d);
    if (!r && !S_ISDIR(d.mode)) r = -ENOTDIR;
    if (!r) r = fs_lookup(&d, name, &e);
    if (r) { reply(q, r, NULL, 0); return; }
    reply_entry(q, (dir & ~0xffffffffULL) | e.ino);     /* a child lives in the same version as its parent */
}

static size_t add_dirent(char *buf, size_t used, size_t max, uint64_t ino, uint64_t next, int type, const char *name, size_t len) {
    size_t need = FUSE_DIRENT_ALIGN(FUSE_NAME_OFFSET + len);
    if (used + need > max) return 0;
    struct fuse_dirent *d = (struct fuse_dirent *)(buf + used);
    memset(d, 0, need);
    d->ino = ino; d->off = next; d->namelen = (uint32_t)len; d->type = (uint32_t)type;
    memcpy(d->name, name, len);
    return need;
}
/* `off` is where the previous call stopped: 0 ".", 1 "..", then slot + 2. */
static void do_readdir(const struct fuse_in_header *q, const struct fuse_read_in *in) {
    static char buf[MAX_WRITE];
    size_t max = in->size < sizeof buf ? in->size : sizeof buf, used = 0, n;
    uint64_t i = in->offset;
    for (; i < 2; i++) {
        if (!(n = add_dirent(buf, used, max, q->nodeid, i + 1, S_IFDIR >> 12, "..", i + 1))) goto full;
        used += n;
    }
    if (q->nodeid == TIME_BIT) {
        for (; i - 2 < fs_super.nsnaps; i++) {
            char name[24]; uint64_t txn = fs_super.snaps[i - 2].txn;
            int len = sprintf(name, "%llu", (unsigned long long)txn);
            if (!(n = add_dirent(buf, used, max, txn << 32 | ROOT_INO, i + 1, S_IFDIR >> 12, name, (size_t)len))) goto full;
            used += n;
        }
    } else {
        inode d; dirent_ e;
        int r = load(q->nodeid, &d);
        if (r) { reply(q, r, NULL, 0); return; }
        for (; (r = fs_dir_entry(&d, i - 2, &e)) != -ENOENT; i++) {
            if (r < 0) { reply(q, r, NULL, 0); return; }
            if (!r) continue;
            if (!(n = add_dirent(buf, used, max, (q->nodeid & ~0xffffffffULL) | e.ino, i + 1, e.type, e.name, e.len))) goto full;
            used += n;
        }
    }
full:
    reply(q, 0, buf, used);
}

static void do_read(const struct fuse_in_header *q, const struct fuse_read_in *in) {
    static char buf[MAX_WRITE];
    inode f;
    int r = load(q->nodeid, &f);
    if (r) { reply(q, r, NULL, 0); return; }
    ssize_t n = fs_read(&f, in->offset, buf, in->size < sizeof buf ? in->size : sizeof buf);
    reply(q, n < 0 ? (int)n : 0, buf, n < 0 ? 0 : (size_t)n);
}

static void do_setattr(const struct fuse_in_header *q, const struct fuse_setattr_in *in) {
    int r = 0;
    uint32_t ino = INO(q->nodeid);
    if ((in->valid & FATTR_UID && in->uid != getuid()) || (in->valid & FATTR_GID && in->gid != getgid())) r = -EPERM;
    if (!r && in->valid & FATTR_SIZE) r = fs_truncate(ino, in->size);
    if (!r && in->valid & FATTR_MODE) r = fs_set_mode(ino, in->mode);
    if (!r && in->valid & FATTR_MTIME)
        r = fs_set_mtime(ino, in->valid & FATTR_MTIME_NOW ? fs_time() : (int64_t)in->mtime * 1000000000 + in->mtimensec);
    if (r) reply(q, r, NULL, 0); else reply_attr(q, q->nodeid);
}

static void do_create(const struct fuse_in_header *q, const char *name, uint32_t mode, const char *link_target) {
    uint32_t ino;
    int r = fs_create(INO(q->nodeid), name, mode, &ino);
    if (!r && link_target) {                            /* a symbolic link is a file that holds a path (ch 39.14) */
        ssize_t n = fs_write(ino, 0, link_target, strlen(link_target));
        if (n < 0) r = (int)n;
    }
    if (r) { reply(q, r, NULL, 0); return; }
    if (q->opcode != FUSE_CREATE) { reply_entry(q, ino); return; }
    struct { struct fuse_entry_out e; struct fuse_open_out o; } out = { 0 };
    r = entry_for(ino, &out.e);
    reply(q, r, &out, sizeof out);
}

static void do_unlink(const struct fuse_in_header *q, const char *name, int want_dir) {
    uint32_t ino;
    int r = fs_unlink(INO(q->nodeid), name, want_dir, &ino);
    if (!r && (ino >= lookups_size || !lookups[ino])) fs_drop_if_unused(ino);
    reply(q, r, NULL, 0);
}
static void do_rename(const struct fuse_in_header *q, uint64_t newdir, uint32_t flags, const char *names) {
    uint32_t replaced = 0;
    int r = VERSION(newdir) || newdir & TIME_BIT ? -EROFS : flags & ~RENAME_NOREPLACE ? -EINVAL
          : fs_rename(INO(q->nodeid), names, INO(newdir), names + strlen(names) + 1, flags & RENAME_NOREPLACE, &replaced);
    if (replaced && (replaced >= lookups_size || !lookups[replaced])) fs_drop_if_unused(replaced);
    reply(q, r, NULL, 0);
}

static void do_init(const struct fuse_in_header *q, const struct fuse_init_in *in) {
    struct fuse_init_out out = {
        .major = FUSE_KERNEL_VERSION, .minor = in->minor < FUSE_KERNEL_MINOR_VERSION ? in->minor : FUSE_KERNEL_MINOR_VERSION,
        .max_readahead = in->max_readahead, .flags = in->flags & (FUSE_BIG_WRITES | FUSE_MAX_PAGES),
        .max_background = 16, .congestion_threshold = 12, .max_write = MAX_WRITE, .time_gran = 1, .max_pages = MAX_WRITE / 4096,
    };
    reply(q, 0, &out, sizeof out);
}

/* Returns 0 when the file system is being unmounted. */
static int answer(const struct fuse_in_header *q) {
    const void *arg = q + 1;
    int changes_something = 0;
    switch (q->opcode) {
    case FUSE_SETATTR: case FUSE_WRITE: case FUSE_CREATE: case FUSE_MKNOD: case FUSE_MKDIR: case FUSE_SYMLINK:
    case FUSE_LINK: case FUSE_UNLINK: case FUSE_RMDIR: case FUSE_RENAME: case FUSE_RENAME2: changes_something = 1;
    }
    if (changes_something && (!writing_allowed || VERSION(q->nodeid) || q->nodeid & TIME_BIT)) {
        reply(q, -EROFS, NULL, 0);                      /* nobody rewrites history */
        return 1;
    }
    switch (q->opcode) {
    case FUSE_INIT:    do_init(q, arg); break;
    case FUSE_LOOKUP:  do_lookup(q, arg); break;
    case FUSE_GETATTR: reply_attr(q, q->nodeid); break;
    case FUSE_SETATTR: do_setattr(q, arg); break;
    case FUSE_READDIR: do_readdir(q, arg); break;
    case FUSE_READ:    do_read(q, arg); break;
    case FUSE_READLINK:
        if (q->nodeid & TIME_BIT) {
            char digits[24];
            int n = sprintf(digits, "%llu", (unsigned long long)VERSION(q->nodeid));
            reply(q, 0, digits, (size_t)n);
        } else { struct fuse_read_in all = { .size = 4096 }; do_read(q, &all); }
        break;
    case FUSE_WRITE: {
        const struct fuse_write_in *in = arg;
        ssize_t n = fs_write(INO(q->nodeid), in->offset, in + 1, in->size);
        struct fuse_write_out out = { .size = n < 0 ? 0 : (uint32_t)n };
        reply(q, n < 0 ? (int)n : 0, &out, sizeof out);
        break;
    }
    case FUSE_CREATE: { const struct fuse_create_in *in = arg; do_create(q, (const char *)(in + 1), S_IFREG | (in->mode & 07777), NULL); break; }
    case FUSE_MKDIR:  { const struct fuse_mkdir_in *in = arg; do_create(q, (const char *)(in + 1), S_IFDIR | (in->mode & 07777), NULL); break; }
    case FUSE_MKNOD:  {
        const struct fuse_mknod_in *in = arg;
        if (S_ISREG(in->mode)) do_create(q, (const char *)(in + 1), in->mode, NULL); else reply(q, -EPERM, NULL, 0);
        break;
    }
    case FUSE_SYMLINK: { const char *name = arg; do_create(q, name, S_IFLNK | 0777, name + strlen(name) + 1); break; }
    case FUSE_LINK: {
        const struct fuse_link_in *in = arg;
        int r = VERSION(in->oldnodeid) || in->oldnodeid & TIME_BIT ? -EXDEV : fs_link(INO(q->nodeid), (const char *)(in + 1), INO(in->oldnodeid));
        if (r) reply(q, r, NULL, 0); else reply_entry(q, in->oldnodeid);
        break;
    }
    case FUSE_UNLINK:  do_unlink(q, arg, 0); break;
    case FUSE_RMDIR:   do_unlink(q, arg, 1); break;
    case FUSE_RENAME:  { const struct fuse_rename_in *in = arg; do_rename(q, in->newdir, 0, (const char *)(in + 1)); break; }
    case FUSE_RENAME2: { const struct fuse_rename2_in *in = arg; do_rename(q, in->newdir, in->flags, (const char *)(in + 1)); break; }
    case FUSE_OPEN: case FUSE_OPENDIR: {
        struct fuse_open_out out = { .open_flags = VERSION(q->nodeid) ? FOPEN_KEEP_CACHE : 0 };
        reply(q, 0, &out, sizeof out);
        break;
    }
    case FUSE_FSYNC: case FUSE_FSYNCDIR: reply(q, fs_commit(0), NULL, 0); break;     /* the promise of ch 39.6 */
    case FUSE_RELEASE: case FUSE_RELEASEDIR: case FUSE_FLUSH: reply(q, 0, NULL, 0); break;
    case FUSE_STATFS: {
        struct fuse_statfs_out out = { .st = { .blocks = disk_blocks(), .bfree = fs_free_blocks(), .bavail = fs_free_blocks(),
                                               .bsize = BLOCK, .frsize = BLOCK, .namelen = NAME_MAX_ } };
        reply(q, 0, &out, sizeof out);
        break;
    }
    case FUSE_FORGET: forget(q->nodeid, ((const struct fuse_forget_in *)arg)->nlookup); break;      /* no answer expected */
    case FUSE_BATCH_FORGET: {
        const struct fuse_batch_forget_in *in = arg;
        const struct fuse_forget_one *one = (const void *)(in + 1);
        for (uint32_t i = 0; i < in->count; i++) forget(one[i].nodeid, one[i].nlookup);
        break;
    }
    case FUSE_INTERRUPT: break;
    case FUSE_DESTROY: return 0;
    default: reply(q, -ENOSYS, NULL, 0);                /* the kernel copes: it has a plan B for optional calls */
    }
    return 1;
}

static int64_t now_ms(void) { return fs_time() / 1000000; }

void fuse_serve(int fuse_fd, int read_only) {
    static _Alignas(8) char buf[MAX_WRITE + 4096];
    int64_t dirty_since = 0;
    fd = fuse_fd; writing_allowed = !read_only;
    for (;;) {
        int timeout = dirty_since ? (int)(dirty_since + COMMIT_EVERY_MS - now_ms()) : -1;
        if (dirty_since && timeout <= 0) { fs_commit(0); dirty_since = 0; continue; }
        struct pollfd p = { .fd = fd, .events = POLLIN };
        if (poll(&p, 1, timeout) <= 0) continue;
        ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == ENOENT)) continue;
        if (n <= 0 || !answer((const struct fuse_in_header *)buf)) break;     /* ENODEV: unmounted */
        if (!fs_dirty()) dirty_since = 0;
        else if (!dirty_since) dirty_since = now_ms();
    }
    if (writing_allowed) fs_commit(0);
}
