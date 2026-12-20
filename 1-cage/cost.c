/* cost.c - what does it cost to ask the operating system?
 *
 * This is the homework at the end of OSTEP ch 6. Run it twice:
 *     cost                     normally
 *     cage --watch -- cost     now open() is answered by another process
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}
static __attribute__((noinline)) int nothing(int x) { __asm__ volatile(""); return x; }

int main(void) {
    const int N = 1000000;
    double t = now();
    for (int i = 0; i < N; i++) nothing(i);
    printf("%-48s %9.1f ns\n", "calling a function", (now() - t) / N);

    t = now();
    for (int i = 0; i < N; i++) syscall(SYS_getppid);
    printf("%-48s %9.1f ns\n", "a system call (into the kernel and back)", (now() - t) / N);

    const int M = 20000;
    t = now();
    for (int i = 0; i < M; i++) { int f = open("/dev/null", O_RDONLY); close(f); }
    printf("%-48s %9.1f ns\n", "open() and close()", (now() - t) / M);

    /* Two processes on ONE CPU send a byte back and forth. Each way needs a
     * context switch, because the other one cannot run before we sleep. */
    int a[2], b[2]; char c = 0;
    cpu_set_t one;
    CPU_ZERO(&one); CPU_SET(0, &one);
    sched_setaffinity(0, sizeof one, &one);
    if (pipe(a) || pipe(b)) return 1;
    if (fork() == 0) {
        for (int i = 0; i < M; i++) if (read(a[0], &c, 1) != 1 || write(b[1], &c, 1) != 1) _exit(1);
        _exit(0);
    }
    t = now();
    for (int i = 0; i < M; i++) if (write(a[1], &c, 1) != 1 || read(b[0], &c, 1) != 1) return 1;
    printf("%-48s %9.1f ns\n", "a context switch (with one read and one write)", (now() - t) / M / 2);
    wait(NULL);
    return 0;
}
