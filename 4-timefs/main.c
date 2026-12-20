/* main.c - the timefs command.
 *
 *   timefs make  disk.img [MB]           create a disk image (default 64 MB)
 *   timefs shell disk.img [directory]    mount it and open a shell inside
 *   timefs run   disk.img directory command ...
 *   timefs history disk.img              list the versions
 *   timefs diff  disk.img [old [new]]    what changed between two versions
 *   timefs check disk.img                read everything and verify it
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "fs.h"
#include "fuse.h"

static void stop(const char *what, int error) {
    fprintf(stderr, "timefs: %s: %s\n", what, error == EBUSY ? "already in use" : strerror(error));
    exit(1);
}
static void open_image(const char *path) {
    int r = disk_open(path);
    if (r) stop(path, -r);
    r = fs_open();
    if (r == -EINVAL) { fprintf(stderr, "timefs: %s is not a timefs image\n", path); exit(1); }
    if (r) stop(path, -r);
}

/* ---------- mounting without being root ------------------------------------ */

static void write_file(const char *path, const char *text) {
    int f = open(path, O_WRONLY);
    if (f < 0 || write(f, text, strlen(text)) < 0) stop(path, errno);
    close(f);
}

/* Only an administrator may mount. So we move into a new "user namespace", a
 * small world where this process has that right, and a new "mount namespace",
 * so that the mount exists only in there. Nobody outside can see it. (Docker
 * without root works like this.) */
static void enter_own_world(void) {
    char map[64];
    uid_t uid = getuid(); gid_t gid = getgid();
    if (unshare(CLONE_NEWUSER | CLONE_NEWNS)) stop("new namespace", errno);
    write_file("/proc/self/setgroups", "deny");
    sprintf(map, "%u %u 1", uid, uid); write_file("/proc/self/uid_map", map);
    sprintf(map, "%u %u 1", gid, gid); write_file("/proc/self/gid_map", map);
}

static int mount_and_run(const char *image, const char *dir, char **command) {
    char options[128];
    open_image(image);               /* complain about a bad image before anything else */
    if (mkdir(dir, 0755) && errno != EEXIST) stop(dir, errno);
    enter_own_world();
    int fd = open("/dev/fuse", O_RDWR | O_CLOEXEC);
    if (fd < 0) stop("/dev/fuse", errno);
    sprintf(options, "fd=%d,rootmode=40000,user_id=%u,group_id=%u,default_permissions", fd, getuid(), getgid());
    if (mount("timefs", dir, "fuse.timefs", MS_NOSUID | MS_NODEV, options)) stop("mount", errno);

    pid_t server = fork();
    if (server == 0) {
        signal(SIGINT, SIG_IGN);     /* Ctrl-C in the shell is not meant for us */
        fuse_serve(fd, 0);
        _exit(0);
    }
    close(fd);
    pid_t user = fork();             /* fork, exec, wait: OSTEP ch 5 */
    if (user == 0) {
        if (chdir(dir)) stop(dir, errno);
        execvp(command[0], command);
        stop(command[0], errno);
    }
    signal(SIGINT, SIG_IGN);
    int status;
    waitpid(user, &status, 0);
    if (chdir("/") || umount2(dir, MNT_DETACH)) perror("timefs: unmount");
    waitpid(server, NULL, 0);        /* it writes the last changes before it ends */
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

/* ---------- looking at an image from outside -------------------------------- */

static const char *ago(int64_t t) {
    static char s[40];
    long sec = (long)((fs_time() - t) / 1000000000);
    if (sec < 120) sprintf(s, "%lds ago", sec);
    else if (sec < 7200) sprintf(s, "%ldm ago", sec / 60);
    else if (sec < 172800) sprintf(s, "%ldh ago", sec / 3600);
    else sprintf(s, "%ldd ago", sec / 86400);
    return s;
}
static int nchanged;
static void count(uint32_t ino, const inode *was, const inode *is) { (void)ino; (void)was; (void)is; nchanged++; }

static void history(void) {
    inode before = { 0 }, table;
    printf("%8s  %-19s  %-8s  %s\n", "version", "time", "", "files and directories changed");
    for (uint32_t i = 0; i < fs_super.nsnaps; i++) {
        const snapshot *s = &fs_super.snaps[i];
        char when[32]; time_t t = s->time / 1000000000;
        strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", localtime(&t));
        nchanged = 0;
        if (fs_snapshot_table(s->txn, &table) || (i && fs_diff(&before, &table, count))) { printf("%8llu  damaged\n", (unsigned long long)s->txn); continue; }
        printf("%8llu  %-19s  %-8s  ", (unsigned long long)s->txn, when, ago(s->time));
        if (i) printf("%d\n", nchanged); else printf("(oldest version still kept)\n");
        before = table;
    }
    printf("%.1f of %.1f MB free\n", fs_free_blocks() / 256.0, disk_blocks() / 256.0);
}

/* fs_diff gives inode numbers. People want names, so walk the tree and
 * print the path of every inode that is in the set. */
static struct { uint8_t state; uint64_t was, is; } *changed; static uint32_t nino;
enum { SAME, ADDED, REMOVED, MODIFIED };
static void note_change(uint32_t ino, const inode *was, const inode *is) {
    if (ino >= nino) return;
    changed[ino].state = !was->mode ? ADDED : !is->mode ? REMOVED : MODIFIED;
    changed[ino].was = was->size; changed[ino].is = is->size;
}
static void print_changes(const inode *table, const inode *dir, const char *path, int removed_ones) {
    dirent_ e; inode f; int r;
    for (uint64_t i = 0; (r = fs_dir_entry(dir, i, &e)) >= 0; i++) {
        if (!r || fs_inode(table, e.ino, &f)) continue;
        char p[4096];
        if (snprintf(p, sizeof p, "%s/%.*s", path, e.len, e.name) >= (int)sizeof p) continue;
        int s = changed[e.ino].state;
        if (removed_ones ? s == REMOVED : s == ADDED || (s == MODIFIED && !S_ISDIR(f.mode)))
            printf("  %c %s  (%llu -> %llu bytes)\n", " +-~"[s], p + 1, (unsigned long long)changed[e.ino].was, (unsigned long long)changed[e.ino].is);
        if (S_ISDIR(f.mode)) print_changes(table, &f, p, removed_ones);
    }
}
static int diff(uint64_t from, uint64_t to) {
    inode a, b, root;
    if (fs_snapshot_table(from, &a) || fs_snapshot_table(to, &b)) { fprintf(stderr, "timefs: no such version, see 'timefs history'\n"); return 1; }
    nino = (uint32_t)((a.size > b.size ? a.size : b.size) / sizeof(inode));
    changed = calloc(nino, sizeof *changed);
    if (fs_diff(&a, &b, note_change)) stop("diff", EIO);
    printf("from version %llu to %llu:\n", (unsigned long long)from, (unsigned long long)to);
    if (!fs_inode(&b, ROOT_INO, &root)) print_changes(&b, &root, "", 0);
    if (!fs_inode(&a, ROOT_INO, &root)) print_changes(&a, &root, "", 1);
    return 0;
}

static void bad_block(uint64_t txn, uint32_t ino, uint32_t block) {
    printf("  block %u is damaged (version %llu, inode %u)\n", block, (unsigned long long)txn, ino);
}

int main(int argc, char **argv) {
    const char *cmd = argc > 2 ? argv[1] : "", *image = argc > 2 ? argv[2] : "";
    if (!strcmp(cmd, "make")) {
        long mb = argc > 3 ? atol(argv[3]) : 64;
        if (mb < 1 || mb > 4096) { fprintf(stderr, "timefs: the size must be 1 to 4096 MB\n"); return 1; }
        int r = disk_create(image, (uint32_t)(mb * 256));
        if (r) stop(image, -r);
        return fs_format() != 0;
    }
    if (!strcmp(cmd, "shell")) {
        char *shell = getenv("SHELL"), *command[] = { shell ? shell : "/bin/sh", NULL };
        printf("Everything you do in this directory is remembered. Try: ls .time   or: cat .time/30s/somefile\n");
        return mount_and_run(image, argc > 3 ? argv[3] : "/tmp/timefs", command);
    }
    if (!strcmp(cmd, "run") && argc > 4) return mount_and_run(image, argv[3], argv + 4);
    if (!strcmp(cmd, "history")) { open_image(image); history(); return 0; }
    if (!strcmp(cmd, "diff")) {
        open_image(image);
        uint64_t to = argc > 4 ? strtoull(argv[4], NULL, 10) : fs_super.txn;
        uint64_t from = argc > 3 ? strtoull(argv[3], NULL, 10) : fs_super.snaps[fs_super.nsnaps > 1 ? fs_super.nsnaps - 2 : 0].txn;
        return diff(from, to);
    }
    if (!strcmp(cmd, "check")) {
        long checked, bad;
        open_image(image);
        bad = fs_scrub(&checked, bad_block);
        printf("%ld blocks read, %ld damaged\n", checked, bad);
        return bad != 0;
    }
    fprintf(stderr, "usage: timefs make|shell|run|history|diff|check disk.img ...   (see the top of main.c)\n");
    return 2;
}
