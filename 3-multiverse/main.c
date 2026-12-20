/* main.c - the command line: choose a case, search it, show the timeline. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "engine.h"

static explorer x;
static result out;

static const mv_case *find(const char *name) {
    for (int i = 0; i < mv_case_count; i++)
        if (!strcmp(mv_cases[i].name, name)) return &mv_cases[i];
    fprintf(stderr, "no case called '%s'\n", name);
    exit(2);
}

static void print_timeline(int from_thread) {
    int n = thread_count();
    printf("\n  line");
    for (int t = from_thread; t < n; t++) printf("  %-22s", thread_name(t));
    printf("\n  ----");
    for (int t = from_thread; t < n; t++) printf("  ----------------------");
    printf("\n");
    for (int i = 0; i < out.nsteps; i++) {
        const step *s = &out.steps[i];
        if (s->line) printf("  %4d", s->line); else printf("      ");
        for (int t = from_thread; t < s->tid; t++) printf("  %-22s", "");
        printf("  %s\n", s->text);
    }
}

static void print_failure(void) {
    print_timeline(0);
    if (out.how == CHECK_FAILED) printf("\n  WRONG at line %d: %s\n", out.line, out.why);
    if (out.how == TOO_LONG)     printf("\n  Runs forever (stopped after %d steps)\n", MAX_STEPS);
    if (out.how == DEADLOCK)   { printf("\n  STUCK: nobody can take another step\n"); explain_stuck(stdout); }
}

/* First 0 preemptions, then 1, then 2. Most bugs need very few (this is the
 * finding behind Microsoft's CHESS), and the first failure found this way is
 * also the one with the fewest surprises to read. Only then try everything. */
static mv_verdict search(const mv_case *c, int *preemptions) {
    race_found.seen = 0;
    x.max_runs = 20 * 1000 * 1000;
    long total = 0;
    for (x.bound = 0; x.bound <= 2; x.bound++) {
        x.use_sleep_sets = 0;
        int ok = explore(&x, c, &out);
        total += x.runs;
        if (!ok) {
            *preemptions = x.bound; x.runs = total;
            return out.how == CHECK_FAILED ? WRONG : STUCK;
        }
    }
    x.bound = 1 << 30; x.use_sleep_sets = 1;
    int ok = explore(&x, c, &out);
    *preemptions = -1;
    if (!ok) return out.how == CHECK_FAILED ? WRONG : STUCK;
    return FINE;
}

static void show(const mv_case *c) {
    int preemptions;
    printf("%s (%s): %s\n", c->name, c->chapter, c->about);
    mv_verdict v = search(c, &preemptions);
    if (v == FINE) {
        if (x.complete) printf("  No failure in any timeline. %ld different ones tried, %ld repeats skipped.\n", x.runs, x.redundant);
        else            printf("  No failure in %ld timelines, but there are more. This is not a proof.\n", x.runs);
    } else {
        printf("  Found in timeline %ld", x.runs);
        if (preemptions >= 0) printf(", with %d preemption%s", preemptions, preemptions == 1 ? "" : "s");
        printf(".\n");
        print_failure();
        printf("\n  Play it again:  replay %s ", c->name);
        for (int i = 0; i < x.length; i++) putchar('0' + x.path[i].pick);
        printf("\n");
    }
    if (race_found.seen) printf("  Data race on %s.\n", race_found.text);
}

static void table(void) {
    static const char *word[] = { "fine", "WRONG", "STUCK" };
    int surprises = 0;
    printf("%-16s %-7s %-7s %10s  %s\n", "case", "chapter", "verdict", "timelines", "what it is");
    for (int i = 0; i < mv_case_count; i++) {
        const mv_case *c = &mv_cases[i];
        int p;
        mv_verdict v = search(c, &p);
        int odd = v != c->expect || (v == FINE && (race_found.seen || !x.complete));
        surprises += odd;
        printf("%-16s %-7s %-7s %10ld  %s%s\n", c->name, c->chapter, word[v], x.runs, c->about, odd ? "   <-- NOT EXPECTED" : "");
    }
    if (surprises) exit(1);
}

int main(int argc, char **argv) {
    if (argc == 1) { table(); return 0; }
    if (argc == 2) { show(find(argv[1])); return 0; }
    if (argc == 4 && !strcmp(argv[1], "replay")) {
        if (!replay(&x, find(argv[2]), argv[3], &out)) { fprintf(stderr, "that schedule does not fit this case\n"); return 2; }
        print_failure();
        return 0;
    }
    fprintf(stderr, "usage: multiverse                         every case, one line each\n"
                    "       multiverse <case>                  search one case and show the failure\n"
                    "       multiverse replay <case> <digits>  run exactly one timeline\n");
    return 2;
}
