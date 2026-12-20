/* changes.c - what did the program do to the project, and shall we keep it?
 *
 * The upper layer of the overlay contains only what is different:
 *     a file or link      new or changed
 *     a "whiteout"        (a device file with number 0,0) this name was deleted
 *     a directory         look inside
 *     a directory marked "opaque"   it replaced the old one completely
 *
 * The program is gone by now, but its files may still be traps. Example: a
 * link named `notes` that points to your home directory. So nothing here ever
 * follows a link, and every step goes through a directory that is open
 * already, never through a path.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/xattr.h>
#include <unistd.h>
#include "cage.h"

enum { LIST, APPLY };
static int count, failed;

static int open_dir(int at, const char *name) { return openat(at, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC); }
static void problem(const char *path) { fprintf(stderr, "  cannot change %s: %s\n", path, strerror(errno)); failed = 1; }

/* A C function that deletes directories deserves respect. This one stays below
 * `at`, because it never follows a link. */
static int remove_tree(int at, const char *name) {
    if (!unlinkat(at, name, 0)) return 0;
    if (errno != EISDIR && errno != EPERM) return -1;
    int fd = open_dir(at, name);
    if (fd < 0) return -1;
    DIR *d = fdopendir(fd);
    struct dirent *e;
    while ((e = readdir(d)))
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..") && remove_tree(fd, e->d_name)) { closedir(d); return -1; }
    closedir(d);
    return unlinkat(at, name, AT_REMOVEDIR);
}

/* Write next to the old file and then rename. rename() is atomic, so there is
 * no moment at which the real file is half new (ch 39.7). */
static int copy_file(int from, int to, const char *name, mode_t mode) {
    static const char temp[] = ".cage-new";
    char buf[65536]; ssize_t n = 0;
    int in = openat(from, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (in < 0) return -1;
    unlinkat(to, temp, 0);
    int out = openat(to, temp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (out < 0) { close(in); return -1; }
    int bad = 0;
    while (!bad && (n = read(in, buf, sizeof buf)) > 0) bad = write(out, buf, (size_t)n) != n;
    bad |= n < 0 || fchmod(out, mode & 0777);           /* never hand out "run as owner" bits */
    close(in);
    bad |= close(out);
    if (bad || renameat(to, temp, to, name)) { unlinkat(to, temp, 0); return -1; }
    return 0;
}

static void walk(int upper, int lower, const char *path, int what) {
    DIR *d = fdopendir(dup(upper));
    struct dirent *e;
    if (!d) { problem(path); return; }
    rewinddir(d);
    while ((e = readdir(d))) {
        const char *name = e->d_name;
        char p[4096], link[4096];
        struct stat now, old;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        snprintf(p, sizeof p, "%s%s%s", path, *path ? "/" : "", name);
        if (fstatat(upper, name, &now, AT_SYMLINK_NOFOLLOW)) { problem(p); continue; }
        int existed = lower >= 0 && !fstatat(lower, name, &old, AT_SYMLINK_NOFOLLOW);

        if (S_ISCHR(now.st_mode) && now.st_rdev == makedev(0, 0)) {     /* deleted */
            if (!existed) continue;
            count++;
            if (what == LIST) fprintf(stderr, "  - %s%s\n", p, S_ISDIR(old.st_mode) ? "/ and everything in it" : "");
            else if (remove_tree(lower, name)) problem(p);
        } else if (S_ISDIR(now.st_mode)) {
            int u = open_dir(upper, name);
            char opaque = 0;
            if (u < 0) { problem(p); continue; }
            if (fgetxattr(u, "user.overlay.opaque", &opaque, 1) < 0) opaque = 0;
            int keep_old = existed && S_ISDIR(old.st_mode) && opaque != 'y';
            if (!keep_old) {
                count++;
                if (what == LIST) fprintf(stderr, "  %c %s/\n", existed ? '~' : '+', p);
                else if ((existed && remove_tree(lower, name)) || mkdirat(lower, name, 0755)) { problem(p); close(u); continue; }
            }
            int l = keep_old || what == APPLY ? open_dir(lower, name) : -1;
            walk(u, l, p, what);
            close(u); if (l >= 0) close(l);
        } else if (S_ISREG(now.st_mode)) {
            count++;
            if (what == LIST) {
                if (existed) fprintf(stderr, "  ~ %s  (%lld -> %lld bytes)\n", p, (long long)old.st_size, (long long)now.st_size);
                else         fprintf(stderr, "  + %s  (%lld bytes)\n", p, (long long)now.st_size);
            } else if ((existed && S_ISDIR(old.st_mode) && remove_tree(lower, name)) || copy_file(upper, lower, name, now.st_mode)) problem(p);
        } else if (S_ISLNK(now.st_mode)) {
            ssize_t n = readlinkat(upper, name, link, sizeof link - 1);
            if (n < 0) { problem(p); continue; }
            link[n] = 0; count++;
            if (what == LIST) fprintf(stderr, "  %c %s -> %s\n", existed ? '~' : '+', p, link);
            else if ((existed && remove_tree(lower, name)) || symlinkat(link, lower, name)) problem(p);
        } else if (what == LIST) fprintf(stderr, "  ? %s is a special file, it will not be kept\n", p);
    }
    closedir(d);
}

int changes_list(int upper, int project)  { count = 0; walk(upper, project, "", LIST); return count; }
int changes_apply(int upper, int project) { failed = 0; walk(upper, project, "", APPLY); return failed; }
