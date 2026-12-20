/* room.c - build a small world and start the program in it.
 *
 * An OS gives every process the illusion of having the machine for itself
 * (OSTEP ch 2). Here we go one step further: an illusion of which files,
 * processes and networks exist. Containers are made of exactly these parts.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/mount.h>
#include <net/if.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include "cage.h"

static char base[] = "/tmp/cage-XXXXXX";

static void write_file(const char *path, const char *text) {
    int f = open(path, O_WRONLY | O_CREAT, 0644);
    if (f < 0 || write(f, text, strlen(text)) < 0) stop(path);
    close(f);
}
static void make_dir(const char *p) { if (mkdir(p, 0755) && errno != EEXIST) stop(p); }

/* Show a file or directory of the real system at `to`. A bind mount is a
 * second door to the same room. Read-only means: this door, not the room. */
static void show(const char *from, const char *to, int writable) {
    struct stat st;
    if (stat(from, &st)) return;     /* not on this system */
    if (S_ISDIR(st.st_mode)) make_dir(to); else write_file(to, "");
    if (mount(from, to, NULL, MS_BIND | MS_REC, NULL)) stop(from);
    struct mount_attr a = { .attr_set = MOUNT_ATTR_NOSUID | (writable ? 0 : MOUNT_ATTR_RDONLY) };
    if (syscall(SYS_mount_setattr, AT_FDCWD, to, AT_RECURSIVE, &a, sizeof a)) stop(to);
}

static void become_user(const settings *s) {      /* inside, we keep our normal user number */
    char map[64];
    write_file("/proc/self/setgroups", "deny");
    sprintf(map, "%u %u 1", s->uid, s->uid); write_file("/proc/self/uid_map", map);
    sprintf(map, "%u %u 1", s->gid, s->gid); write_file("/proc/self/gid_map", map);
}

static void build(const settings *s, int to_parent) {
    char text[8192];
    /* Mounts made here must not travel back to the real system. */
    if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) stop("private mounts");
    if (!mkdtemp(base)) stop(base);
    /* Everything the program writes goes into this piece of memory. When it is full, it is full. */
    snprintf(text, sizeof text, "size=%dm,mode=755", s->megabytes);
    if (mount("cage", base, "tmpfs", MS_NOSUID | MS_NODEV, text)) stop("tmpfs");
    if (chdir(base)) stop(base);
    make_dir("upper"); make_dir("scratch"); make_dir("root");
    if (mount("root", "root", NULL, MS_BIND, NULL)) stop("root");

    show("/usr", "root/usr", 0);
    const char *links[] = { "bin", "sbin", "lib", "lib64" };
    for (int i = 0; i < 4; i++) {
        char to[32];
        snprintf(text, sizeof text, "root/%s", links[i]); snprintf(to, sizeof to, "usr/%s", links[i]);
        if (symlink(to, text)) stop(text);
    }
    make_dir("root/etc");
    show("/etc/ld.so.cache", "root/etc/ld.so.cache", 0);
    show("/etc/alternatives", "root/etc/alternatives", 0);
    snprintf(text, sizeof text, "guest:x:%u:%u::/work:/bin/sh\n", s->uid, s->gid);
    write_file("root/etc/passwd", text);
    make_dir("root/dev");
    const char *devices[] = { "null", "zero", "full", "random", "urandom" };
    for (int i = 0; i < 5; i++) {
        char from[32], to[32];
        snprintf(from, sizeof from, "/dev/%s", devices[i]); snprintf(to, sizeof to, "root/dev/%s", devices[i]);
        show(from, to, 1);
    }
    make_dir("root/tmp"); make_dir("root/proc"); make_dir("root/work");
    if (mount("proc", "root/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL)) stop("proc");

    /* The project: an overlay of two layers. Below the real directory, which
     * is only read. Above it an empty one, which receives every change. It is
     * copy-on-write (ch 23), only with files instead of pages. */
    snprintf(text, sizeof text, "lowerdir=%s,upperdir=%s/upper,workdir=%s/scratch,userxattr", s->project, base, base);
    if (mount("project", "root/work", "overlay", MS_NOSUID | MS_NODEV, text)) {
        fprintf(stderr, "cage: cannot put a layer over %s (%s). It must be in the Linux file system, not under /mnt/c.\n", s->project, strerror(errno));
        exit(125);
    }
    for (int i = 0; i < s->nhide; i++) {                /* cover it: an empty file, or an empty directory */
        struct stat st;
        snprintf(text, sizeof text, "root/work/%s", s->hide[i]);
        if (lstat(text, &st)) { fprintf(stderr, "cage: --hide %s: no such file\n", s->hide[i]); exit(125); }
        if (S_ISDIR(st.st_mode) ? mount("hidden", text, "tmpfs", MS_RDONLY, "size=4k") : mount("/dev/null", text, NULL, MS_BIND, NULL)) stop(text);
    }

    int upper = open("upper", O_DIRECTORY | O_CLOEXEC);
    if (upper < 0) stop("upper");
    send_fd(to_parent, upper);       /* the parent looks in here when all is over */
    close(upper);

    /* Make the room the new "/". Then let go of the old one, and with it of
     * every file that is not in the room. There is no name for them any more. */
    if (chdir("root") || syscall(SYS_pivot_root, ".", ".") || umount2(".", MNT_DETACH) || chdir("/work")) stop("pivot_root");

    if (sethostname("cage", 4)) stop("hostname");
    struct ifreq lo = { .ifr_name = "lo", .ifr_flags = IFF_UP };    /* it may talk to itself over 127.0.0.1 */
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock >= 0) { ioctl(sock, SIOCSIFFLAGS, &lo); close(sock); }
}

static void limit(int what, unsigned long n) {
    struct rlimit l = { n, n };
    if (setrlimit(what, &l)) stop("setrlimit");
}

static void start_program(const settings *s, int to_parent) {
    unsigned long bytes = (unsigned long)s->megabytes << 20;
    setsid();                        /* no controlling terminal: it cannot type commands into your shell */
    limit(RLIMIT_AS, bytes);         /* the size of its address space (ch 13) */
    limit(RLIMIT_CPU, (unsigned long)s->seconds);
    limit(RLIMIT_NPROC, (unsigned long)s->processes);
    limit(RLIMIT_CORE, 0);

    char path[] = "PATH=/usr/local/bin:/usr/bin:/bin", home[] = "HOME=/work", lang[] = "LANG=C.UTF-8", term[64];
    snprintf(term, sizeof term, "TERM=%.50s", getenv("TERM") ? getenv("TERM") : "dumb");
    char *environment[] = { path, home, lang, term, NULL };         /* your API keys stay outside */

    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) stop("no_new_privs");   /* sudo and friends lose their magic */
    int questions = gate_install(s->watch);
    send_fd(to_parent, questions);
    syscall(SYS_close_range, 3, ~0U, 0);                /* no other open file comes along */
    environ = environment;
    /* exec: the code changes, the process stays. As we are not user 0 in here,
     * the special rights we had for building the room end at this point. */
    execvp(s->command[0], s->command);
    fprintf(stderr, "cage: %s: %s\n", s->command[0], strerror(errno));
    _exit(127);
}

void room_enter(const settings *s, int to_parent) {
    prctl(PR_SET_PDEATHSIG, SIGKILL);                   /* no parent, no cage */
    signal(SIGINT, SIG_IGN);
    become_user(s);
    umask(022);
    build(s, to_parent);

    pid_t program = fork();
    if (program < 0) stop("fork");
    if (program == 0) { signal(SIGINT, SIG_DFL); start_program(s, to_parent); }
    close(to_parent);
    /* We are process 1 here. Orphans become our children, and we have to wait
     * for them, or they stay zombies (ch 5). When we exit, the world ends. */
    int status, result = 0;
    pid_t p;
    while ((p = wait(&status)) > 0)
        if (p == program) { result = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status); break; }
    _exit(result);
}
