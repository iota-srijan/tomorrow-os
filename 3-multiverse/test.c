/* test.c - can the tester be trusted?
 *
 * A tool that says "no failure in any timeline" must not quietly skip some.
 * So the pruned search is compared with the brute-force one on thousands of
 * random little programs: both must see exactly the same possible endings. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "engine.h"

static explorer x;
static result out, again;
static int failures;
#define EXPECT(cond, ...) do { if (!(cond)) { failures++; printf("FAILED  " __VA_ARGS__); printf("\n"); } } while (0)

static mv_verdict verdict(const mv_case *c, int bound, int sleep_sets, long max) {
    x.bound = bound; x.use_sleep_sets = sleep_sets; x.max_runs = max;
    outcomes_seen = 0; race_found.seen = 0;
    if (explore(&x, c, &out)) return FINE;
    return out.how == CHECK_FAILED ? WRONG : STUCK;
}

/* --- random programs: 2 or 3 threads, 2 variables, 2 locks, 1 semaphore --- */
enum { LOAD, STORE, ADD, LOCK0, LOCK1, DOWN, UP, NKINDS };
static struct { int kind, var, value; } program[3][6];
static int plen[3], nthreads_wanted;
static mv_int v[2]; static mv_mutex mu[2]; static mv_sem se;
static int reg[3];

static void interpret(void *arg) {
    int me = (int)(long)arg, held[2] = { 0, 0 };
    for (int i = 0; i < plen[me]; i++) {
        int k = program[me][i].kind, a = program[me][i].value; mv_int *w = &v[program[me][i].var];
        switch (k) {
        case LOAD:  reg[me] = reg[me] * 3 + mv_load(w); break;
        case STORE: mv_store(w, a + reg[me] % 2); break;
        case ADD:   mv_add(w, a); break;
        case LOCK0: case LOCK1:
            if (held[k - LOCK0]) mv_unlock(&mu[k - LOCK0]); else mv_lock(&mu[k - LOCK0]);
            held[k - LOCK0] ^= 1; break;
        case DOWN:  mv_down(&se); break;
        case UP:    mv_up(&se); break;
        }
    }
    for (int i = 0; i < 2; i++) if (held[i]) mv_unlock(&mu[i]);
}
static void random_program(void *arg) { (void)arg;
    memset(reg, 0, sizeof reg);
    mv_int_init(&v[0], "v0", 0); mv_int_init(&v[1], "v1", 0);
    mv_mutex_init(&mu[0], "m0"); mv_mutex_init(&mu[1], "m1"); mv_sem_init(&se, "s", 1);
    int t[3];
    for (int i = 0; i < nthreads_wanted; i++) t[i] = mv_spawn(interpret, (void *)(long)i, "t");
    for (int i = 0; i < nthreads_wanted; i++) mv_join(t[i]);
    mv_outcome(v[0].val * 31 + v[1].val * 17 + reg[0] * 7 + reg[1] * 5 + reg[2] * 3);
}

static void fuzz(int rounds) {
    const mv_case c = { "random", "", "", FINE, random_program };
    long full_runs = 0, pruned_runs = 0; int compared = 0, stuck = 0, skipped = 0, rich = 0;
    for (int r = 0; r < rounds; r++) {
        srand(r);
        nthreads_wanted = 2 + rand() % 2;
        for (int t = 0; t < nthreads_wanted; t++) {
            plen[t] = 1 + rand() % (nthreads_wanted == 2 ? 5 : 2);
            for (int i = 0; i < plen[t]; i++) {
                program[t][i].kind = rand() % NKINDS; program[t][i].var = rand() % 2; program[t][i].value = 1 + rand() % 3;
            }
        }
        mv_verdict a = verdict(&c, 1 << 30, 0, 20000);
        if (a == FINE && !x.complete) { skipped++; continue; }
        unsigned long long seen_a = outcomes_seen; long runs_a = x.runs; int race_a = race_found.seen;
        mv_verdict b = verdict(&c, 1 << 30, 1, 20000);
        EXPECT(a == b, "program %d: full search says %d, pruned says %d", r, a, b);
        if (a == FINE) {
            EXPECT(seen_a == outcomes_seen, "program %d: endings differ: %llx and %llx", r, seen_a, outcomes_seen);
            EXPECT(race_a == race_found.seen, "program %d: race seen %d and %d", r, race_a, race_found.seen);
            full_runs += runs_a; pruned_runs += x.runs;
            rich += __builtin_popcountll(seen_a) > 1;
        } else stuck++;
        compared++;
    }
    printf("random programs: %d compared (%d with several endings, %d that can get stuck, %d too big)\n", compared, rich, stuck, skipped);
    printf("                 brute force %ld timelines, pruned %ld\n", full_runs, pruned_runs);
    EXPECT(rich > rounds / 10 && stuck > rounds / 50, "the random programs are too boring to prove anything");
}

int main(void) {
    for (int i = 0; i < mv_case_count; i++) {
        const mv_case *c = &mv_cases[i];
        mv_verdict v1 = verdict(c, 1 << 30, 1, 5000000);
        EXPECT(v1 == c->expect, "%s: verdict %d, expected %d", c->name, v1, c->expect);
        if (c->expect == FINE) {
            EXPECT(x.complete, "%s: search did not finish", c->name);
            EXPECT(!race_found.seen, "%s: race in a correct program: %s", c->name, race_found.text);
        } else {
            char digits[MAX_STEPS + 1]; int n = x.length;
            for (int k = 0; k < n; k++) digits[k] = (char)('0' + x.path[k].pick);
            digits[n] = 0;
            EXPECT(replay(&x, c, digits, &again), "%s: replay refused its own schedule", c->name);
            EXPECT(again.how == out.how && again.nsteps == out.nsteps && again.line == out.line, "%s: replay ended differently", c->name);
        }
        /* at most 2 preemptions are enough for every bug in the book */
        if (c->expect != FINE) EXPECT(verdict(c, 2, 0, 5000000) == c->expect, "%s: needs more than 2 preemptions", c->name);
    }
    printf("%d cases checked\n", mv_case_count);
    verdict(&mv_cases[0], 1 << 30, 1, 1000);
    EXPECT(race_found.seen || outcomes_seen, "the counter race was not noticed");
    fuzz(1500);
    printf(failures ? "%d FAILURES\n" : "all good\n", failures);
    return failures != 0;
}
