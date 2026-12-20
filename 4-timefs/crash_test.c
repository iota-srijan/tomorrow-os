/* crash_test.c - pull the plug at every possible moment (OSTEP ch 42).
 *
 * 1. Run a random workload on a disk in memory and record every block write
 *    and every flush. Remember a fingerprint of each committed version.
 * 2. For every position in that recording: build the disk as it could look if
 *    the power failed right there. Writes before the last flush are on it.
 *    Writes after it may be there, missing, or half there, in any mix.
 * 3. Start the file system on that disk. It must come up, with exactly one of
 *    the committed versions, and not an older one than was promised.
 *
 * Then the same again with a deliberately broken file system. If the test does
 * not notice THAT, it is worth nothing.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "fs.h"

#define DISK_BLOCKS 512              /* 2 MB: so small that the cleaner has to work all the time */
#define MAX_LOG 60000
#define MAX_TXN 20000

typedef struct { uint32_t block; uint64_t txn; uint8_t *data; } event;   /* txn is set for superblocks */
static event log_[MAX_LOG];
static int nlog;
static uint64_t print_of[MAX_TXN];   /* fingerprint of each committed version */
_Alignas(8) static uint8_t live[DISK_BLOCKS * BLOCK], base[DISK_BLOCKS * BLOCK], crashed[DISK_BLOCKS * BLOCK];

/* ---------- a fingerprint of everything a user can see ------------------- */

static uint64_t mix(uint64_t h, const void *p, size_t n) {
    for (const uint8_t *b = p; n--; b++) h = (h ^ *b) * 1099511628211ULL;
    return h;
}
static uint64_t fingerprint(const inode *table, uint32_t ino, uint64_t h) {
    static uint8_t buf[BLOCK];
    inode f; dirent_ e; int r;
    if (fs_inode(table, ino, &f)) return 1;
    h = mix(h, &f.mode, sizeof f.mode); h = mix(h, &f.links, sizeof f.links); h = mix(h, &f.mtime, sizeof f.mtime);
    if (S_ISDIR(f.mode)) {
        for (uint64_t i = 0; (r = fs_dir_entry(&f, i, &e)) >= 0; i++)
            if (r) { h = mix(h, e.name, e.len); h = fingerprint(table, e.ino, h); }
        return r == -ENOENT ? h : 2;
    }
    h = mix(h, &f.size, sizeof f.size);
    for (uint64_t off = 0; off < f.size; off += BLOCK) {
        ssize_t n = fs_read(&f, off, buf, BLOCK);
        if (n < 0) return 3;
        h = mix(h, buf, (size_t)n);
    }
    return h;
}

/* ---------- step 1: record -------------------------------------------------- */

static void record(uint32_t block, const void *data) {
    if (nlog == MAX_LOG || fs_super.txn >= MAX_TXN) { fprintf(stderr, "recording is full\n"); exit(2); }
    event *e = &log_[nlog++];
    *e = (event){ .block = block };
    if (block == UINT32_MAX) return;
    e->data = malloc(BLOCK);
    memcpy(e->data, data, BLOCK);
    if (block < 2) {                 /* a superblock: the version it promises is complete in memory now */
        e->txn = fs_super.txn;
        if (!print_of[e->txn]) print_of[e->txn] = fingerprint(&fs_now, ROOT_INO, 7);
    }
}

static uint32_t dirs[8] = { ROOT_INO }; static int ndirs = 1;
static void random_name(char *s) { sprintf(s, "f%d", rand() % 12); }

static void one_step(void) {
    static uint8_t junk[3 * BLOCK];
    char a[16], b[16]; uint32_t ino, dir = dirs[rand() % ndirs], dir2 = dirs[rand() % ndirs];
    inode d; dirent_ e;
    random_name(a); random_name(b);
    for (size_t i = 0; i < sizeof junk; i += 97) junk[i] = (uint8_t)rand();
    fs_inode(&fs_now, dir, &d);
    int found = fs_lookup(&d, a, &e) == 0;
    switch (rand() % 10) {
    case 0: case 1: if (!found) fs_create(dir, a, S_IFREG | 0644, &ino); break;
    case 2: case 3: case 4: if (found) fs_write(e.ino, (uint64_t)(rand() % 60000), junk, 1 + rand() % sizeof junk); break;
    case 5: if (found) fs_truncate(e.ino, (uint64_t)(rand() % 50000)); break;
    case 6: if (found && !fs_unlink(dir, a, 0, &ino)) fs_drop_if_unused(ino); break;
    case 7: if (found && !fs_rename(dir, a, dir2, b, 0, &ino) && ino) fs_drop_if_unused(ino); break;
    case 8: if (found) fs_link(dir2, b, e.ino); break;
    case 9: if (ndirs < 8) { sprintf(a, "dir%d", ndirs); if (!fs_create(dir, a, S_IFDIR | 0755, &ino)) dirs[ndirs++] = ino; } break;
    }
}

static void record_workload(int seed, int steps) {
    for (int i = 0; i < nlog; i++) free(log_[i].data);
    nlog = 0; ndirs = 1;
    memset(print_of, 0, sizeof print_of); memset(live, 0, sizeof live);
    srand((unsigned)seed);
    disk_use_memory(live, DISK_BLOCKS);
    disk_spy = NULL;
    fs_format();
    print_of[fs_super.txn] = fingerprint(&fs_now, ROOT_INO, 7);
    memcpy(base, live, sizeof base);
    disk_spy = record;
    for (int i = 0; i < steps; i++) {
        one_step();
        if (rand() % 6 == 0) fs_commit(0);
    }
    fs_commit(0);
    disk_spy = NULL;
}

/* ---------- step 2 and 3: crash and look ------------------------------------ */

static long crashes, bad; static int say;
static void complain(int at, const char *what, uint64_t txn) {
    bad++;
    if (say-- > 0) printf("    crash after write %d: %s (version %llu)\n", at, what, (unsigned long long)txn);
}

static void restart_and_check(int at, uint64_t promised, uint64_t newest) {
    crashes++;
    disk_use_memory(crashed, DISK_BLOCKS);
    int r = fs_open();
    uint64_t t = fs_super.txn;
    if (r) { complain(at, "does not start", 0); return; }
    if (t < promised) { complain(at, "lost a version that was already safe", t); return; }
    if (t > newest)   { complain(at, "invented a version", t); return; }
    if (fingerprint(&fs_now, ROOT_INO, 7) != print_of[t]) { complain(at, "the files are not what was committed", t); return; }
    /* The past must be intact as well: every block of every snapshot, and one
     * snapshot compared file by file. */
    if (fs_scrub(NULL, NULL)) { complain(at, "a snapshot is damaged", t); return; }
    inode table; uint64_t s = fs_super.snaps[rand() % (int)fs_super.nsnaps].txn;
    if (fs_snapshot_table(s, &table) || fingerprint(&table, ROOT_INO, 7) != print_of[s]) { complain(at, "a snapshot has the wrong files", s); return; }
    if (crashes % 50 == 0) {                            /* and life goes on */
        uint32_t ino;
        static const char text[] = "still alive";
        inode root, f; dirent_ e; char back[sizeof text];
        r = fs_create(ROOT_INO, "after-crash", S_IFREG | 0644, &ino);
        if (r == -ENOSPC) return;
        if (r || fs_write(ino, 0, text, sizeof text) < 0 || fs_commit(0) || fs_open()
            || fs_inode(&fs_now, ROOT_INO, &root) || fs_lookup(&root, "after-crash", &e) || fs_inode(&fs_now, e.ino, &f)
            || fs_read(&f, 0, back, sizeof back) != sizeof back || memcmp(back, text, sizeof text))
            complain(at, "cannot be used after the crash", t);
    }
}

static void put(uint8_t *image, const event *e, int torn) {
    for (int sector = 0; sector < 8; sector++)          /* a disk writes 512 bytes at once, not 4096 */
        if (!torn || rand() % 2) memcpy(image + (size_t)e->block * BLOCK + sector * 512, e->data + sector * 512, 512);
}

static void crash_everywhere(void) {
    uint64_t promised = 1, newest = 1;
    int safe = 0;                    /* everything before this event is on the disk for certain */
    crashes = bad = 0;
    for (int at = 0; at <= nlog; at++) {
        for (int variant = 0; variant < 5; variant++) {
            memcpy(crashed, base, sizeof crashed);
            for (int i = safe; i < at; i++) {
                int fate = variant == 0 ? 0 : variant == 1 ? 1 : rand() % 3;     /* 0 lost, 1 written, 2 torn */
                if (fate) put(crashed, &log_[i], fate == 2);
            }
            restart_and_check(at, promised, newest);
            if (at == safe) break;                      /* nothing pending, all variants are the same */
        }
        if (at == nlog) break;
        if (log_[at].block == UINT32_MAX) {             /* a flush: what was pending is safe now */
            for (; safe < at; safe++) { put(base, &log_[safe], 0); if (log_[safe].txn > promised) promised = log_[safe].txn; }
            safe = at + 1;
        } else if (log_[at].txn > newest) newest = log_[at].txn;
    }
}

/* ---------- damage without a crash (OSTEP ch 44) --------------------------- */

static void bit_rot(void) {
    memcpy(crashed, live, sizeof crashed);
    disk_use_memory(crashed, DISK_BLOCKS);
    fs_open();
    long checked, found = 0, flips = 0, silent = 0;
    if (fs_scrub(&checked, NULL)) { printf("  a healthy disk looks damaged\n"); exit(1); }
    uint64_t right = fingerprint(&fs_now, ROOT_INO, 7);
    for (uint32_t b = 2; b < DISK_BLOCKS; b++) {
        long bits = b * 8L * BLOCK + rand() % (8 * BLOCK);
        crashed[bits / 8] ^= (uint8_t)(1 << bits % 8);
        if (!fs_open()) {
            uint64_t now = fingerprint(&fs_now, ROOT_INO, 7);
            long n = fs_scrub(NULL, NULL);
            if (n) { found++; } else if (now != right) silent++;
        } else found++;              /* refuses to start: the damage hit the current root */
        flips++;
        crashed[bits / 8] ^= (uint8_t)(1 << bits % 8);
    }
    printf("  bit rot: one bit flipped in each of %ld blocks, %ld in use, %ld noticed, %ld silent\n", flips, checked, found, silent);
    if (silent || found != checked) { printf("  FAILED\n"); exit(1); }
}

int main(int argc, char **argv) {
    int seeds = argc > 1 ? atoi(argv[1]) : 1;
    long total = 0;
    if (!freopen("/dev/null", "w", stderr)) return 2;   /* the "damaged blocks" notes are expected here */
    printf("a correct file system:\n");
    for (int seed = 1; seed <= seeds; seed++) {
        record_workload(seed, 1200);
        uint64_t versions = fs_super.txn;
        if (seed == 1) bit_rot();
        say = 5;
        crash_everywhere();
        total += crashes;
        printf("  workload %d: %d events, %llu versions, %ld crashes, %ld bad\n", seed, nlog, (unsigned long long)versions, crashes, bad);
        if (bad) return 1;
    }
    printf("  %ld crashes, every one recovered to a complete version\n\n", total);

    const char *name[] = { "no flush before the superblock", "reuse blocks before telling the disk", "no checksum on the superblock" };
    int missed = 0;
    for (int i = 0; i < 3; i++) {
        printf("broken on purpose: %s\n", name[i]);
        fs_sabotage = (sabotage){ i == 0, i == 1, i == 2 };
        record_workload(1, 1200);
        say = 2;
        crash_everywhere();
        printf("  %ld of %ld crashes lose data%s\n", bad, crashes, bad ? "" : "   <-- THE TEST DID NOT NOTICE");
        missed += !bad;
    }
    return missed != 0;
}
