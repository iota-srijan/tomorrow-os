/* test.c - the promise of virtual memory: nobody notices.
 *
 * A program behaves the same whether it is alone on the machine or shares it,
 * whether its pages stay in memory or are swapped out a hundred times. So:
 * every request must write EXACTLY the same text as when it runs alone, for
 * every scheduler, every eviction policy, and any amount of memory.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sched.h"

static int failures;
#define EXPECT(cond, ...) do { if (!(cond)) { failures++; printf("FAILED  " __VA_ARGS__); printf("\n"); } } while (0)

static request alone[MAX_REQUESTS], req[MAX_REQUESTS];

/* The C model against the PyTorch model it was exported from. */
static void same_as_pytorch(const char *path) {
    static frame f[PAGES]; frame *frames[PAGES]; float scores[VOCAB], expected;
    const char *text = "q: what is a page fault? a: ";
    double worst = 0;
    for (int i = 0; i < PAGES; i++) frames[i] = &f[i];
    for (int i = 0; text[i]; i++) model_step(token_of(text[i]), i, frames, scores);
    FILE *in = fopen(path, "r");
    if (!in) { EXPECT(0, "cannot open %s", path); return; }
    for (int i = 0; i < VOCAB; i++) {
        if (fscanf(in, "%f", &expected) != 1) { EXPECT(0, "%s is too short", path); break; }
        if (fabs(expected - scores[i]) > worst) worst = fabs(expected - scores[i]);
    }
    fclose(in);
    EXPECT(worst < 1e-3, "the C model differs from PyTorch by %g", worst);
    printf("C model = PyTorch model (largest difference %.6f)\n", worst);
}

static void watch(const request *r, long a, long b) { (void)r; (void)a; (void)b; static int k; if (++k % 64 == 0) mem_check(); }

/* Correct text is not enough: an unfair scheduler writes correct text too. */
static long gpu_time[3];
static void count_time(const request *r, long a, long b) { if (b <= 4000000) gpu_time[r - req] += b - a; }
static void fair_shares(void) {
    for (int i = 0; i < 3; i++) { request_init(&req[i], (char)('A' + i), 0, "story: one night", 600 + (unsigned)i); req[i].tickets = i ? 1 : 3; }
    mem_start((mem_config){ .frames = 100, .evict = LRU });
    sched_run(req, 3, (sched_config){ .how = FAIR, .slice = 2 * DECODE_US }, count_time);
    double all = (double)(gpu_time[0] + gpu_time[1] + gpu_time[2]);
    for (int i = 0; i < 3; i++) {
        double want = i ? 0.2 : 0.6, got = (double)gpu_time[i] / all;
        EXPECT(fabs(got - want) < 0.03, "FAIR: request %c got %.0f %% of the GPU instead of %.0f %%", req[i].letter, got * 100, want * 100);
    }
    printf("FAIR gives 3 : 1 : 1 tickets %.0f %%, %.0f %%, %.0f %% of the GPU\n", 100 * (double)gpu_time[0] / all, 100 * (double)gpu_time[1] / all, 100 * (double)gpu_time[2] / all);
}

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : "."; char path[4096];
    static const char *prompts[] = { "story: one night", "q: what is a page fault? a:", "q: why did the thread sleep? a:", "story: one night the kernel",
        "q: what is a frame? a: a piece of real memory.\nq: what is a thread? a: a place in the code that runs.\nq: what is a zombie? a:",
        "q: what is a frame? a: a piece of real memory.\nq: what is a thread? a: a place in the code that runs.\nq: why" };
    snprintf(path, sizeof path, "%s/model.bin", dir); model_load(path);
    snprintf(path, sizeof path, "%s/model_check.txt", dir); same_as_pytorch(path);

    int n = 14;
    for (int i = 0; i < n; i++) request_init(&alone[i], (char)('A' + i), i * 150000L, prompts[i % 6], 1000 + (unsigned)i);
    /* Two forks of request 5. Its prompt ends with "q: why", so that all three
     * write different answers. With equal answers a missing copy would not show. */
    request_init(&alone[12], 'M', 0, prompts[5], 1012); alone[12].fork_of = 5;
    request_init(&alone[13], 'N', 0, prompts[5], 1013); alone[13].fork_of = 5;
    memcpy(req, alone, sizeof req);
    for (int i = 0; i < n; i++) {
        alone[i].fork_of = -1;
        mem_start((mem_config){ .frames = PAGES + 1, .evict = LRU });
        sched_run(&alone[i], 1, (sched_config){ .how = FCFS }, NULL);
        req[i].length = alone[i].ntokens;
        EXPECT(mem_count.faults == 0, "one request alone should not need swap");
    }
    EXPECT(memcmp(alone[5].tokens, alone[12].tokens, CONTEXT) && memcmp(alone[12].tokens, alone[13].tokens, CONTEXT), "the forks must differ");
    static request start[MAX_REQUESTS];
    memcpy(start, req, sizeof start);

    int runs = 0; long faults = 0, copies = 0, reused = 0;
    for (int h = 0; h < NSCHED; h++) for (int p = 0; p < NPOLICIES; p++) for (int share = 0; share <= 1; share++)
        for (int frames = PAGES + 1; frames <= 100; frames += 25) {
            memcpy(req, start, sizeof req);
            mem_start((mem_config){ .frames = frames, .evict = (policy)p, .share = share, .page_us = 330 });
            sched_stats s = sched_run(req, n, (sched_config){ .how = (discipline)h, .slice = 3 * DECODE_US, .boost = 2000000 }, watch);
            mem_check();
            runs++; faults += mem_count.faults; copies += mem_count.copies; reused += mem_count.reused_tokens;
            EXPECT(mem_in_use() == 0, "frames leak after all requests ended");
            long busy = 0;
            for (int i = 0; i < n; i++) {
                EXPECT(req[i].state == DONE, "request %c never finished", req[i].letter);
                EXPECT(req[i].ntokens == alone[i].ntokens && !memcmp(req[i].tokens, alone[i].tokens, (size_t)alone[i].ntokens),
                       "%s, %s, share %d, %d frames: request %c wrote something else", sched_names[h], policy_names[p], share, frames, req[i].letter);
                EXPECT(req[i].first <= req[i].finish && req[i].finish <= s.clock, "request %c: impossible times", req[i].letter);
                busy += req[i].ntokens - 1 - (req[i].fork_of >= 0 ? req[i].nprompt : 0);
            }
            EXPECT(busy == s.steps + mem_count.reused_tokens, "%ld tokens needed, but %ld computed and %ld reused", busy, s.steps, mem_count.reused_tokens);
        }
    printf("%d runs of %d requests: every text is identical to the one written alone\n", runs, n);
    printf("(on the way: %ld page faults, %ld copies-on-write, %ld tokens reused)\n", faults, copies, reused);
    EXPECT(faults > 1000 && copies > 10 && reused > 1000, "the test did not stress the memory manager");
    fair_shares();
    printf(failures ? "%d FAILURES\n" : "all good\n", failures);
    return failures != 0;
}
