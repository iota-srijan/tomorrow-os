/* gate.c - the only way out of a process is a system call (OSTEP ch 6).
 *
 * A program can calculate whatever it likes. To open a file, start a process
 * or send a packet it must ask the kernel. The kernel lets us install a small
 * filter at that point. The filter decides for every call:
 *
 *     allow    the normal case, costs a few nanoseconds
 *     refuse   return an error
 *     ask      put the program to sleep and ask the parent process
 *
 * The third is what makes it interesting. The parent plays operating system:
 * it is woken by a "trap", looks at the arguments, does something, and lets
 * the program continue with a result.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "cage.h"

/* ---------- in the child: the filter ----------------------------------------- */

/* Nobody needs these to write or test a program, and many of them were part of
 * real attacks on the kernel. (An "allow" list would be stricter than this
 * "refuse" list, and much longer. That is a good exercise.) */
static const struct { int number; const char *name; } refused[] = {
#define CALL(n) { SYS_##n, #n }
    CALL(ptrace), CALL(process_vm_readv), CALL(process_vm_writev), CALL(mount), CALL(umount2), CALL(pivot_root), CALL(chroot),
    CALL(open_tree), CALL(move_mount), CALL(fsopen), CALL(fsconfig), CALL(fsmount), CALL(fspick), CALL(mount_setattr),
    CALL(unshare), CALL(setns), CALL(bpf), CALL(perf_event_open), CALL(userfaultfd), CALL(keyctl), CALL(add_key),
    CALL(request_key), CALL(open_by_handle_at), CALL(init_module), CALL(finit_module), CALL(delete_module), CALL(kexec_load),
    CALL(kexec_file_load), CALL(reboot), CALL(swapon), CALL(swapoff), CALL(acct), CALL(quotactl), CALL(syslog), CALL(settimeofday),
};
#define NREFUSED ((int)(sizeof refused / sizeof refused[0]))

/* "Not implemented" makes programs fall back to the older call, which we can judge.
 * io_uring is here because it opens files WITHOUT system calls, past this gate. */
static const int unknown[] = { SYS_clone3, SYS_io_uring_setup, SYS_io_uring_enter, SYS_io_uring_register };

int gate_install(int watch) {
    struct sock_filter f[256];
    int n = 0;
#define ADD(...) f[n++] = (struct sock_filter)__VA_ARGS__
#define LOAD(field)         ADD(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, field)))
#define RETURN(what)        ADD(BPF_STMT(BPF_RET | BPF_K, what))
#define IF(test, value, otherwise_skip) ADD(BPF_JUMP(BPF_JMP | test | BPF_K, value, 0, otherwise_skip))
    const unsigned ASK = SECCOMP_RET_USER_NOTIF, NO = SECCOMP_RET_ERRNO;

    LOAD(arch);                      /* the same numbers mean other calls in 32-bit mode */
    ADD(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0)); RETURN(SECCOMP_RET_KILL_PROCESS);
    LOAD(nr);
    IF(BPF_JGE, 0x40000000, 1); RETURN(SECCOMP_RET_KILL_PROCESS);       /* yet another set of numbers (x32) */
    for (int i = 0; i < NREFUSED; i++) { IF(BPF_JEQ, refused[i].number, 1); RETURN(ASK); }   /* asked only to take a note */
    for (size_t i = 0; i < sizeof unknown / sizeof unknown[0]; i++) { IF(BPF_JEQ, unknown[i], 1); RETURN(NO | ENOSYS); }
    IF(BPF_JEQ, SYS_connect, 1); RETURN(ASK);
    IF(BPF_JEQ, SYS_execve, 1); RETURN(ASK);
    if (watch) { IF(BPF_JEQ, SYS_openat, 1); RETURN(ASK); IF(BPF_JEQ, SYS_open, 1); RETURN(ASK); }
    /* clone() is fine for threads and processes, but not for new namespaces */
    IF(BPF_JEQ, SYS_clone, 4); LOAD(args[0]);
    IF(BPF_JSET, CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWNET | CLONE_NEWIPC | CLONE_NEWUTS | CLONE_NEWCGROUP, 1);
    RETURN(NO | EPERM); RETURN(SECCOMP_RET_ALLOW);
    /* ioctl(TIOCSTI) would type into your terminal, as if you had done it */
    IF(BPF_JEQ, SYS_ioctl, 3); LOAD(args[1]); IF(BPF_JEQ, TIOCSTI, 1); RETURN(NO | EPERM);
    RETURN(SECCOMP_RET_ALLOW);

    struct sock_fprog program = { .len = (unsigned short)n, .filter = f };
    int fd = (int)syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_NEW_LISTENER, &program);
    if (fd < 0) stop("seccomp");
    return fd;
}

/* ---------- in the parent: the answers ------------------------------------------ */

static int nprograms, nopened;
static struct { char text[80]; int times; } notes[32]; static int nnotes;

static void take_note(const char *text) {
    for (int i = 0; i < nnotes; i++) if (!strcmp(notes[i].text, text)) { notes[i].times++; return; }
    if (nnotes == 32) return;
    snprintf(notes[nnotes].text, sizeof notes[0].text, "%s", text);
    notes[nnotes++].times = 1;
}
void gate_report(void) {
    fprintf(stderr, "%d program%s started", nprograms, nprograms == 1 ? "" : "s");
    if (nopened) fprintf(stderr, ", %d files opened", nopened);
    fprintf(stderr, "\n");
    for (int i = 0; i < nnotes; i++) {
        fprintf(stderr, "  ! %s", notes[i].text);
        if (notes[i].times > 1) fprintf(stderr, " (%d times)", notes[i].times);
        fprintf(stderr, "\n");
    }
}

/* Arguments that are pointers point into the OTHER process. The same address
 * means something else here (ch 13), so we have to go and fetch it. */
static ssize_t fetch(pid_t pid, unsigned long address, void *buf, size_t n) {
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/mem", pid);
    int f = open(path, O_RDONLY | O_CLOEXEC);
    if (f < 0) return -1;
    ssize_t r = pread(f, buf, n, (off_t)address);
    close(f);
    return r;
}
static void fetch_string(pid_t pid, unsigned long address, char *buf, size_t n) {
    memset(buf, 0, n);
    /* The string may end right before an unmapped page, so never read across a page border at once. */
    for (size_t done = 0; done < n - 1; ) {
        size_t part = 4096 - (address + done) % 4096;
        if (part > n - 1 - done) part = n - 1 - done;
        if (fetch(pid, address + done, buf + done, part) <= 0) return;
        if (memchr(buf + done, 0, part)) break;
        done += part;
    }
    for (char *p = buf; *p; p++) if (*p < 32 || *p == 127) *p = '?';    /* no tricks with control characters */
}

/* The cage has no network. But for a permitted address the parent opens the
 * connection on ITS side and slips the finished socket into the program, in
 * the place of the one it wanted to connect. The program notices nothing.
 *
 * Why is this safe? We decide about our own copy of the address and use that
 * same copy. Checking the program's memory and then letting the call run
 * would be a race: another thread could change the address in between. That is
 * the "atomicity violation" of ch 32.2, here as a security hole. */
static int connect_for(const settings *s, const struct seccomp_notif *q, int questions, int *error) {
    struct sockaddr_in a = { 0 };
    char text[INET_ADDRSTRLEN], note[80];
    size_t len = q->data.args[2] < sizeof a ? q->data.args[2] : sizeof a;
    if (fetch((pid_t)q->pid, q->data.args[1], &a, len) < 8 || a.sin_family != AF_INET) return 0;
    inet_ntop(AF_INET, &a.sin_addr, text, sizeof text);
    int allowed = 0;
    for (int i = 0; i < s->nallow; i++) allowed |= s->allow[i].ip == a.sin_addr.s_addr && s->allow[i].port == a.sin_port;
    if (!allowed) {
        if ((ntohl(a.sin_addr.s_addr) >> 24) != 127) {
            snprintf(note, sizeof note, "wanted to connect to %s:%d", text, ntohs(a.sin_port));
            take_note(note);
        }
        return 0;                    /* let the call run: in an empty network it reaches nobody */
    }
    int pidfd = (int)syscall(SYS_pidfd_open, q->pid, 0), theirs = -1, type = 0, flags = 0;
    if (pidfd >= 0) theirs = (int)syscall(SYS_pidfd_getfd, pidfd, (int)q->data.args[0], 0);
    if (theirs >= 0) { getsockopt(theirs, SOL_SOCKET, SO_TYPE, &type, &(socklen_t){ sizeof type }); flags = fcntl(theirs, F_GETFL); close(theirs); }
    if (pidfd >= 0) close(pidfd);
    if (type != SOCK_STREAM) { *error = -EACCES; return 1; }

    int sock = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct timeval five = { 5, 0 };
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &five, sizeof five);      /* also limits connect() */
    if (connect(sock, (struct sockaddr *)&a, sizeof a)) { *error = errno == EINPROGRESS ? -ETIMEDOUT : -errno; close(sock); return 1; }
    five.tv_sec = 0;
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &five, sizeof five);
    fcntl(sock, F_SETFL, flags & O_NONBLOCK);
    struct seccomp_notif_addfd put = { .id = q->id, .flags = SECCOMP_ADDFD_FLAG_SETFD, .srcfd = (unsigned)sock, .newfd = (unsigned)q->data.args[0] };
    *error = ioctl(questions, SECCOMP_IOCTL_NOTIF_ADDFD, &put) < 0 ? -errno : 0;
    close(sock);
    snprintf(note, sizeof note, "connected to %s:%d (allowed)", text, ntohs(a.sin_port));
    take_note(note);
    return 1;
}

void gate_answer(const settings *s, int questions) {
    struct seccomp_notif q = { 0 };
    if (ioctl(questions, SECCOMP_IOCTL_NOTIF_RECV, &q)) return;         /* it was killed while asking */
    struct seccomp_notif_resp a = { .id = q.id, .flags = SECCOMP_USER_NOTIF_FLAG_CONTINUE };
    char path[256], note[80];
    int error = 0;

    for (int i = 0; i < NREFUSED; i++)
        if (refused[i].number == q.data.nr) {
            snprintf(note, sizeof note, "wanted to use %s()", refused[i].name);
            take_note(note);
            a.flags = 0; a.error = -EPERM;
        }
    /* For these we only take notes and let the call run. The text may be changed
     * by another thread after we read it, so it is good enough for a report but
     * NOT for a decision. What really protects files is the room itself. */
    if (q.data.nr == SYS_execve) nprograms++;
    if (q.data.nr == SYS_openat || q.data.nr == SYS_open) {
        fetch_string((pid_t)q.pid, q.data.nr == SYS_openat ? q.data.args[1] : q.data.args[0], path, sizeof path);
        fprintf(stderr, "  open %s\n", path);
        nopened++;
    }
    if (q.data.nr == SYS_connect && connect_for(s, &q, questions, &error)) { a.flags = 0; a.error = error; }
    ioctl(questions, SECCOMP_IOCTL_NOTIF_SEND, &a);
}
