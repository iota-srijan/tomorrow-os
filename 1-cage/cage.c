/* cage.c - the command line, and the parent process.
 *
 *   cage [options] command arguments ...
 *
 * Two processes matter (OSTEP ch 5):
 *
 *   parent (this file)            child (room.c)
 *   -------------------           ----------------------------------------
 *   clone()  ------------------>  process 1 in a new, almost empty world
 *                                 builds the room, fork()s
 *   answers questions  <--------  exec()s the program, which runs at full
 *   watches the clock             speed on the real CPU until it makes a
 *   wait()  <-------------------  system call we care about
 *   shows what changed
 *   asks: keep it?
 *
 * That is "limited direct execution" (ch 6): direct, because nothing is
 * simulated, and limited, because every way out leads through the kernel.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include "cage.h"

void stop(const char *what) {
    fprintf(stderr, "cage: %s: %s\n", what, strerror(errno));
    exit(125);
}

static void usage(void) {
    fprintf(stderr,
        "usage: cage [options] command arguments ...\n"
        "  --dir PATH       the project it works on (default: the current directory)\n"
        "  --hide NAME      do not show this file or directory of the project (repeat)\n"
        "  --allow IP:PORT  let it connect to this address (repeat; default: no network)\n"
        "  --seconds N      stop it after this time (default 60)\n"
        "  --memory MB      memory per process, and size of everything it writes (default 1024)\n"
        "  --processes N    default 64\n"
        "  --keep yes|no|ask   apply its changes to the real project? (default ask)\n"
        "  --watch          report every file it opens (slower)\n");
    exit(125);
}

static void add_address(settings *s, char *text) {
    char *colon = strchr(text, ':');
    struct in_addr ip;
    if (!colon || s->nallow == MAX_LIST) usage();
    *colon = 0;
    if (inet_pton(AF_INET, text, &ip) != 1 || atoi(colon + 1) < 1 || atoi(colon + 1) > 65535) usage();
    s->allow[s->nallow].ip = ip.s_addr;
    s->allow[s->nallow++].port = htons((unsigned short)atoi(colon + 1));
    *colon = ':';
}

static long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static volatile sig_atomic_t interrupted;
static void on_interrupt(int sig) { (void)sig; interrupted = 1; }

int main(int argc, char **argv) {
    settings s = { .project = ".", .seconds = 60, .megabytes = 1024, .processes = 64, .uid = getuid(), .gid = getgid() };
    const char *keep = "ask";
    int i = 1;
    for (; i < argc && !strncmp(argv[i], "--", 2); i++) {
        const char *o = argv[i] + 2;
        if (!*o) { i++; break; }
        if (!strcmp(o, "watch")) { s.watch = 1; continue; }
        if (++i >= argc) usage();
        if (!strcmp(o, "dir")) s.project = argv[i];
        else if (!strcmp(o, "hide") && s.nhide < MAX_LIST && argv[i][0] != '/' && !strstr(argv[i], "..")) s.hide[s.nhide++] = argv[i];
        else if (!strcmp(o, "allow")) add_address(&s, argv[i]);
        else if (!strcmp(o, "seconds")) s.seconds = atoi(argv[i]);
        else if (!strcmp(o, "memory")) s.megabytes = atoi(argv[i]);
        else if (!strcmp(o, "processes")) s.processes = atoi(argv[i]);
        else if (!strcmp(o, "keep")) keep = argv[i];
        else usage();
    }
    if (i >= argc || s.seconds < 1 || s.megabytes < 16 || s.processes < 1) usage();
    if (strcmp(keep, "yes") && strcmp(keep, "no") && strcmp(keep, "ask")) usage();
    s.command = argv + i;
    if (!(s.project = realpath(s.project, NULL))) stop("--dir");
    if (strpbrk(s.project, ",:\\")) { fprintf(stderr, "cage: sorry, no , : or \\ in the path of the project\n"); return 125; }
    int project = open(s.project, O_DIRECTORY | O_CLOEXEC);
    if (project < 0) stop(s.project);

    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair)) stop("socketpair");

    /* fork(), but the child gets a new instance of everything it could use to
     * see or touch the rest of the system: users, mounts, process numbers,
     * network, shared memory, host name. */
    int world = CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWNET | CLONE_NEWIPC | CLONE_NEWUTS;
    pid_t child = (pid_t)syscall(SYS_clone, world | SIGCHLD, NULL, NULL, NULL, NULL);
    if (child < 0) stop("clone");
    if (child == 0) { close(pair[0]); room_enter(&s, pair[1]); }
    close(pair[1]);

    struct sigaction sa = { .sa_handler = on_interrupt };
    sigaction(SIGINT, &sa, NULL); sigaction(SIGTERM, &sa, NULL);

    int upper = receive_fd(pair[0]), questions = upper < 0 ? -1 : receive_fd(pair[0]);
    long start = now_ms(), deadline = start + s.seconds * 1000L;
    const char *killed = NULL;
    int status = 0;
    for (;;) {
        pid_t done = waitpid(child, &status, WNOHANG);
        if (done == child) break;
        if (!killed && (interrupted || now_ms() > deadline)) {
            killed = interrupted ? "you pressed Ctrl-C" : "its time was over";
            kill(child, SIGKILL);    /* process 1 dies, and the kernel kills everybody else in its world */
        }
        struct pollfd p = { .fd = questions, .events = POLLIN };
        if (poll(&p, 1, 50) > 0) {
            if (p.revents & POLLIN) gate_answer(&s, questions);
            else questions = -1;     /* nobody is left who could ask */
        }
    }
    if (upper < 0 || (WIFEXITED(status) && WEXITSTATUS(status) == 125)) return 125;     /* the room could not be built; it said why */

    int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    fprintf(stderr, "\n---- cage: ");
    if (killed) fprintf(stderr, "stopped, %s", killed);
    else if (code > 128 && code < 128 + NSIG) fprintf(stderr, "ended by signal %d (%s)", code - 128, strsignal(code - 128));
    else fprintf(stderr, "ended with code %d", code);
    fprintf(stderr, " after %.2f s\n", (double)(now_ms() - start) / 1000);
    gate_report();

    if (!changes_list(upper, project)) { fprintf(stderr, "no files changed\n"); return code; }
    int yes = !strcmp(keep, "yes");
    if (!strcmp(keep, "ask")) {
        char answer[16] = "";
        fprintf(stderr, "keep these changes? [y/N] ");
        interrupted = 0;
        tcflush(0, TCIFLUSH);        /* only what you type from now on counts */
        if (fgets(answer, sizeof answer, stdin)) yes = answer[0] == 'y' || answer[0] == 'Y';
    }
    if (yes && changes_apply(upper, project)) { fprintf(stderr, "not everything could be kept, see above\n"); return 125; }
    fprintf(stderr, yes ? "kept\n" : "thrown away, the project is as it was\n");
    return code;
}

/* ---------- passing an open file to another process ------------------------ */

/* A file descriptor is only a small number, and it means something else in
 * every process (ch 39.4). The kernel can translate it on the way. */
void send_fd(int sock, int fd) {
    char byte = 0, room[CMSG_SPACE(sizeof(int))] = { 0 };
    struct iovec v = { &byte, 1 };
    struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = room, .msg_controllen = sizeof room };
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof fd);
    if (sendmsg(sock, &m, 0) != 1) stop("sendmsg");
}
int receive_fd(int sock) {
    char byte, room[CMSG_SPACE(sizeof(int))];
    struct iovec v = { &byte, 1 };
    struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = room, .msg_controllen = sizeof room };
    int fd;
    if (recvmsg(sock, &m, MSG_CMSG_CLOEXEC) != 1) return -1;        /* the child died before it got here */
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    if (!c || c->cmsg_type != SCM_RIGHTS) return -1;
    memcpy(&fd, CMSG_DATA(c), sizeof fd);
    return fd;
}
