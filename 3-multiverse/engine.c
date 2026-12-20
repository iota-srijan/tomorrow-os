/* engine.c - run a threaded program in every possible timeline.
 *
 * Threads here are not real threads. Each one is a stack plus a saved stack
 * pointer, and they take turns on ONE real thread (OSTEP ch 26, "thread
 * control block"). The engine decides every turn, so it can:
 *
 *   1. try one order,
 *   2. start the program again from the beginning,
 *   3. try a different order, until no untried order is left.
 *
 * Reading order: parts 1 to 6 below, top to bottom.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "engine.h"

/* ---------- part 1: the context switch (OSTEP ch 6) ---------------------- */

/* Save the six registers a C function must preserve on the current stack,
 * remember where that stack is, then do the reverse on another stack. The
 * final `ret` jumps to wherever the OTHER thread was when it last called us.
 * This is the same trick as swtch() in xv6. */
void mv_switch(void **save_sp, void *load_sp);
__asm__(
    ".text\n.globl mv_switch\nmv_switch:\n"
    "  push %rbp\n  push %rbx\n  push %r12\n  push %r13\n  push %r14\n  push %r15\n"
    "  mov %rsp, (%rdi)\n"
    "  mov %rsi, %rsp\n"
    "  pop %r15\n  pop %r14\n  pop %r13\n  pop %r12\n  pop %rbx\n  pop %rbp\n"
    "  ret\n");

/* ---------- part 2: threads and what they are about to do --------------- */

typedef enum { START, EXIT, SPAWN, JOIN, MEMORY, LOCK, UNLOCK, WAIT, RELOCK, SIGNAL, DOWN, UP, PAUSE } kind;

/* Before a thread touches anything shared it announces the operation and
 * gives up the CPU. `reads` and `writes` are bit sets of object ids. */
typedef struct { kind kind; uint64_t reads, writes; void *obj; int line; } op;

#define STACK_BYTES (64 * 1024)
typedef struct {                     /* the thread control block (TCB) */
    void *sp;
    void (*fn)(void *); void *arg;
    const char *name;
    int done, signaled;
    op next;                         /* what it will do when it runs again */
    unsigned long own_changes, seen_changes;        /* for mv_pause */
    mv_clock clock, exit_clock;
    _Alignas(16) char stack[STACK_BYTES];
} thread;

static thread threads[MV_THREADS];
static int nthreads, running;        /* running = thread on the CPU now */
static void *scheduler_sp;
static int next_object_id;
static unsigned long changes;        /* how often shared state has changed */

static result *res;                  /* where the current run reports to */
static int logging;

static uint64_t bit(int i) { return 1ULL << i; }

static void to_scheduler(void) { mv_switch(&threads[running].sp, scheduler_sp); }

static void note(int line, const char *fmt, ...) {
    if (!logging || res->nsteps >= MAX_STEPS) return;
    step *s = &res->steps[res->nsteps++];
    va_list ap; va_start(ap, fmt);
    s->tid = running; s->line = line;
    vsnprintf(s->text, sizeof s->text, fmt, ap);
    va_end(ap);
}

/* A run that failed is simply abandoned: we leave and never switch back. */
static void fail(ending how, int line, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    res->how = how; res->line = line;
    vsnprintf(res->why, sizeof res->why, fmt, ap);
    va_end(ap);
    to_scheduler();
}

/* The heart of the API. When point() returns, the engine has chosen this
 * thread AND the operation is possible (the lock is free, and so on). Nobody
 * else runs until the next point(), so the caller acts without interruption. */
static void point(kind k, uint64_t reads, uint64_t writes, void *obj, int line) {
    threads[running].next = (op){ k, reads, writes, obj, line };
    to_scheduler();
}

static void changed(void) { changes++; threads[running].own_changes++; }

static int possible(int t) {         /* can thread t take its next step? */
    thread *me = &threads[t];
    if (me->done) return 0;
    switch (me->next.kind) {
    case LOCK:   return ((mv_mutex *)me->next.obj)->owner < 0;
    case RELOCK: return me->signaled && ((mv_mutex *)me->next.obj)->owner < 0;
    case DOWN:   return ((mv_sem *)me->next.obj)->val > 0;
    case JOIN:   return ((thread *)me->next.obj)->done;
    /* A spinning thread is worth running only after someone ELSE changed
     * something. Without this rule a spin loop gives infinite timelines. */
    case PAUSE:  return changes - me->own_changes > me->seen_changes;
    default:     return 1;
    }
}

/* ---------- part 3: one complete run of the program ---------------------- */

static void thread_main(void) {
    thread *me = &threads[running];
    me->fn(me->arg);
    point(EXIT, 0, bit(running), me, 0);
    me->exit_clock = me->clock;
    me->done = 1;
    changed();
    note(0, "exit");
    to_scheduler();
    abort();                         /* a finished thread is never chosen */
}

static int new_thread(void (*fn)(void *), void *arg, const char *name) {
    if (nthreads == MV_THREADS) { fprintf(stderr, "too many threads\n"); exit(2); }
    int t = nthreads++;
    thread *me = &threads[t];
    memset(me, 0, offsetof(thread, stack));
    me->fn = fn; me->arg = arg; me->name = name;
    me->next = (op){ .kind = START };
    me->clock.at[t] = 1;
    /* Fake a stack that looks as if this thread had once called mv_switch:
     * six saved registers, then the address to "return" to. */
    void **sp = (void **)(me->stack + STACK_BYTES) - 2;
    *sp = (void *)thread_main;
    for (int i = 0; i < 6; i++) *--sp = 0;
    me->sp = sp;
    return t;
}

/* Two operations are independent when swapping their order cannot matter:
 * they touch different things, or both only read. */
static int dependent(const op *a, const op *b) {
    return (a->writes & (b->reads | b->writes)) || (b->writes & a->reads);
}

static int allowed(const node *n, int bound) {          /* threads we may pick here */
    if (n->preemptions >= bound && (n->enabled & bit(n->current)) && !n->current_yields)
        return (int)bit(n->current);                    /* no preemptions left */
    return n->enabled;
}

static int choose(const node *n, int bound) {           /* -1 when nothing is left to try */
    int options = allowed(n, bound) & ~n->tried & ~n->sleeping;
    if (!options) return -1;
    if (options & bit(n->current)) return n->current;   /* keep running: simplest first */
    return __builtin_ctz(options);
}

static void run_once(explorer *x, const mv_case *c) {
    static result scratch;
    static op announced[MAX_STEPS][MV_THREADS];         /* what each thread wanted, per step */
    res = x->out ? x->out : &scratch;
    logging = x->out != NULL;
    res->how = ENDED_WELL; res->nsteps = 0; res->why[0] = 0;
    nthreads = 0; changes = 0;
    next_object_id = MV_THREADS;                        /* ids 0..7 name threads */
    new_thread(c->run, NULL, "main");

    for (int depth = 0; ; depth++) {
        int enabled = 0, alive = 0;
        for (int t = 0; t < nthreads; t++) {
            alive += !threads[t].done;
            if (possible(t)) enabled |= bit(t);
        }
        if (!alive) return;                             /* everyone finished */
        if (!enabled) { res->how = DEADLOCK; res->depth = depth; return; }
        if (depth == MAX_STEPS) { res->how = TOO_LONG; return; }

        node *n = &x->path[depth];
        for (int t = 0; t < nthreads; t++) announced[depth][t] = threads[t].next;
        if (depth >= x->length) {                       /* new ground: make a node */
            *n = (node){ .enabled = enabled };
            if (depth > 0) {
                const node *p = n - 1;
                n->current = p->pick;
                int left_running = (p->enabled & bit(p->current)) && !p->current_yields;
                n->preemptions = p->preemptions + (left_running && p->pick != p->current);
                if (x->use_sleep_sets) {
                    int others = (p->sleeping | p->tried) & ~(int)bit(p->pick);
                    for (int t = 0; t < MV_THREADS; t++)
                        if ((others & bit(t)) && !dependent(&announced[depth - 1][t], &announced[depth - 1][p->pick]))
                            n->sleeping |= bit(t);
                }
            }
            n->current_yields = threads[n->current].next.kind == PAUSE;
            n->pick = choose(n, x->bound);
            if (n->pick < 0) { res->how = REDUNDANT; return; }
            x->length = depth + 1;
        }
        running = n->pick;
        if (running >= nthreads || !possible(running)) { res->how = REDUNDANT; return; }   /* a mistyped replay */
        x->steps++;
        mv_switch(&scheduler_sp, threads[running].sp);  /* let it take one step */
        if (res->how != ENDED_WELL) { res->depth = depth + 1; return; }
    }
}

/* ---------- part 4: going through all the timelines --------------------- */

/* Every run leaves behind the path of choices it took. Walk back to the last
 * choice that still has an untried option, take that option, and run again.
 * (It is depth-first search. The tree is never stored, only one path of it.) */
static int backtrack(explorer *x) {
    while (x->length > 0) {
        node *n = &x->path[x->length - 1];
        n->tried |= bit(n->pick);
        n->pick = choose(n, x->bound);
        if (n->pick >= 0) return 1;
        x->length--;
    }
    return 0;
}

int explore(explorer *x, const mv_case *c, result *failure) {
    x->length = 0; x->runs = 0; x->redundant = 0; x->steps = 0; x->out = NULL;
    do {
        run_once(x, c);
        if (res->how == REDUNDANT) x->redundant++; else x->runs++;
        if (res->how != ENDED_WELL && res->how != REDUNDANT) {
            x->length = res->depth;                     /* same path again, this time with notes */
            x->out = failure;
            run_once(x, c);
            x->out = NULL;
            return 0;
        }
    } while (backtrack(x) && x->runs + x->redundant < x->max_runs);
    x->complete = x->length == 0;
    return 1;
}

int replay(explorer *x, const mv_case *c, const char *schedule, result *out) {
    int n = (int)strlen(schedule);
    if (n > MAX_STEPS) return 0;
    x->length = n; x->bound = 1 << 30; x->out = out;
    for (int i = 0; i < n; i++) x->path[i] = (node){ .pick = schedule[i] - '0' };
    run_once(x, c);
    return out->how != REDUNDANT;
}

const char *thread_name(int t) { return threads[t].name; }
int thread_count(void) { return nthreads; }

void explain_stuck(FILE *f) {
    for (int t = 0; t < nthreads; t++) {
        thread *me = &threads[t];
        if (me->done) continue;
        fprintf(f, "    %-12s line %-4d ", me->name, me->next.line);
        mv_mutex *m = me->next.obj;
        switch (me->next.kind) {
        case LOCK:   fprintf(f, "wants lock '%s', held by %s\n", m->name, threads[m->owner].name); break;
        case RELOCK: fprintf(f, me->signaled ? "woke up, but lock '%s' is taken\n"
                                             : "asleep in wait(); nobody is left to signal it\n", m->name); break;
        case DOWN:   fprintf(f, "waits for semaphore '%s', which is 0\n", ((mv_sem *)me->next.obj)->name); break;
        case JOIN:   fprintf(f, "waits for %s to finish\n", ((thread *)me->next.obj)->name); break;
        case PAUSE:  fprintf(f, "spins, and nobody is left to change anything\n"); break;
        default:     fprintf(f, "could run\n");
        }
    }
}

/* ---------- part 5: data races, with vector clocks ----------------------- */

/* A data race: two threads touch the same variable, at least one writes, and
 * NOTHING forces an order between them. "Forces an order" means a chain such
 * as: A unlocks m, then B locks m. We carry that knowledge in clocks. Unlock
 * stores my clock in the lock, and lock merges the stored clock into mine. */
static void merge(mv_clock *into, const mv_clock *from) {
    for (int i = 0; i < MV_THREADS; i++)
        if (from->at[i] > into->at[i]) into->at[i] = from->at[i];
}
static void publish(mv_clock *obj) {                    /* "everything I did so far is in here" */
    thread *me = &threads[running];
    merge(obj, &me->clock);
    me->clock.at[running]++;
}
static void learn(const mv_clock *obj) { merge(&threads[running].clock, obj); }

race_note race_found;
static void race(mv_int *x, int other, int other_line, const char *did, int line) {
    if (race_found.seen) return;
    race_found.seen = 1;
    snprintf(race_found.text, sizeof race_found.text,
             "'%s': %s (line %d) and %s (line %d) %s, and nothing orders the two",
             x->name, threads[other].name, other_line, threads[running].name, line, did);
}
static void race_check(mv_int *x, int writing, int line) {
    thread *me = &threads[running];
    if (x->writer >= 0 && x->writer != running && x->writer_at > me->clock.at[x->writer])
        race(x, x->writer, x->writer_line, writing ? "both write" : "write and read", line);
    if (writing) {
        for (int t = 0; t < MV_THREADS; t++)
            if (t != running && x->read_at[t] > me->clock.at[t])
                race(x, t, x->read_line[t], "read and write", line);
        x->writer = running; x->writer_line = line; x->writer_at = me->clock.at[running];
    } else {
        x->read_at[running] = me->clock.at[running]; x->read_line[running] = line;
    }
}

/* ---------- part 6: the operations themselves ---------------------------- */
/* All have the same shape: point() to give others a chance, then act.       */

static int new_id(void) {
    if (next_object_id == 64) { fprintf(stderr, "too many shared objects\n"); exit(2); }
    return next_object_id++;
}
void mv_int_init(mv_int *x, const char *name, int v) {
    *x = (mv_int){ .id = new_id(), .name = name, .val = v, .writer = -1 };
}
void mv_mutex_init(mv_mutex *m, const char *name) { *m = (mv_mutex){ .id = new_id(), .name = name, .owner = -1 }; }
void mv_cond_init(mv_cond *c, const char *name)   { *c = (mv_cond){ .id = new_id(), .name = name }; }
void mv_sem_init(mv_sem *s, const char *name, int v) { *s = (mv_sem){ .id = new_id(), .name = name, .val = v }; }

int mv_spawn_(void (*fn)(void *), void *arg, const char *name, int line) {
    point(SPAWN, 0, ~0ULL, NULL, line);
    int t = new_thread(fn, arg, name);
    merge(&threads[t].clock, &threads[running].clock);  /* the child knows the parent's past */
    threads[running].clock.at[running]++;
    changed();
    note(line, "start %s", name);
    return t;
}
void mv_join_(int t, int line) {
    point(JOIN, bit(t), 0, &threads[t], line);
    learn(&threads[t].exit_clock);
    note(line, "join %s", threads[t].name);
}

int mv_load_(mv_int *x, int line) {
    point(MEMORY, bit(x->id), 0, x, line);
    race_check(x, 0, line);
    note(line, "%s is %d", x->name, x->val);
    return x->val;
}
void mv_store_(mv_int *x, int v, int line) {
    point(MEMORY, 0, bit(x->id), x, line);
    race_check(x, 1, line);
    if (x->val != v) changed();
    x->val = v;
    note(line, "%s = %d", x->name, v);
}
int mv_aload_(mv_int *x, int line) {
    point(MEMORY, bit(x->id), 0, x, line);
    learn(&x->sync);
    note(line, "%s is %d", x->name, x->val);
    return x->val;
}
void mv_astore_(mv_int *x, int v, int line) {
    point(MEMORY, 0, bit(x->id), x, line);
    publish(&x->sync);
    if (x->val != v) changed();
    x->val = v;
    note(line, "%s = %d", x->name, v);
}
static int read_modify_write(mv_int *x, int v) {        /* the hardware does this in one go */
    int old = x->val;
    learn(&x->sync); publish(&x->sync);
    if (old != v) changed();
    x->val = v;
    return old;
}
int mv_swap_(mv_int *x, int v, int line) {
    point(MEMORY, 0, bit(x->id), x, line);
    int old = read_modify_write(x, v);
    note(line, "swap %s: %d -> %d", x->name, old, v);
    return old;
}
int mv_add_(mv_int *x, int n, int line) {
    point(MEMORY, 0, bit(x->id), x, line);
    int old = read_modify_write(x, x->val + n);
    note(line, "add %s: %d -> %d", x->name, old, x->val);
    return old;
}
int mv_cas_(mv_int *x, int expected, int desired, int line) {
    point(MEMORY, 0, bit(x->id), x, line);
    int hit = x->val == expected;
    note(line, "cas %s: %d -> %d %s", x->name, expected, desired, hit ? "ok" : "failed");
    read_modify_write(x, hit ? desired : x->val);
    return hit;
}

void mv_lock_(mv_mutex *m, int line) {
    point(LOCK, 0, bit(m->id), m, line);
    m->owner = running;
    learn(&m->sync);
    changed();
    note(line, "lock %s", m->name);
}
static void release(mv_mutex *m, int line) {
    if (m->owner != running) fail(CHECK_FAILED, line, "released lock '%s' without holding it", m->name);
    m->owner = -1;
    publish(&m->sync);
    changed();
}
void mv_unlock_(mv_mutex *m, int line) {
    point(UNLOCK, 0, bit(m->id), m, line);
    release(m, line);
    note(line, "unlock %s", m->name);
}

/* wait() is two steps with a gap between them, and the gap is the whole story
 * of OSTEP ch 30: after the signal, others may run before we get the lock
 * back. That is why the condition must be checked again with `while`. */
void mv_wait_(mv_cond *c, mv_mutex *m, int line) {
    point(WAIT, 0, bit(c->id) | bit(m->id), c, line);
    release(m, line);
    threads[running].signaled = 0;
    c->queue[c->waiting++] = running;
    note(line, "wait %s (sleep)", c->name);
    point(RELOCK, bit(c->id), bit(m->id), m, line);
    m->owner = running;
    learn(&m->sync); learn(&c->sync);
    changed();
    note(line, "woke, lock %s", m->name);
}
static void wake_first(mv_cond *c) {
    int t = c->queue[0];
    memmove(c->queue, c->queue + 1, sizeof(int) * --c->waiting);
    threads[t].signaled = 1;
}
void mv_signal_(mv_cond *c, int line) {
    point(SIGNAL, 0, bit(c->id), c, line);
    note(line, "signal %s%s%s", c->name, c->waiting ? " wakes " : " (nobody)",
         c->waiting ? threads[c->queue[0]].name : "");
    publish(&c->sync);
    if (c->waiting) { wake_first(c); changed(); }
}
void mv_broadcast_(mv_cond *c, int line) {
    point(SIGNAL, 0, bit(c->id), c, line);
    note(line, "broadcast %s (%d wake)", c->name, c->waiting);
    publish(&c->sync);
    if (c->waiting) changed();
    while (c->waiting) wake_first(c);
}

void mv_down_(mv_sem *s, int line) {
    point(DOWN, 0, bit(s->id), s, line);
    s->val--;
    learn(&s->sync);
    changed();
    note(line, "down %s -> %d", s->name, s->val);
}
void mv_up_(mv_sem *s, int line) {
    point(UP, 0, bit(s->id), s, line);
    s->val++;
    publish(&s->sync);
    changed();
    note(line, "up %s -> %d", s->name, s->val);
}

void mv_pause_(int line) {
    point(PAUSE, ~0ULL, 0, NULL, line);
    thread *me = &threads[running];
    me->seen_changes = changes - me->own_changes;
    note(line, "spin");
}

void mv_check_(int ok, const char *message, int line) {
    if (ok) return;
    note(line, "CHECK FAILED");
    fail(CHECK_FAILED, line, "%s", message);
}

unsigned long long outcomes_seen;    /* bit v is set when some timeline ended with value v */
void mv_outcome(int value) { outcomes_seen |= 1ULL << (value & 63); }
