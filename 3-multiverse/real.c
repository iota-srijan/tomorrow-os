/* real.c - the same API on real pthreads, to see how well plain testing works.
 *
 *   stress <case> [tries]     run the case on your real CPU, again and again
 *
 * Each batch runs in a child process, because a failed check or a deadlock
 * must not take the tester down with it (OSTEP ch 5 pays off in ch 32).
 */
#define _GNU_SOURCE
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "mv.h"

static pthread_t tids[MV_THREADS];
static int ntids;
static volatile long *tries;         /* shared with the parent through mmap */

typedef struct { void (*fn)(void *); void *arg; } start;
static start starts[MV_THREADS];
static void *trampoline(void *p) { start *s = p; s->fn(s->arg); return NULL; }

int mv_spawn_(void (*fn)(void *), void *arg, const char *name, int line) {
    (void)name; (void)line;
    int t = ntids++;
    starts[t] = (start){ fn, arg };
    if (pthread_create(&tids[t], NULL, trampoline, &starts[t])) _exit(4);
    return t;
}
static int joined[MV_THREADS];
void mv_join_(int t, int l) { (void)l; pthread_join(tids[t], NULL); joined[t] = 1; }

void mv_int_init(mv_int *x, const char *n, int v) { (void)n; x->val = v; }
void mv_mutex_init(mv_mutex *m, const char *n) { (void)n; pthread_mutex_init(&m->m, NULL); }
void mv_cond_init(mv_cond *c, const char *n) { (void)n; pthread_cond_init(&c->c, NULL); }
void mv_sem_init(mv_sem *s, const char *n, int v) { (void)n; sem_init(&s->s, 0, v); }

#define PLAIN __ATOMIC_RELAXED       /* compiles to an ordinary mov */
#define SYNC  __ATOMIC_SEQ_CST
int  mv_load_(mv_int *x, int l) { (void)l; return __atomic_load_n(&x->val, PLAIN); }
void mv_store_(mv_int *x, int v, int l) { (void)l; __atomic_store_n(&x->val, v, PLAIN); }
int  mv_aload_(mv_int *x, int l) { (void)l; return __atomic_load_n(&x->val, SYNC); }
void mv_astore_(mv_int *x, int v, int l) { (void)l; __atomic_store_n(&x->val, v, SYNC); }
int  mv_swap_(mv_int *x, int v, int l) { (void)l; return __atomic_exchange_n(&x->val, v, SYNC); }
int  mv_add_(mv_int *x, int n, int l) { (void)l; return __atomic_fetch_add(&x->val, n, SYNC); }
int  mv_cas_(mv_int *x, int old, int v, int l) { (void)l; return __atomic_compare_exchange_n(&x->val, &old, v, 0, SYNC, SYNC); }
void mv_lock_(mv_mutex *m, int l) { (void)l; pthread_mutex_lock(&m->m); }
void mv_unlock_(mv_mutex *m, int l) { (void)l; pthread_mutex_unlock(&m->m); }
void mv_wait_(mv_cond *c, mv_mutex *m, int l) { (void)l; pthread_cond_wait(&c->c, &m->m); }
void mv_signal_(mv_cond *c, int l) { (void)l; pthread_cond_signal(&c->c); }
void mv_broadcast_(mv_cond *c, int l) { (void)l; pthread_cond_broadcast(&c->c); }
void mv_down_(mv_sem *s, int l) { (void)l; while (sem_wait(&s->s)) {} }
void mv_up_(mv_sem *s, int l) { (void)l; sem_post(&s->s); }
void mv_pause_(int l) { (void)l; sched_yield(); }
void mv_check_(int ok, const char *msg, int l) { (void)msg; (void)l; if (!ok) _exit(3); }
void mv_outcome(int v) { (void)v; }

/* Returns the try that failed, or 0. A batch that makes no progress for two
 * seconds is called stuck. */
static long stress(const mv_case *c, long max, const char **how) {
    *tries = 0;
    pid_t pid = fork();
    if (pid == 0) {
        for (long i = 1; i <= max; i++) {
            *tries = i;
            ntids = 0; memset(joined, 0, sizeof joined);
            c->run(NULL);
            for (int t = 0; t < ntids; t++) if (!joined[t]) pthread_join(tids[t], NULL);
        }
        _exit(0);
    }
    long last = -1; int still = 0, status;
    while (waitpid(pid, &status, WNOHANG) == 0) {
        usleep(100 * 1000);
        still = *tries == last ? still + 1 : 0;
        last = *tries;
        if (still == 20) { kill(pid, SIGKILL); waitpid(pid, &status, 0); *how = "stuck"; return *tries; }
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) { *how = "no failure seen"; return 0; }
    *how = WIFEXITED(status) && WEXITSTATUS(status) == 3 ? "wrong" : "crashed";
    return *tries;
}

int main(int argc, char **argv) {
    long max = argc > 2 ? atol(argv[2]) : 100000;
    tries = mmap(NULL, sizeof *tries, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    printf("%-16s %-16s %s\n", "case", "real CPU", "tries until it failed");
    for (int i = 0; i < mv_case_count; i++) {
        const mv_case *c = &mv_cases[i];
        if (argc > 1 && strcmp(argv[1], "all") && strcmp(argv[1], c->name)) continue;
        if (argc <= 1 && c->expect == FINE) continue;
        const char *how;
        long n = stress(c, max, &how);
        if (n) printf("%-16s %-16s %ld\n", c->name, how, n);
        else   printf("%-16s %-16s (%ld tries)\n", c->name, how, max);
        fflush(stdout);
    }
    return 0;
}
