/* mv.h - the small thread library your test programs are written against.
 *
 * It looks like pthreads (OSTEP ch 27), with one difference: every operation
 * on something shared goes through a function. That gives the engine a place
 * to stop the thread and ask "who runs next?".
 *
 * The same test file can be built two ways:
 *   engine.c  simulated threads, every timeline explored     (program: multiverse)
 *   real.c    real pthreads on your real CPU, run many times (program: stress)
 */
#ifndef MV_H
#define MV_H

#define MV_THREADS 8                 /* most threads in one test, main included */

/* A vector clock: "how far into each thread's life have I heard about?"
 * Used only to detect data races. See engine.c, part 5. */
typedef struct { unsigned at[MV_THREADS]; } mv_clock;

#ifdef MV_REAL
#include <pthread.h>
#include <semaphore.h>
typedef struct { int val; } mv_int;
typedef struct { pthread_mutex_t m; } mv_mutex;
typedef struct { pthread_cond_t c; } mv_cond;
typedef struct { sem_t s; } mv_sem;
#else
typedef struct {                     /* a shared integer */
    int id; const char *name; int val;
    int writer, writer_line; unsigned writer_at;    /* last plain write */
    unsigned read_at[MV_THREADS]; int read_line[MV_THREADS];
    mv_clock sync;                   /* carried by atomic operations */
} mv_int;
typedef struct { int id; const char *name; int owner; mv_clock sync; } mv_mutex;
typedef struct { int id; const char *name; int queue[MV_THREADS], waiting; mv_clock sync; } mv_cond;
typedef struct { int id; const char *name; int val; mv_clock sync; } mv_sem;
#endif

/* Set up shared objects. Call these from the main thread before spawning. */
void mv_int_init(mv_int *x, const char *name, int value);
void mv_mutex_init(mv_mutex *m, const char *name);
void mv_cond_init(mv_cond *c, const char *name);
void mv_sem_init(mv_sem *s, const char *name, int value);

/* The macros only add the line number, so a timeline can point at your code. */
#define mv_spawn(fn, arg, name)  mv_spawn_(fn, arg, name, __LINE__)
#define mv_join(tid)             mv_join_(tid, __LINE__)
#define mv_load(x)               mv_load_(x, __LINE__)          /* plain read  */
#define mv_store(x, v)           mv_store_(x, v, __LINE__)      /* plain write */
#define mv_aload(x)              mv_aload_(x, __LINE__)         /* atomic read  */
#define mv_astore(x, v)          mv_astore_(x, v, __LINE__)     /* atomic write */
#define mv_swap(x, v)            mv_swap_(x, v, __LINE__)       /* test-and-set: returns old */
#define mv_cas(x, old, new_)     mv_cas_(x, old, new_, __LINE__)/* compare-and-swap: 1 if it swapped */
#define mv_add(x, n)             mv_add_(x, n, __LINE__)        /* fetch-and-add: returns old */
#define mv_lock(m)               mv_lock_(m, __LINE__)
#define mv_unlock(m)             mv_unlock_(m, __LINE__)
#define mv_wait(c, m)            mv_wait_(c, m, __LINE__)
#define mv_signal(c)             mv_signal_(c, __LINE__)
#define mv_broadcast(c)          mv_broadcast_(c, __LINE__)
#define mv_down(s)               mv_down_(s, __LINE__)          /* sem_wait */
#define mv_up(s)                 mv_up_(s, __LINE__)            /* sem_post */
#define mv_pause()               mv_pause_(__LINE__)            /* call inside every spin loop */
#define mv_check(cond, message)  mv_check_(!!(cond), message, __LINE__)

int  mv_spawn_(void (*fn)(void *), void *arg, const char *name, int line);
void mv_join_(int tid, int line);
int  mv_load_(mv_int *x, int line);
void mv_store_(mv_int *x, int v, int line);
int  mv_aload_(mv_int *x, int line);
void mv_astore_(mv_int *x, int v, int line);
int  mv_swap_(mv_int *x, int v, int line);
int  mv_cas_(mv_int *x, int expected, int desired, int line);
int  mv_add_(mv_int *x, int n, int line);
void mv_lock_(mv_mutex *m, int line);
void mv_unlock_(mv_mutex *m, int line);
void mv_wait_(mv_cond *c, mv_mutex *m, int line);
void mv_signal_(mv_cond *c, int line);
void mv_broadcast_(mv_cond *c, int line);
void mv_down_(mv_sem *s, int line);
void mv_up_(mv_sem *s, int line);
void mv_pause_(int line);
void mv_check_(int ok, const char *message, int line);
void mv_outcome(int value);          /* optional: record how this timeline ended */

/* The list of test programs, defined in cases.c */
typedef enum { FINE, WRONG, STUCK } mv_verdict;   /* no bug, failed check, deadlock */
typedef struct {
    const char *name, *chapter, *about;
    mv_verdict expect;
    void (*run)(void *);
} mv_case;
extern const mv_case mv_cases[];
extern const int mv_case_count;

#endif
